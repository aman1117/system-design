/// Draws every figure of search_geo/README.md from the module's own code (real runs, fixed seeds) into
/// search_geo/images/*.svg.
///
///     ./run search_geo/make_figures                  # all figures
///     ./run search_geo/make_figures geohash_grid     # only the named figure(s)
#include <map>
#include <set>

#include "common/args.hpp"
#include "common/plot.hpp"
#include "common/text.hpp"
#include "search_geo/distributed_search.hpp"
#include "search_geo/driver_index.hpp"
#include "search_geo/geohash.hpp"
#include "search_geo/inverted_index.hpp"
#include "search_geo/quadtree.hpp"
#include "search_geo/space_curves.hpp"
#include "search_geo/trie.hpp"
#include "search_geo/vector_search.hpp"

using namespace search_geo;
using namespace lab::plot;

const double LAT0 = 48.8584, LNG0 = 2.2945;  // the Eiffel Tower

/// n values from lo to hi, each a constant factor above the one before: evenly spaced on a log axis.
Vec log_spaced(double lo, double hi, int n) {
    Vec v;
    for (int i = 0; i < n; ++i) v.push_back(lo * std::pow(hi / lo, i / (n - 1.0)));
    return v;
}
/// f(x) for every x.
template <class X, class F>
Vec map_to(const std::vector<X>& xs, F fn) {
    Vec v;
    for (const X& x : xs) v.push_back(fn(x));
    return v;
}

// ---------------------------------------------------------------- 1. compression

void fig_compression() {
    const InvertedIndex index = build_index(synthetic_corpus(20000, {.vocab_size = 5000, .seed = 1}));
    const double n = index.n_docs();
    struct Dots {
        Vec df, bits;
        std::set<std::pair<long, long>> taken;
        void add(double x, double y) {  // terms that would land on the same spot get one dot
            if (taken.insert({std::lround(120 * std::log10(x)), std::lround(12 * y)}).second)
                df.push_back(x), bits.push_back(y);
        }
    };
    Dots varint, packed;
    i64 packed_total = 0;
    for (const auto& [term, p] : index.postings) {
        const i64 bytes = block_packed_bytes(p.docs);
        packed_total += bytes;
        const auto df = static_cast<double>(p.docs.size());
        if (df < 5) continue;
        varint.add(df, 8 * static_cast<double>(doc_id_bytes(p.docs)) / df);
        packed.add(df, 8 * static_cast<double>(bytes) / df);
    }
    const Vec share = log_spaced(5 / n, 0.999, 200);  // q = df / N
    const Vec entropy = map_to(share, [](double q) { return (-q * std::log2(q) - (1 - q) * std::log2(1 - q)) / q; });

    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2, {.width_ratios = {1.55, 1}, .height_ratios = {}});
    ax[0]->axhline(32, color("k"), lw(1.5), label("raw 32-bit doc id"));
    ax[0]->scatter(varint.df, varint.bits, ms(3.2), alpha(0.55), color("C0"), label("delta + varint"));
    ax[0]->scatter(packed.df, packed.bits, ms(3.2), alpha(0.55), color("C1"), label("delta + 128-block bit packing"));
    ax[0]->plot(map_to(share, [&](double q) { return q * n; }), entropy, "k--", lw(1.3),
                label("entropy of random gaps (ideal coder)"));
    ax[0]->annotate("varint stops at 8 bits", {5000, 8.2}, {4500, 14}, ha("center"), color("C0"));
    ax[0]->set_xscale("log").set_ylim(0, 36);
    ax[0]->set_xlabel("document frequency df of the term (log scale)");
    ax[0]->set_ylabel("bits per posting (doc id only)");
    ax[0]->set_title(f("Postings compression per term ({:,.0f} docs, Zipf vocabulary)", n));
    ax[0]->legend(loc("upper right"), anchor(1.0, 0.86));

    const InvertedIndex::Sizes s = index.compressed_size();
    const std::vector<std::string> names = {"ids\nraw", "ids\nvarint", "ids\nbit-packed", "ids+tf+pos\nraw",
                                            "ids+tf+pos\nvarint"};
    const Vec mb = map_to(std::vector<i64>{s.raw_ids, s.packed_ids, packed_total, s.raw, s.packed},
                          [](i64 bytes) { return static_cast<double>(bytes) / 1e6; });
    ax[1]->bar(names, mb, 0.75, colors({"#9a9a9a", "C0", "C1", "#666666", "C0"}));
    for (std::size_t i = 0; i < mb.size(); ++i)
        ax[1]->text(static_cast<double>(i), mb[i] + 0.2, f("{:.2f}", mb[i]), ha("center"), va("bottom"));
    ax[1]->set_ylim(0, 15);
    ax[1]->set_ylabel("index size (MB)");
    ax[1]->set_title("Whole index");
    fig.save("search_geo/images/postings_compression.svg");
}

// ---------------------------------------------------------------- 2. the shape of BM25

void fig_bm25() {
    const int n = 100'000, df = 1000, avgdl = 1000;
    Vec tf;
    for (int t = 0; t <= 20; ++t) tf.push_back(t);
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(tf, map_to(tf, [&](double t) { return tfidf_term(static_cast<int>(t), df, n); }), "k--",
                label("TF-IDF: tf · ln(N/df)"));
    int c = 0;
    for (const double k1 : {0.5, 1.2, 2.0}) {
        const std::string col = f("C{}", c++);
        ax[0]->plot(tf, map_to(tf, [&](double t) { return bm25_term(static_cast<int>(t), df, avgdl, avgdl, n, k1); }),
                    color(col), lw(2), label(f("BM25, k1 = {:.1f} (dotted: its cap, idf · {:.1f})", k1, k1 + 1)));
        ax[0]->axhline(bm25_idf(df, n) * (k1 + 1), color(col), ls(":"), lw(1.2));
    }
    ax[0]->set_ylim(0, 40);
    ax[0]->set_xlabel("term frequency tf in the document");
    ax[0]->set_ylabel("score contribution of one term");
    ax[0]->set_title("tf saturation (N = 100,000, df = 1,000, dl = avgdl)");
    ax[0]->legend(loc("upper right"));

    Vec ratio;
    for (int i = 0; i < 100; ++i) ratio.push_back(0.1 + 4.9 * i / 99);
    struct Strength {
        double b;
        std::string name;
    };
    for (const Strength& s :
         {Strength{0, "b = 0 (length ignored)"}, Strength{B, "b = 0.75 (Lucene default)"}, Strength{1, "b = 1"}}) {
        const auto score = [&](double r) {
            return bm25_term(3, df, static_cast<int>(std::lround(r * avgdl)), avgdl, n, K1, s.b);
        };
        ax[1]->plot(ratio, map_to(ratio, score), lw(2), label(s.name));
    }
    ax[1]->set_xlabel("document length / average length (dl / avgdl)");
    ax[1]->set_ylabel("score contribution (tf = 3)");
    ax[1]->set_title("Length normalisation (k1 = 1.2)");
    ax[1]->legend(loc("upper right"));
    fig.save("search_geo/images/bm25_shape.svg");
}

// ---------------------------------------------------------------- 3. fan-out tail

void fig_fanout() {
    const Vec shards = {1, 2, 4, 8, 16, 32, 64, 128, 256};
    Vec p50, p99, hedged, slow;
    for (const double shard_count : shards) {
        const int s = static_cast<int>(shard_count);
        const std::vector<double> ms = simulate_fanout(s, {.trials = 2000, .seed = s}).latencies;
        p50.push_back(percentile_at_rank(ms, 50));
        p99.push_back(percentile_at_rank(ms, 99));
        hedged.push_back(
            percentile_at_rank(simulate_fanout(s, {.trials = 2000, .seed = s, .hedge_after = 20.0}).latencies, 99));
        slow.push_back(static_cast<double>(std::count_if(ms.begin(), ms.end(), [](double t) { return t > 40; })) /
                       2000);
    }
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(shards, p99, "s-", color("C1"), label("p99"));
    ax[0]->plot(shards, p50, "o-", color("C0"), label("p50"));
    ax[0]->plot(shards, hedged, "^--", color("C2"), label("p99 with hedging after 20 ms"));
    ax[0]->set_ylim(0, 175);
    ax[0]->set_ylabel("query latency (ms)");
    ax[0]->set_title("Scatter-gather waits for the slowest shard");
    ax[0]->legend(loc("center"), anchor(0.42, 0.56));

    Vec all;
    for (int s = 1; s <= 256; ++s) all.push_back(s);
    ax[1]->plot(all, map_to(all, [](double s) { return p_any_slow(0.01, static_cast<int>(s)); }), "k-",
                label("$1 - (1 - 0.01)^S$"));
    ax[1]->plot(shards, slow, "o", color("C0"), label("simulated"));
    ax[1]->set_ylim(0, 1);
    ax[1]->set_ylabel("P(query hits at least 1 slow shard)");
    ax[1]->set_title("1% slow shard calls → most queries slow at high fan-out");
    ax[1]->legend(loc("upper left"));
    for (Axes* a : ax) a->set_xscale("log", 2).set_xlabel("shards per query (fan-out)");
    fig.save("search_geo/images/scatter_gather_tail.svg");
}

// ---------------------------------------------------------------- 4. vector search

void fig_vector_search() {
    const int n = 3000, k = 10, nlist = static_cast<int>(std::sqrt(n));
    const Dataset d = dataset({.n = n, .k = k});
    Figure fig(14, 4.9);
    const auto ax = fig.subplots(1, 3);
    // Recall against cost, one marker per knob setting.
    const auto curve = [&](const auto& index, const std::vector<int>& efforts, const std::string& look,
                           const std::string& col, const std::string& name) {
        Vec cost, recall;
        for (const int effort : efforts) {
            const Quality q = evaluate(index, d.queries, d.truths, k, effort);
            cost.push_back(q.distances);
            recall.push_back(q.recall);
        }
        ax[0]->plot(cost, recall, look, color(col), label(name));
    };
    const HNSW hnsw8 = build_hnsw(d.data, {.M = 8, .seed = 2});
    const std::vector<int> efs = {10, 20, 40, 80, 160, 320};
    curve(build_hnsw(d.data, {.M = 4, .seed = 2}), efs, "o-", "C0", "HNSW M = 4 (ef 10 to 320)");
    curve(hnsw8, efs, "s-", "C1", "HNSW M = 8 (ef 10 to 320)");
    curve(build_hnsw(d.data, {.M = 16, .seed = 2}), efs, "^-", "C2", "HNSW M = 16 (ef 10 to 320)");
    curve(IVF(d.data, nlist, 3), {1, 2, 4, 8, 16, 32}, "D--", "C3", f("IVF nlist = {} (nprobe 1 to 32)", nlist));
    ax[0]->axvline(n, color("k"), lw(1.2), ls(":"));
    ax[0]->text(2750, 0.72, "brute force: 3,000", rotation(90), ha("right"), va("center"));
    ax[0]->set_xscale("log").set_xlim(80, 3600).set_ylim(0.38, 1.03);
    ax[0]->set_xlabel("distance computations per query (log)");
    ax[0]->set_ylabel("recall@10 vs exact k-NN");
    ax[0]->set_title("ANN: recall vs cost (3,000 vectors, 32 dims)");
    ax[0]->legend(loc("lower center"), anchor(0.5, 0.01));

    const Vec selectivity = {0.5, 0.3, 0.2, 0.1, 0.05, 0.02, 0.01};
    std::vector<FilterComparison> rows;
    for (const double s : selectivity) rows.push_back(filtered_comparison(hnsw8, d.data, d.tags, d.queries, k, 40, s));
    const Vec percent = map_to(selectivity, [](double s) { return 100 * s; });
    const auto column = [&](double FilterComparison::* field) {
        return map_to(rows, [&](const FilterComparison& r) { return r.*field; });
    };
    ax[1]->plot(percent, column(&FilterComparison::in_recall), "o-", color("C0"),
                label("filter inside traversal: recall"));
    ax[1]->plot(percent, column(&FilterComparison::post_recall), "s-", color("C1"),
                label("post-filter top 40: recall"));
    ax[1]->plot(percent, map_to(rows, [&](const FilterComparison& r) { return r.post_hits / k; }), "s:", color("C1"),
                alpha(0.6), label("post-filter: hits returned / k"));
    ax[1]->set_ylim(0, 1.05);
    ax[1]->set_ylabel("fraction");
    ax[1]->set_title("Post-filtering loses results as filters narrow");
    ax[1]->legend(loc("center left"), anchor(0.02, 0.62));

    ax[2]->plot(percent, column(&FilterComparison::in_cost), "o-", color("C0"), label("HNSW, filter inside traversal"));
    ax[2]->plot(percent, column(&FilterComparison::pre_cost), "D-", color("C2"), label("pre-filter, then exact scan"));
    ax[2]->plot(percent, column(&FilterComparison::post_cost), "s:", color("C1"),
                label("post-filter (an unfiltered search)"));
    ax[2]->set_yscale("log").set_ylim(9, 5000);
    ax[2]->set_ylabel("distance computations per query (log)");
    ax[2]->set_title("Cost: a planner should switch to the scan");
    ax[2]->legend(loc("lower right"));
    for (Axes* a : {ax[1], ax[2]}) a->set_xscale("log").set_xlabel("filter selectivity (% of vectors allowed, log)");
    fig.save("search_geo/images/vector_search.svg");
}

// ---------------------------------------------------------------- 5. typeahead

void fig_typeahead() {
    const std::vector<std::string> log = query_log(300'000, 20'000, 5);
    TopKTrie trie(10);
    for (const auto& [term, count] : tally(log)) trie.set_count(term, count);
    Random rng(1);
    const std::vector<std::string> sample = rng.sample(log, 400);
    const Vec lengths = {0, 1, 2, 3, 4, 5, 6};
    const Vec uncached = map_to(lengths, [&](double length) {
        double visited = 0, queries = 0;
        for (const std::string& q : sample)
            if (static_cast<double>(q.size()) >= length)
                visited += trie.suggest_uncached(q.substr(0, static_cast<std::size_t>(length))).visited, ++queries;
        return visited / queries;
    });

    // For every node: how many terms are below it. A list of k suggestions holds min(k, that many).
    struct Below {
        int depth, terms;
    };
    std::vector<Below> nodes;
    const std::function<int(const TopKTrie::Node&, int)> count_terms = [&](const TopKTrie::Node& node, int depth) {
        int terms = node.count > 0;
        for (const auto& [letter, child] : node.children) terms += count_terms(*child, depth + 1);
        nodes.push_back({depth, terms});
        return terms;
    };
    count_terms(trie.root, 0);
    const Vec ks = {1, 2, 5, 10, 20, 50};
    const auto entries = [&](int min_depth, int max_depth) {
        return map_to(ks, [&](double k) {
            double sum = 0;
            for (const Below& b : nodes)
                if (min_depth <= b.depth && b.depth <= max_depth) sum += std::min(k, static_cast<double>(b.terms));
            return sum / 1e3;
        });
    };

    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(lengths, uncached, "o-", label("uncached: walk the whole subtree"));
    ax[0]->plot(lengths, map_to(lengths, [](double n) { return std::max(1.0, n); }), "s-",
                label("cached top-k: walk the prefix"));
    ax[0]->set_yscale("log").set_ylim(0.7, 1e5);
    ax[0]->set_xlabel("prefix length typed (characters)");
    ax[0]->set_ylabel("trie nodes visited per keystroke (log)");
    ax[0]->set_title(f("Cost per keystroke ({:,} distinct queries)", trie.counts.size()));
    ax[0]->legend(loc("upper right"));
    ax[1]->plot(ks, entries(0, INT_MAX), "o-", label("trie: top-k cached at every node"));
    ax[1]->plot(ks, entries(1, 4), "s-", label("prefix hash table, prefixes 1-4"));
    ax[1]->axhline(static_cast<double>(nodes.size()) / 1e3, color("#888888"), ls(":"), lw(1.5),
                   label(f("trie nodes ({:.0f}k)", nodes.size() / 1e3)));
    ax[1]->set_xscale("log").set_xticks(ks).set_ylim(0, 105);
    ax[1]->set_xlabel("k (suggestions cached per prefix), log scale");
    ax[1]->set_ylabel("cached entries (thousands)");
    ax[1]->set_title("Memory price of caching");
    ax[1]->legend(loc("upper left"));
    fig.save("search_geo/images/typeahead_cost.svg");
}

// ---------------------------------------------------------------- 6. geohash cells around a query

LatLng from_metres(double north, double east) {
    return {LAT0 + north / M_PER_DEG, LNG0 + east / (M_PER_DEG * std::cos(radians(LAT0)))};
}
/// Metres east and north of the Eiffel Tower: on a map this small the Earth is flat.
XY to_metres(double lat, double lng) {
    return {(lng - LNG0) * M_PER_DEG * std::cos(radians(LAT0)), (lat - LAT0) * M_PER_DEG};
}

/// Synthetic places: 60% around four hubs, the rest spread evenly.
std::vector<LatLng> paris_points(int n, int seed) {
    struct Hub {
        double north, east, spread;
    };
    const std::vector<Hub> hubs = {{0, 0, 500}, {700, -900, 300}, {-600, 800, 350}, {900, 1100, 250}};
    Random rng(seed);
    std::vector<LatLng> points;
    for (int i = 0; i < n; ++i) {
        double north, east;
        if (rng.random() < 0.6) {
            const Hub& h = rng.choice(hubs);
            north = rng.gauss(h.north, h.spread);
            east = rng.gauss(h.east, h.spread);
        } else {
            north = rng.uniform(-1800, 1800);
            east = rng.uniform(-1800, 1800);
        }
        points.push_back(from_metres(north, east));
    }
    return points;
}

void fig_geohash_grid() {
    const std::vector<LatLng> points = paris_points(1500, 2);
    const GeohashIndex index(points);
    const double r = 500;
    const int p = choose_precision(LAT0, r);
    const std::string center = encode(LAT0, LNG0, p);
    const std::vector<std::string> block = nearby_3x3(LAT0, LNG0, r);
    const std::vector<int> hits = index.radius(LAT0, LNG0, r).ids;
    const std::size_t own = index.query_cells(LAT0, LNG0, r, {center}).ids.size();

    Figure fig(8.4, 8.6);
    Axes& ax = fig.axes();
    const auto in_block = [&](const std::string& cell) { return std::binary_search(block.begin(), block.end(), cell); };
    const double half_x = 1980, half_y = 2010;
    for (const std::string& cell : cover_circle(LAT0, LNG0, 3200, p)) {  // enough to fill the picture
        const Box b = search_geo::bbox(cell);
        const XY low = to_metres(b.lat_lo, b.lng_lo), high = to_metres(b.lat_hi, b.lng_hi);
        if (high.x < -half_x || low.x > half_x || high.y < -half_y || low.y > half_y) continue;
        const bool inside = in_block(cell);
        if (inside) ax.rect(low.x, low.y, high.x - low.x, high.y - low.y, fc("#ffeedd"), zorder(0));
        ax.rect(low.x, low.y, high.x - low.x, high.y - low.y, ec(inside ? "C1" : "#c4c4c4"), lw(inside ? 1.8 : 0.7),
                zorder(inside ? 1.5 : 1));
        const double name_x = (low.x + high.x) / 2, name_y = high.y - 0.13 * (high.y - low.y);
        if (std::abs(name_x) < half_x - 180 && name_y < half_y)
            ax.text(name_x, name_y, cell, ha("center"), va("center"), fontsize(10), mono(),
                    color(inside ? "#c85a00" : "#777777"), zorder(6), bbox("white", "none", 0.15, 0.85));
    }
    struct Group {
        Vec x, y;
    } other, near, hit;
    for (int id = 0; id < std::ssize(points); ++id) {
        const XY at = to_metres(points[id].lat, points[id].lng);
        Group& g = std::binary_search(hits.begin(), hits.end(), id)      ? hit
                   : in_block(encode(points[id].lat, points[id].lng, p)) ? near
                                                                         : other;
        g.x.push_back(at.x), g.y.push_back(at.y);
    }
    ax.scatter(other.x, other.y, ms(3), color("#b5b5b5"), label("not scanned"));
    ax.scatter(near.x, near.y, ms(3.6), color("C0"),
               label(f("candidate in 3x3, farther than 500 m ({})", near.x.size())));
    ax.scatter(hit.x, hit.y, ms(4), color("C3"), label(f("hit, within 500 m ({})", hit.x.size())));
    ax.circle(0, 0, r, ec("k"), lw(1.8), zorder(4));
    ax.plot({0}, {0}, "*", color("k"), ms(16), zorder(5), label("you (Eiffel Tower) and the 500 m circle"));
    ax.set_xlim(-half_x, half_x).set_ylim(-half_y, half_y).set_aspect_equal();
    ax.set_xlabel("metres east of the Eiffel Tower");
    ax.set_ylabel("metres north");
    ax.set_title(
        f("Geohash precision {} cells: the 3x3 block (orange) holds every hit;\nthe centre cell {} alone holds only {} "
          "of {}",
          p, center, own, hits.size()));
    ax.legend(loc("upper center"), anchor(0.5, -0.085), ncol(2), fontsize(10.5), no_frame());
    fig.save("search_geo/images/geohash_grid.svg");
}

// ---------------------------------------------------------------- 7. geohash query cost

void fig_geo_cost() {
    Random rng(4);
    std::vector<LatLng> points;
    for (int i = 0; i < 60'000; ++i) {
        const double north = rng.gauss(0, 6000), east = rng.gauss(0, 6000);
        points.push_back(from_metres(north, east));
    }
    const GeohashIndex index(points);
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    struct Query {
        double radius;
        std::vector<int> precisions;
        std::string color;
    };
    for (const Query& q : {Query{1000, {3, 4, 5, 6, 7, 8}, "C0"}, Query{5000, {2, 3, 4, 5, 6, 7}, "C1"}}) {
        std::vector<GeohashIndex::Result> covers;
        for (const int p : q.precisions) covers.push_back(index.radius(LAT0, LNG0, q.radius, p));
        const GeohashIndex::Result block = index.radius(LAT0, LNG0, q.radius);
        const double block_p = choose_precision(LAT0, q.radius);
        const std::string km = f("{:.0f} km", q.radius / 1000);
        ax[0]->plot(q.precisions, map_to(covers, [](const auto& c) { return static_cast<double>(c.cells); }), "o-",
                    color(q.color), label("exact cover, r = " + km));
        ax[0]->plot({block_p}, {static_cast<double>(block.cells)}, "*", color(q.color), ms(15), mec("white"), mew(0.8),
                    label(f("3x3 at precision {:.0f}, r = {}", block_p, km)));
        ax[1]->plot(q.precisions, map_to(covers, [](const auto& c) { return static_cast<double>(c.candidates); }), "o-",
                    color(q.color), label("exact cover, r = " + km));
        ax[1]->plot({block_p}, {static_cast<double>(block.candidates)}, "*", color(q.color), ms(15), mec("white"),
                    mew(0.8), label(f("3x3 at precision {:.0f}, r = {}", block_p, km)));
        ax[1]->axhline(static_cast<double>(block.ids.size()), color(q.color), ls(":"), lw(1.4),
                       label(f("true hits, r = {} ({:,})", km, block.ids.size())));
    }
    ax[0]->set_yscale("log");
    ax[0]->set_ylabel("cells = key-range seeks (log)");
    ax[0]->set_title("Finer cells: more seeks");
    ax[0]->legend(loc("upper left"));
    ax[1]->set_yscale("log").set_ylim(500, 1e5);
    ax[1]->set_ylabel("points read and distance-tested (log)");
    ax[1]->set_title("Coarser cells: more wasted reads (60,000 points)");
    ax[1]->legend(loc("lower left"), anchor(0.01, 0.12));
    for (Axes* a : ax) a->set_xlabel("geohash precision (characters)");
    fig.save("search_geo/images/geo_query_cost.svg");
}

// ---------------------------------------------------------------- 8. quadtree

void fig_quadtree() {
    const std::vector<XY> points = clustered_points(6000, 1);
    QuadTree tree({0, 0, 100, 100}, 16);
    for (int id = 0; id < std::ssize(points); ++id) tree.insert(id, points[id]);
    const std::vector<const QuadTree::Node*> leaves = tree.leaves();

    Figure fig(13, 6.2);
    const auto ax = fig.subplots(1, 2, {.width_ratios = {1.1, 1}, .height_ratios = {}});
    // One path for all dots and one for all borders keeps the file small: NaN lifts the pen.
    const double lift = std::nan("");
    Vec x, y;
    for (const XY& p : points) x.insert(x.end(), {p.x - 0.16, p.x + 0.16, lift}), y.insert(y.end(), {p.y, p.y, lift});
    ax[0]->plot(x, y, color("C0"), lw(1.5));
    x.clear(), y.clear();
    for (const QuadTree::Node* leaf : leaves) {
        const Rect& r = leaf->rect;
        x.insert(x.end(), {r.x0, r.x1, r.x1, lift}),
            y.insert(y.end(), {r.y0, r.y0, r.y1, lift});  // bottom and right side
    }
    ax[0]->plot(x, y, color("C3"), lw(0.6));
    ax[0]->rect(0, 0, 100, 100, ec("C3"), lw(0.8));
    ax[0]->set_xlim(0, 100).set_ylim(0, 100).set_aspect_equal();
    ax[0]->set_xlabel("x (km)");
    ax[0]->set_ylabel("y (km)");
    ax[0]->set_title(f("Quadtree, capacity 16: {:,} leaves, depth {}", leaves.size(), tree.stats().depth));

    const int side = 32;
    Vec grid(static_cast<std::size_t>(side) * side), held;
    for (const XY& p : points)
        ++grid[static_cast<std::size_t>(p.x * side / 100) * side + static_cast<std::size_t>(p.y * side / 100)];
    for (const QuadTree::Node* leaf : leaves) held.push_back(static_cast<double>(leaf->points.size()));
    const double fullest = *std::max_element(grid.begin(), grid.end());
    Vec bins;
    for (int b = 0; b < fullest + 10; b += 5) bins.push_back(b);
    ax[1]->hist(grid, bins, color("C0"), alpha(0.6),
                label(f("fixed 32 x 32 grid (1,024 cells, fullest {:.0f})", fullest)));
    ax[1]->hist(
        held, bins, color("C1"), alpha(0.7),
        label(f("quadtree leaves ({:,}, fullest {:.0f})", leaves.size(), *std::max_element(held.begin(), held.end()))));
    ax[1]->set_yscale("log").set_ylim(0.7, 1500);
    ax[1]->set_xlabel("points per cell");
    ax[1]->set_ylabel("number of cells (log)");
    ax[1]->set_title("Fixed grid: empty deserts and overloaded downtowns");
    ax[1]->legend(loc("upper right"));
    fig.save("search_geo/images/quadtree.svg");
}

// ---------------------------------------------------------------- 9. space-filling curves

void fig_curves() {
    Figure fig(14, 4.9);
    const auto ax = fig.subplots(1, 3);
    const auto draw = [](Axes& a, const std::string& name, KeyToCell cell_of, CellToKey key_of) {
        Vec x, y;
        for (const auto& [cx, cy] : path(cell_of, 3)) x.push_back(cx), y.push_back(cy);
        a.rect(1.5, 2.5, 3, 3, fc("#fbe3e3"), ec("C3"), lw(2), zorder(0));
        a.plot(x, y, "o-", color("C0"), lw(1.6), ms(4.5));
        a.plot({x.front()}, {y.front()}, "o", color("C2"), ms(10), zorder(4));
        a.plot({x.back()}, {y.back()}, "o", color("C3"), ms(10), zorder(4));
        a.set_xlim(-0.5, 7.5).set_ylim(-0.5, 7.5).set_aspect_equal();
        a.set_xticks({0, 1, 2, 3, 4, 5, 6, 7}).set_yticks({0, 1, 2, 3, 4, 5, 6, 7});
        a.set_xlabel("cell x");
        a.set_ylabel("cell y");
        a.set_title(f("{}: the 3x3 query = {} key ranges", name, ranges_for_rect(key_of, 2, 3, 4, 5, 3)));
    };
    draw(*ax[0], "Z-order (geohash)", z_xy, z_index);
    draw(*ax[1], "Hilbert (S2)", hilbert_xy, hilbert_index);
    const Vec sides = {1, 2, 4, 8, 16, 32};
    const auto seeks = [&](CellToKey key_of) {
        return map_to(sides, [&](double s) { return mean_ranges(key_of, 6, static_cast<int>(s), 150); });
    };
    ax[2]->plot(sides, seeks(z_index), "o-", label("Z-order"));
    ax[2]->plot(sides, seeks(hilbert_index), "s-", label("Hilbert"));
    ax[2]->set_xscale("log", 2).set_yscale("log");
    ax[2]->set_xlabel("side of the query square (cells), 64 x 64 grid");
    ax[2]->set_ylabel("mean contiguous key ranges (log)");
    ax[2]->set_title("Seeks per query");
    ax[2]->legend(loc("upper left"));
    fig.save("search_geo/images/space_curves.svg");
}

// ---------------------------------------------------------------- 10. driver grid

void fig_drivers() {
    const Vec sizes_km = {0.05, 0.1, 0.2, 0.35, 0.5, 0.75, 1.0, 1.5, 2.0, 3.0};
    const Vec churn = map_to(sizes_km, [](double c) {
        const GridIndex g = simulate(c, {.drivers = 3000, .ticks = 6, .city_km = 30.0, .seed = 3});
        return static_cast<double>(g.cell_changes) / static_cast<double>(g.updates);
    });
    Random rng(5);
    std::vector<XY> queries;
    for (int i = 0; i < 60; ++i) {
        const double x = rng.uniform(5, 45), y = rng.uniform(5, 45);
        queries.push_back({x, y});
    }
    Vec examined_radius, examined_knn, cells_radius, cells_knn;  // means per query
    for (const double c : sizes_km) {
        const GridIndex g = simulate(c, {.drivers = 20000, .ticks = 1, .seed = 4});
        double er = 0, ek = 0, cr = 0, ck = 0;
        for (const XY& q : queries) {
            er += g.radius(q.x, q.y, 1.0).examined;
            const auto low = g.cell_of(q.x - 1, q.y - 1), high = g.cell_of(q.x + 1, q.y + 1),
                       here = g.cell_of(q.x, q.y);
            cr += (high.first - low.first + 1) * (high.second - low.second + 1);
            const int r = g.knn(q.x, q.y, 5).rings - 1;
            ck += (2 * r + 1) * (2 * r + 1);
            for (int i = here.first - r; i <= here.first + r; ++i)
                for (int j = here.second - r; j <= here.second + r; ++j)
                    if (const auto it = g.cells.find({i, j}); it != g.cells.end())
                        ek += static_cast<double>(it->second.size());
        }
        examined_radius.push_back(er / 60), examined_knn.push_back(ek / 60), cells_radius.push_back(cr / 60),
            cells_knn.push_back(ck / 60);
    }
    const Vec metres = map_to(sizes_km, [](double c) { return 1000 * c; }), smooth = log_spaced(45, 3300, 100);

    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(smooth, map_to(smooth, [](double m) { return p_cross_formula(0.04, m / 1000); }), "k-",
                label("$4s/(\\pi c) - s^2/(\\pi c^2)$"));
    ax[0]->plot(metres, churn, "o", color("C0"), ms(7), label("simulated (3,000 drivers)"));
    ax[0]->set_ylabel("fraction of updates that change cell (log)");
    ax[0]->set_title("Index churn: 10 m/s, update every 4 s (s = 40 m)");
    ax[0]->legend(loc("upper right"));
    ax[1]->plot(metres, examined_radius, "o-", color("C0"), label("drivers examined, radius 1 km"));
    ax[1]->plot(metres, examined_knn, "s-", color("C1"), label("drivers examined, 5 nearest"));
    ax[1]->plot(metres, cells_radius, "o--", color("C0"), alpha(0.55), label("cells probed, radius 1 km"));
    ax[1]->plot(metres, cells_knn, "s--", color("C1"), alpha(0.55), label("cells probed, 5 nearest"));
    ax[1]->set_ylabel("drivers examined / cells probed per query (log)");
    ax[1]->set_title("Query cost (20,000 drivers in 50 x 50 km)");
    ax[1]->legend(loc("upper center"), anchor(0.56, 1.0));
    for (Axes* a : ax) a->set_xscale("log").set_yscale("log").set_xlabel("grid cell size c (m), log");
    fig.save("search_geo/images/driver_grid.svg");
}

int main(int argc, char** argv) {
    const std::vector<std::pair<std::string, void (*)()>> figures = {
        {"compression", fig_compression}, {"bm25", fig_bm25},
        {"fanout", fig_fanout},           {"vector_search", fig_vector_search},
        {"typeahead", fig_typeahead},     {"geohash_grid", fig_geohash_grid},
        {"geo_cost", fig_geo_cost},       {"quadtree", fig_quadtree},
        {"curves", fig_curves},           {"drivers", fig_drivers}};
    std::vector<std::string> known;
    for (const auto& [name, draw] : figures) known.push_back(name);
    Args args(argc, argv, "Draw the figures of search_geo/README.md.");
    const std::vector<std::string> wanted = args.positional("figure ...", "only these: " + join(known, ", "));
    args.done();
    for (const std::string& w : wanted)
        if (std::find(known.begin(), known.end(), w) == known.end()) {
            eprint("unknown figure {}; choose from {}", w, join(known, ", "));
            return 1;
        }
    for (const auto& [name, draw] : figures)
        if (wanted.empty() || std::find(wanted.begin(), wanted.end(), name) != wanted.end()) draw();
}
