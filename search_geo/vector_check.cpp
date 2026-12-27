/// Correctness checks for vector_search.hpp: every approximate index is measured against exact
/// brute-force k-NN, and the HNSW graph against the invariants of Malkov & Yashunin's design.
///
///   1. HNSW structure: levels follow P(level >= l) = M^-l; every link respects the layer and degree
///      caps (M_max = M, M_max0 = 2M); searching for each inserted vector finds it; with
///      extend_candidates + keep_pruned there are no self-loops (negative control: a selection that
///      does not exclude the node being shrunk links it to itself)
///   2. HNSW search: recall@10 >= 0.95 at ef = 80; recall rises and cost rises with ef; the neighbour
///      heuristic beats "M closest" on clustered data; one-directional links make the graph
///      unsearchable (negative control)
///   3. IVF: nprobe = nlist is exactly brute force; recall rises with nprobe
///   4. Filtered search: pre-filter == brute force on the allowed subset; filtering during the
///      traversal keeps recall at low selectivity; post-filtering returns fewer than k hits (negative
///      control); below a few % selectivity the traversal costs more than the scan
///
///     ./run search_geo/vector_check
#include <set>

#include "common/check.hpp"
#include "common/text.hpp"
#include "search_geo/vector_search.hpp"

using namespace search_geo;

const int N = 1500, K = 10;
Checks checks("Vector search");

struct GraphStats {
    int self_loops = 0;
    bool caps_hold = true;  // every list within its degree cap and without repeats
};
GraphStats graph_stats(const HNSW& index) {
    GraphStats s;
    for (int node = 0; node < std::ssize(index.links); ++node)
        for (std::size_t layer = 0; layer < index.links[node].size(); ++layer) {
            const std::vector<int>& near = index.links[node][layer];
            s.self_loops += std::find(near.begin(), near.end(), node) != near.end();
            s.caps_hold &= std::ssize(near) <= (layer == 0 ? index.M_max0 : index.M_max);
            s.caps_hold &= std::set<int>(near.begin(), near.end()).size() == near.size();
        }
    return s;
}

/// The bug this guards against: shrinking node i's links with extend_candidates pulls in the
/// neighbours of i's neighbours, which include i itself.
class NoSelfExclusion : public HNSW {
  public:
    using HNSW::HNSW;
    std::vector<Near> select_neighbors(const Vector& base, const std::vector<Near>& candidates, int m, int layer,
                                       std::optional<int>) const override {
        return HNSW::select_neighbors(base, candidates, m, layer);
    }
};

void check_extended() {
    const Dataset d = dataset({.n = 500, .n_queries = 50, .k = K});
    const HnswOptions options = {
        .M = 8, .ef_construction = 32, .seed = 2, .extend_candidates = true, .keep_pruned = true};
    HNSW good(options);
    NoSelfExclusion bad(options);
    for (const Vector& v : d.data) good.insert(v), bad.insert(v);
    const GraphStats g = graph_stats(good), b = graph_stats(bad);
    const double recall = evaluate(good, d.queries, d.truths, K, 40).recall;
    checks.report("extend_candidates + keep_pruned: no self-loops, degree caps hold",
                  g.self_loops == 0 && g.caps_hold && recall >= 0.95,
                  f("500 vectors: {} self-loops, recall@10 {:.3f}", g.self_loops, recall));
    checks.report("negative control: shrinking without excluding the node itself creates self-loops",
                  b.self_loops > 0 && b.caps_hold, f("{} self-loops, each wasting a link slot", b.self_loops));
}

void check_structure(const HNSW& index, const Dataset& d) {
    checks.section("1. HNSW structure");
    double worst = 0;
    std::string details;
    for (const int level : {1, 2}) {
        const auto observed =
            std::count_if(index.levels.begin(), index.levels.end(), [&](int l) { return l >= level; });
        const double p = std::pow(index.opt.M, -level), sigma = std::sqrt(N * p * (1 - p));
        worst = std::max(worst, std::abs(static_cast<double>(observed) - N * p) / sigma);
        details += f(">= {}: {} vs {:.1f}{}", level, observed, N * p, level == 1 ? "; " : "");
    }
    checks.report("layer assignment floor(-ln U / ln M): P(level >= l) = M^-l", worst < 4,
                  f("{}, worst {:.1f} sigma", details, worst));

    const GraphStats g = graph_stats(index);
    bool ok = g.self_loops == 0 && g.caps_hold;
    std::size_t max_degree[2] = {0, 0};  // on layer 0, above
    for (std::size_t node = 0; node < index.links.size(); ++node) {
        ok &= std::ssize(index.links[node]) == index.levels[node] + 1;
        for (int layer = 0; layer < std::ssize(index.links[node]); ++layer) {
            const std::vector<int>& near = index.links[node][layer];
            ok &= std::all_of(near.begin(), near.end(), [&](int e) { return index.levels[e] >= layer; });
            max_degree[layer > 0] = std::max(max_degree[layer > 0], near.size());
        }
    }
    ok &= index.levels[index.entry] == index.top &&
          index.top == *std::max_element(index.levels.begin(), index.levels.end());
    checks.report(
        "links stay on their layer, no duplicates, degree <= M_max0 = 2M on layer 0 and <= M_max = M above; entry "
        "point on the top layer",
        ok, f("max degree {} on layer 0, {} above", max_degree[0], max_degree[1]));

    int found10 = 0, found100 = 0;
    for (int id = 0; id < N; ++id) {
        found10 += index.search(d.data[id], 1, 10)[0].id == id;
        found100 += index.search(d.data[id], 1, 100)[0].id == id;
    }
    checks.report("searching for each inserted vector finds it: >= 99% at ef = 10, all at ef = 100",
                  found10 >= 0.99 * N && found100 == N,
                  f("{:,} and {:,} of {:,}: a few nodes are hard to reach with a narrow beam", found10, found100, N));
    check_extended();
}

/// Is every value at least (or, if strictly, more than) the one before it?
bool rises(const std::vector<double>& v, bool strictly = false) {
    for (std::size_t i = 1; i < v.size(); ++i)
        if (v[i] < v[i - 1] || (strictly && v[i] == v[i - 1])) return false;
    return true;
}

void check_search(const HNSW& index, const Dataset& d) {
    checks.section("2. HNSW search vs brute force");
    std::vector<double> recalls, costs;
    std::vector<std::string> shown;
    Quality at80;
    for (const int ef : {10, 20, 40, 80, 160}) {
        const Quality q = evaluate(index, d.queries, d.truths, K, ef);
        if (ef == 80) at80 = q;
        recalls.push_back(q.recall);
        costs.push_back(q.distances);
        shown.push_back(f("ef {}: {:.3f}/{:.0f}", ef, q.recall, q.distances));
    }
    checks.report("recall@10 >= 0.95 at ef = 80, with a fraction of brute-force distance computations",
                  at80.recall >= 0.95 && at80.distances < 0.5 * N,
                  f("recall {:.3f}, {:.0f} distances vs {:,}", at80.recall, at80.distances, N));
    checks.report("recall and cost both rise with ef (the latency/recall knob)", rises(recalls) && rises(costs, true),
                  join(shown, ", "));

    const Dataset tight = dataset({.n = 1000, .n_queries = 100, .clusters = 50, .spread = 0.35, .seed = 4, .k = K});
    const double diverse = evaluate(build_hnsw(tight.data, {.seed = 2}), tight.queries, tight.truths, K, 40).recall;
    const double closest =
        evaluate(build_hnsw(tight.data, {.seed = 2, .heuristic = false}), tight.queries, tight.truths, K, 40).recall;
    checks.report("neighbour-selection heuristic (Algorithm 4) beats 'M closest' on tight clusters",
                  diverse >= 0.99 && diverse >= closest + 0.05,
                  f("recall {:.3f} vs {:.3f} at ef = 40", diverse, closest));

    const Quality one_way =
        evaluate(build_hnsw(d.data, {.seed = 2, .bidirectional = false}), d.queries, d.truths, K, 40);
    checks.report("negative control: without reverse links the graph is not navigable", one_way.recall < 0.1,
                  f("recall {:.3f} after {:.1f} distances per query", one_way.recall, one_way.distances));
}

void check_ivf(const Dataset& d) {
    checks.section("3. IVF");
    const int nlist = static_cast<int>(std::sqrt(N));
    const IVF index(d.data, nlist, 3);
    bool exact = true;
    for (std::size_t i = 0; i < d.queries.size(); ++i) exact &= index.search(d.queries[i], K, nlist) == d.truths[i];
    checks.report("nprobe = nlist scans every list: identical to brute force", exact,
                  f("{} queries, nlist = {}", d.queries.size(), nlist));
    std::vector<double> recalls;
    std::vector<std::string> shown;
    for (const int nprobe : {1, 2, 4, 8, 16}) {
        const Quality q = evaluate(index, d.queries, d.truths, K, nprobe);
        recalls.push_back(q.recall);
        shown.push_back(f("nprobe {}: {:.3f}/{:.0f}", nprobe, q.recall, q.distances));
    }
    checks.report("recall rises with nprobe", rises(recalls), join(shown, ", "));
}

void check_filtered(const HNSW& index, const Dataset& d) {
    checks.section("4. Filtered vector search");
    std::vector<int> allowed_ids;
    for (int id = 0; id < N; ++id)
        if (d.tags[id] < 0.1) allowed_ids.push_back(id);
    const bool exact = std::all_of(d.queries.begin(), d.queries.end(), [&](const Vector& q) {
        return pre_filter(d.data, q, K, allowed_ids) ==
               brute_force_knn(d.data, q, K, [&](int id) { return d.tags[id] < 0.1; });
    });
    checks.report("pre-filter (scan only allowed vectors) == brute force with the filter", exact,
                  f("{} of {:,} allowed", allowed_ids.size(), N));

    const FilterComparison ten = filtered_comparison(index, d.data, d.tags, d.queries, K, 40, 0.1);
    const FilterComparison two = filtered_comparison(index, d.data, d.tags, d.queries, K, 40, 0.02);
    checks.report("filter inside the HNSW traversal keeps recall >= 0.95 at 10% and 2% selectivity",
                  ten.in_recall >= 0.95 && two.in_recall >= 0.95,
                  f("10%: {:.3f}, 2%: {:.3f}", ten.in_recall, two.in_recall));
    checks.report("negative control: post-filtering the top ef = 40 returns fewer than k hits", two.post_hits < K / 2.0,
                  f("2% selectivity: {:.1f} of {} hits, recall {:.3f}", two.post_hits, K, two.post_recall));
    checks.report("at 2% selectivity the filtered traversal costs more than scanning the subset",
                  two.in_cost > two.pre_cost,
                  f("{:.0f} vs {:.0f} distances: a planner should pre-filter", two.in_cost, two.pre_cost));
}

int main() {
    const Dataset d = dataset({.n = N, .n_queries = 100, .k = K});  // 32 dimensions, overlapping clusters
    const HNSW index = build_hnsw(d.data, {.M = 8, .ef_construction = 64, .seed = 2});
    check_structure(index, d);
    check_search(index, d);
    check_ivf(d);
    check_filtered(index, d);
    return checks.finish();
}
