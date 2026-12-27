#pragma once
/// @file
/// Vector search from scratch: exact k-NN, HNSW, IVF, and filtered approximate search.
///
/// Builds:
///   - gaussian_mixture(): clustered vectors, the shape real embeddings have (topics), plus a uniform
///     random tag per vector for filters of any selectivity.
///   - brute_force_knn(): the exact answer every index is measured against (recall@k).
///   - HNSW (Malkov & Yashunin, TPAMI 2018), faithfully:
///       * each node gets a top layer l = floor(-ln(U) * mL) with mL = 1/ln(M), so
///         P(level >= l) = M^(-l): an exponentially thinning hierarchy, like a skip list;
///       * insert: greedy descent (ef = 1) through the layers above l, then on every layer from
///         min(l, top) down to 0 a beam search with ef_construction candidates (Algorithm 2), choose
///         M neighbours with the diversity heuristic (Algorithm 4), link both ways, and shrink any
///         neighbour that now has more than M_max links (M_max0 = 2M on layer 0);
///       * search: greedy descent to layer 0, then a beam of size ef (Algorithm 5).
///   - IVF: k-means cells ("inverted lists"); a query scans the nprobe closest cells.
///   - Filtered search three ways: pre-filter (exact scan of the allowed subset), post-filter (ANN
///     first, filter after: can return fewer than k), and filter-in-traversal (walk the whole graph,
///     keep only allowed nodes in the result beam).
///
/// Key idea: ANN trades a little recall for orders of magnitude fewer distance computations, and the
/// knobs (ef, M, nprobe) move you along that curve. Recall is never assumed: it is measured against
/// brute force, exactly like every check in this module. Costs are counted in distance computations
/// (deterministic) instead of wall-clock time.
///
///     ./run search_geo/vector_search      recall vs cost for HNSW and IVF, filters

#include <algorithm>
#include <cmath>
#include <compare>
#include <functional>
#include <map>
#include <optional>
#include <queue>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace search_geo {

using namespace lab;

using Vector = std::vector<double>;

/// A vector of the collection and its distance to the query. Sorts by distance, then by id.
struct Near {
    double distance = 0;
    int id = 0;
    friend auto operator<=>(const Near&, const Near&) = default;
};
/// May this vector be returned? An empty Filter allows all of them.
using Filter = std::function<bool(int id)>;

/// Straight-line (L2) distance: Pythagoras in as many dimensions as the vectors have.
inline double l2_distance(const Vector& a, const Vector& b) {
    double sum = 0;
    for (std::size_t i = 0; i < a.size(); ++i) sum += (a[i] - b[i]) * (a[i] - b[i]);
    return std::sqrt(sum);
}

/// The k closest, nearest first.
inline std::vector<Near> k_nearest(std::vector<Near> all, int k) {
    const std::size_t n = std::min(all.size(), static_cast<std::size_t>(k));
    std::partial_sort(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(n), all.end());
    all.resize(n);
    return all;
}

struct Tagged {
    std::vector<Vector> vectors;
    std::vector<double> tags;  ///< uniform in [0, 1): the filter `tag < s` lets a share s through
};
/// n vectors around `clusters` random centres in [-1, 1]^dim, and a tag per vector that has nothing
/// to do with its position. spread = 0.8 gives overlapping topics (a hard, realistic case); 0.35
/// gives tight, well-separated clusters, where HNSW's neighbour heuristic matters most.
inline Tagged gaussian_mixture(int n, int dim, int clusters, int seed, double spread = 0.8) {
    Random rng(seed);
    std::vector<Vector> centres(static_cast<std::size_t>(clusters), Vector(static_cast<std::size_t>(dim)));
    for (Vector& c : centres)
        for (double& x : c) x = rng.uniform(-1, 1);
    Tagged t;
    for (int i = 0; i < n; ++i) {
        Vector v = rng.choice(centres);
        for (double& x : v) x += rng.gauss(0, spread);
        t.vectors.push_back(std::move(v));
        t.tags.push_back(rng.random());
    }
    return t;
}

/// The exact k nearest by L2 distance (scale vectors to length 1 first for cosine similarity).
inline std::vector<Near> brute_force_knn(const std::vector<Vector>& vectors, const Vector& q, int k,
                                         const Filter& allowed = {}) {
    std::vector<Near> all;
    for (int id = 0; id < std::ssize(vectors); ++id)
        if (!allowed || allowed(id)) all.push_back({l2_distance(q, vectors[id]), id});
    return k_nearest(std::move(all), k);
}

/// The share of the true neighbours that were found.
inline double recall_at_k(const std::vector<Near>& got, const std::vector<Near>& truth) {
    if (truth.empty()) return 1.0;
    const auto found = std::count_if(truth.begin(), truth.end(), [&](const Near& t) {
        return std::any_of(got.begin(), got.end(), [&](const Near& g) { return g.id == t.id; });
    });
    return static_cast<double>(found) / static_cast<double>(truth.size());
}

// ---------------------------------------------------------------- HNSW

struct HnswOptions {
    int M = 8;                       ///< links a new node gets on each layer
    int ef_construction = 64;        ///< beam width while inserting
    std::optional<int> M_max0 = {};  ///< most links on layer 0; the default is 2M, as the paper recommends
    int seed = 0;
    bool heuristic = true;           ///< Algorithm 4; false = link to the M closest (Algorithm 3)
    bool extend_candidates = false;  ///< also consider the neighbours of the candidates (off in hnswlib too)
    bool keep_pruned = false;        ///< fill free slots with the closest rejected ones (off in hnswlib too)
    bool bidirectional = true;       ///< false: the negative control without reverse links
};

/// Hierarchical Navigable Small World graph, following Malkov & Yashunin's pseudocode.
class HNSW {
  public:
    explicit HNSW(const HnswOptions& options = {})
        : opt(options),
          M_max(options.M),
          M_max0(options.M_max0.value_or(2 * options.M)),
          mL(1.0 / std::log(options.M)),
          rng_(options.seed) {}
    virtual ~HNSW() = default;

    HnswOptions opt;
    int M_max, M_max0;  ///< most links per node above layer 0, and on it
    double mL;
    std::vector<Vector> vectors;
    std::vector<int> levels;                           ///< the top layer of every node
    std::vector<std::vector<std::vector<int>>> links;  ///< links[node][layer]: its neighbours there
    int entry = -1, top = -1;                          ///< where every search starts, and the highest layer
    mutable i64 distances = 0;                         ///< every distance computed: our stand-in for latency

    /// floor(-ln(U) * mL). A level of l or more needs U <= e^(-l / mL) = M^(-l), and a uniform U is
    /// below x with probability x.
    int random_level() {
        const double u = 1.0 - rng_.random();  // in (0, 1], so its logarithm is finite
        return static_cast<int>(-std::log(u) * mL);
    }

    /// Algorithm 2: beam search on one layer. Returns the (up to) ef nodes closest to q that it can
    /// reach from the entry points, nearest first.
    /// `candidates` holds the nodes still to expand, closest on top; `found` the best ef so far,
    /// farthest on top. Stop when the closest candidate is farther than the worst of ef found: usually
    /// nothing closer is reachable through it (not always, so recall grows with ef). With a filter every
    /// node is walked through but only allowed ones enter `found`, so the stop rule waits until ef allowed
    /// nodes are found.
    /// README section 8.3; graded by vector_check.cpp section 2 (recall against brute force) and 4.
    std::vector<Near> search_layer(const Vector& q, const std::vector<Near>& entry_points, int ef, int layer,
                                   const Filter& allowed = {}) const {
        std::vector<bool> visited(vectors.size());
        std::priority_queue<Near, std::vector<Near>, std::greater<>> candidates;
        std::priority_queue<Near> found;
        for (const Near& e : entry_points) {
            visited[e.id] = true;
            candidates.push(e);
            if (!allowed || allowed(e.id)) found.push(e);
        }
        while (!candidates.empty()) {
            const Near c = candidates.top();
            candidates.pop();
            if (std::ssize(found) >= ef && c.distance > found.top().distance) break;
            for (const int e : links[c.id][layer]) {
                if (visited[e]) continue;
                visited[e] = true;
                const Near next{dist(q, vectors[e]), e};
                if (std::ssize(found) < ef || next.distance < found.top().distance) {
                    candidates.push(next);
                    if (allowed && !allowed(e)) continue;
                    found.push(next);
                    if (std::ssize(found) > ef) found.pop();
                }
            }
        }
        std::vector<Near> out;
        for (; !found.empty(); found.pop()) out.push_back(found.top());
        std::reverse(out.begin(), out.end());
        return out;
    }

    /// Pick at most m neighbours for `base` (node `exclude`, if it is already in the graph) from
    /// candidates with their distances to it; returns them closest first, never `exclude` itself.
    /// Simple (Algorithm 3): the m closest. Heuristic (Algorithm 4): closest first, keep a candidate
    /// only if it is closer to `base` than to every neighbour kept so far (a candidate nearer to a kept
    /// neighbour is reachable through it, so the slot goes to a new direction).
    /// README section 8.3; graded by vector_check.cpp sections 1 and 2 (degree caps, heuristic, no self-loops).
    virtual std::vector<Near> select_neighbors(const Vector& base, const std::vector<Near>& candidates, int m,
                                               int layer, std::optional<int> exclude = {}) const {
        std::vector<Near> work;
        for (const Near& c : candidates)
            if (c.id != exclude) work.push_back(c);
        if (!opt.heuristic) return k_nearest(std::move(work), m);
        if (opt.extend_candidates) {
            std::unordered_set<int> seen;
            for (const Near& c : work) seen.insert(c.id);
            if (exclude) seen.insert(*exclude);  // base is a neighbour of its neighbours: never link it to itself
            for (const Near& c : candidates)
                for (const int e : links[c.id][layer])
                    if (seen.insert(e).second) work.push_back({dist(base, vectors[e]), e});
        }
        std::sort(work.begin(), work.end());
        std::vector<Near> kept, discarded;
        for (const Near& c : work) {
            if (std::ssize(kept) == m) break;
            const bool new_direction = std::all_of(kept.begin(), kept.end(), [&](const Near& r) {
                return c.distance < dist(vectors[c.id], vectors[r.id]);
            });
            (new_direction ? kept : discarded).push_back(c);
        }
        if (opt.keep_pruned)  // fill the free slots with the closest of the rest
            for (std::size_t i = 0; i < discarded.size() && std::ssize(kept) < m; ++i) kept.push_back(discarded[i]);
        return kept;
    }

    /// Algorithm 1. Returns the id of the new node.
    int insert(const Vector& v) {
        const int node = static_cast<int>(vectors.size()), level = random_level();
        vectors.push_back(v);
        levels.push_back(level);
        links.push_back(std::vector<std::vector<int>>(static_cast<std::size_t>(level) + 1));
        if (entry < 0) {
            entry = node, top = level;
            return node;
        }
        std::vector<Near> nearest = {{dist(v, vectors[entry]), entry}};
        for (int layer = top; layer > level; --layer) nearest = search_layer(v, nearest, 1, layer);  // greedy descent
        for (int layer = std::min(top, level); layer >= 0; --layer) {
            nearest = search_layer(v, nearest, opt.ef_construction, layer);
            const std::vector<Near> chosen = select_neighbors(v, nearest, opt.M, layer);
            links[node][layer] = ids(chosen);
            if (!opt.bidirectional) continue;
            const int cap = layer == 0 ? M_max0 : M_max;
            for (const Near& c : chosen) {
                std::vector<int>& back = links[c.id][layer];
                back.push_back(node);
                if (std::ssize(back) <= cap) continue;
                std::vector<Near> all;  // one link too many: choose again
                for (const int j : back) all.push_back({dist(vectors[c.id], vectors[j]), j});
                back = ids(select_neighbors(vectors[c.id], all, cap, layer, c.id));
            }
        }
        if (level > top) entry = node, top = level;
        return node;
    }

    /// Algorithm 5: greedy descent to layer 0, then a beam of width ef. A wider beam costs more
    /// distances and finds more of the true neighbours.
    std::vector<Near> search(const Vector& q, int k, int ef, const Filter& allowed = {}) const {
        if (entry < 0) return {};
        std::vector<Near> nearest = {{dist(q, vectors[entry]), entry}};
        for (int layer = top; layer > 0; --layer) nearest = search_layer(q, nearest, 1, layer);
        return k_nearest(search_layer(q, nearest, std::max(ef, k), 0, allowed), k);
    }

    /// How many nodes have each top layer.
    std::map<int, int> level_histogram() const {
        std::map<int, int> count;
        for (const int level : levels) ++count[level];
        return count;
    }
    /// float32 vectors plus every stored neighbour id: what a production index would hold.
    i64 memory_bytes(int dim, int bytes_per_float = 4, int bytes_per_id = 4) const {
        i64 n_links = 0;
        for (const auto& node : links)
            for (const std::vector<int>& layer : node) n_links += std::ssize(layer);
        return std::ssize(vectors) * dim * bytes_per_float + n_links * bytes_per_id;
    }

  private:
    double dist(const Vector& a, const Vector& b) const {
        ++distances;
        return l2_distance(a, b);
    }
    static std::vector<int> ids(const std::vector<Near>& nodes) {
        std::vector<int> out;
        for (const Near& n : nodes) out.push_back(n.id);
        return out;
    }

    Random rng_;
};

inline HNSW build_hnsw(const std::vector<Vector>& vectors, const HnswOptions& options = {}) {
    HNSW index(options);
    for (const Vector& v : vectors) index.insert(v);
    return index;
}

// ---------------------------------------------------------------- IVF

/// Inverted file index: k-means centroids, each vector stored in its nearest cell's list. A query
/// computes nlist centroid distances, then scans the nprobe nearest lists.
class IVF {
  public:
    IVF(const std::vector<Vector>& data, int nlist, int seed = 0, int iterations = 8) : vectors(data) {
        Random rng(seed);
        centroids = rng.sample(vectors, nlist);
        for (int it = 0; it < iterations; ++it) {  // k-means (Lloyd): assign each vector to its nearest centre ...
            assign();
            for (std::size_t c = 0; c < centroids.size(); ++c) {  // ... and move each centre to the mean of its vectors
                if (lists[c].empty()) continue;
                Vector mean(centroids[c].size());
                for (const int id : lists[c])
                    for (std::size_t j = 0; j < mean.size(); ++j) mean[j] += vectors[id][j];
                for (double& x : mean) x /= static_cast<double>(lists[c].size());
                centroids[c] = std::move(mean);
            }
        }
        assign();
    }

    std::vector<Vector> vectors, centroids;
    std::vector<std::vector<int>> lists;  ///< the vectors of each cell
    mutable i64 distances = 0;            ///< computed by searches

    std::vector<Near> search(const Vector& q, int k, int nprobe, const Filter& allowed = {}) const {
        const std::vector<Near> cells = brute_force_knn(centroids, q, nprobe);
        distances += std::ssize(centroids);
        std::vector<Near> hits;
        for (const Near& cell : cells)
            for (const int id : lists[cell.id])
                if (!allowed || allowed(id)) hits.push_back({l2_distance(q, vectors[id]), id});
        distances += std::ssize(hits);
        return k_nearest(std::move(hits), k);
    }

  private:
    void assign() {
        lists.assign(centroids.size(), {});
        for (int id = 0; id < std::ssize(vectors); ++id)
            lists[brute_force_knn(centroids, vectors[id], 1)[0].id].push_back(id);
    }
};

// ---------------------------------------------------------------- filtering

/// ANN first (ef candidates), then drop what the filter rejects: what a vector store does when it
/// applies a WHERE clause after the index scan. Returns FEWER than k hits whenever fewer than k of the
/// ef candidates pass.
inline std::vector<Near> post_filter(const HNSW& index, const Vector& q, int k, int ef, const Filter& allowed) {
    std::vector<Near> hits = index.search(q, ef, ef);
    std::erase_if(hits, [&](const Near& h) { return !allowed(h.id); });
    return k_nearest(std::move(hits), k);
}

/// Filter first (e.g. a B-tree or bitmap index on the attribute), then score every allowed vector
/// exactly: perfect recall, cost = the number of allowed vectors.
inline std::vector<Near> pre_filter(const std::vector<Vector>& vectors, const Vector& q, int k,
                                    const std::vector<int>& allowed_ids) {
    std::vector<Near> hits;
    for (const int id : allowed_ids) hits.push_back({l2_distance(q, vectors[id]), id});
    return k_nearest(std::move(hits), k);
}

// ---------------------------------------------------------------- measuring

struct Quality {
    double recall = 0;     ///< mean recall@k
    double distances = 0;  ///< mean distance computations per query
};
/// `effort` is the knob of the index: ef for HNSW, nprobe for IVF.
template <class Index>
Quality evaluate(const Index& index, const std::vector<Vector>& queries, const std::vector<std::vector<Near>>& truths,
                 int k, int effort) {
    const i64 before = index.distances;
    double recall = 0;
    for (std::size_t i = 0; i < queries.size(); ++i)
        recall += recall_at_k(index.search(queries[i], k, effort), truths[i]);
    const auto n = static_cast<double>(queries.size());
    return {recall / n, static_cast<double>(index.distances - before) / n};
}

/// Means per query for the three ways to filter.
struct FilterComparison {
    double post_hits = 0, post_recall = 0, post_cost = 0;
    double in_hits = 0, in_recall = 0, in_cost = 0;
    double pre_recall = 0, pre_cost = 0;
};
/// Post-filter, filter-in-traversal and pre-filter on the same queries, with the filter
/// `tag < selectivity`.
inline FilterComparison filtered_comparison(const HNSW& index, const std::vector<Vector>& vectors,
                                            const std::vector<double>& tags, const std::vector<Vector>& queries, int k,
                                            int ef, double selectivity) {
    const Filter allowed = [&](int id) { return tags[id] < selectivity; };
    std::vector<int> allowed_ids;
    for (int id = 0; id < std::ssize(vectors); ++id)
        if (allowed(id)) allowed_ids.push_back(id);
    FilterComparison r;
    for (const Vector& q : queries) {
        const std::vector<Near> truth = brute_force_knn(vectors, q, k, allowed);
        const i64 start = index.distances;
        const std::vector<Near> post = post_filter(index, q, k, ef, allowed);
        const i64 middle = index.distances;
        const std::vector<Near> inside = index.search(q, k, ef, allowed);
        r.post_hits += static_cast<double>(post.size());
        r.post_recall += recall_at_k(post, truth);
        r.post_cost += static_cast<double>(middle - start);
        r.in_hits += static_cast<double>(inside.size());
        r.in_recall += recall_at_k(inside, truth);
        r.in_cost += static_cast<double>(index.distances - middle);
        r.pre_recall += recall_at_k(pre_filter(vectors, q, k, allowed_ids), truth);
        r.pre_cost += static_cast<double>(allowed_ids.size());
    }
    for (double* total :
         {&r.post_hits, &r.post_recall, &r.post_cost, &r.in_hits, &r.in_recall, &r.in_cost, &r.pre_recall, &r.pre_cost})
        *total /= static_cast<double>(queries.size());
    return r;
}

struct DatasetOptions {
    int n = 3000, n_queries = 200, dim = 32, clusters = 24;
    double spread = 0.8;
    int seed = 1, k = 10;
};
struct Dataset {
    std::vector<Vector> data;
    std::vector<double> tags;
    std::vector<Vector> queries;
    std::vector<std::vector<Near>> truths;  ///< the exact top k of every query
};
/// The queries come from the same mixture as the data.
inline Dataset dataset(const DatasetOptions& opt = {}) {
    Tagged all = gaussian_mixture(opt.n + opt.n_queries, opt.dim, opt.clusters, opt.seed, opt.spread);
    Dataset d;
    d.queries.assign(all.vectors.begin() + opt.n, all.vectors.end());
    all.vectors.resize(static_cast<std::size_t>(opt.n));
    all.tags.resize(static_cast<std::size_t>(opt.n));
    d.data = std::move(all.vectors);
    d.tags = std::move(all.tags);
    for (const Vector& q : d.queries) d.truths.push_back(brute_force_knn(d.data, q, opt.k));
    return d;
}

}  // namespace search_geo
