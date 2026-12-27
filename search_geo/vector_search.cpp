/// Vector search at work: recall against cost for HNSW (beam width ef, degree M, how neighbours are
/// chosen) and IVF (nprobe), and three ways to combine a search with a filter.
///
///     ./run search_geo/vector_search
#include "common/fmt.hpp"
#include "search_geo/vector_search.hpp"

using namespace search_geo;

const int N = 3000, DIM = 32, K = 10;

void show_ef(const HNSW& index, const Dataset& d) {
    print("\n1. HNSW: recall and cost vs ef (M = 8, M_max0 = 16, ef_construction = 64)");
    std::vector<i64> counts, expected;
    for (const auto& [level, count] : index.level_histogram()) {
        counts.push_back(count);
        expected.push_back(round_even(N * (std::pow(8.0, -level) - std::pow(8.0, -(level + 1)))));
    }
    print(
        "   build: {:,.0f} distance computations per insert; nodes whose top layer is 0, 1, 2...: {} (expected n(M^-l "
        "- M^-(l+1)): {})",
        static_cast<double>(index.distances) / N, counts, expected);
    print("   memory: {:,.0f} KB including {:,.0f} KB of float32 vectors", index.memory_bytes(DIM) / 1e3,
          N * DIM * 4 / 1e3);
    for (const int ef : {10, 20, 40, 80, 160}) {
        const Quality q = evaluate(index, d.queries, d.truths, K, ef);
        print("   ef = {:>3}: recall@10 {:.3f}, {:5.0f} distances ({:4.1f}% of brute force)", ef, q.recall, q.distances,
              100 * q.distances / N);
    }
}

void show_degree(const Dataset& d) {
    print("\n2. HNSW: graph degree M at ef = 40");
    for (const int m : {4, 8, 16}) {
        const HNSW index = build_hnsw(d.data, {.M = m, .seed = 2});
        const double build = static_cast<double>(index.distances) / N;
        const Quality q = evaluate(index, d.queries, d.truths, K, 40);
        print("   M = {:>2}: recall@10 {:.3f}, {:5.0f} distances, {:,.0f} KB, build {:,.0f} distances per insert", m,
              q.recall, q.distances, index.memory_bytes(DIM) / 1e3, build);
    }
}

void show_neighbour_selection(const Dataset& overlapping) {
    print("\n3. Neighbour selection: heuristic vs the M closest, ef = 40");
    const auto compare = [](const std::string& label, const Dataset& d) {
        const Quality diverse = evaluate(build_hnsw(d.data, {.seed = 2}), d.queries, d.truths, K, 40);
        const Quality closest =
            evaluate(build_hnsw(d.data, {.seed = 2, .heuristic = false}), d.queries, d.truths, K, 40);
        print("   {}: heuristic recall {:.3f} ({:.0f} distances), M closest {:.3f} ({:.0f})", label, diverse.recall,
              diverse.distances, closest.recall, closest.distances);
    };
    compare("overlapping clusters", overlapping);
    compare("tight clusters     ", dataset({.n = N, .dim = DIM, .clusters = 50, .spread = 0.35, .seed = 4, .k = K}));
    const HNSW one_way = build_hnsw(overlapping.data, {.seed = 2, .bidirectional = false});
    const Quality q = evaluate(one_way, overlapping.queries, overlapping.truths, K, 40);
    print(
        "   negative control, no reverse links: recall {:.3f} ({:.0f} distances): nodes only link to OLDER nodes, so "
        "the search cannot reach newer ones",
        q.recall, q.distances);
}

void show_ivf(const Dataset& d) {
    const int nlist = static_cast<int>(std::sqrt(N));
    print("\n4. IVF: nlist = {} (~sqrt(n)), recall and cost vs nprobe", nlist);
    const IVF index(d.data, nlist, 3);
    const auto [shortest, longest] = std::minmax_element(
        index.lists.begin(), index.lists.end(), [](const auto& a, const auto& b) { return a.size() < b.size(); });
    print("   list sizes {}-{} (mean {:.0f})", shortest->size(), longest->size(), static_cast<double>(N) / nlist);
    for (const int nprobe : {1, 2, 4, 8, 16, nlist}) {
        const Quality q = evaluate(index, d.queries, d.truths, K, nprobe);
        print("   nprobe = {:>2}: recall@10 {:.3f}, {:5.0f} distances", nprobe, q.recall, q.distances);
    }
}

void show_filters(const HNSW& index, const Dataset& d) {
    print("\n5. Filtered search (filter: tag < s), k = 10, ef = 40");
    print("   selectivity | post-filter: hits, recall, cost | in-traversal: recall, cost | pre-filter: cost");
    for (const double s : {0.5, 0.1, 0.02}) {
        const FilterComparison r = filtered_comparison(index, d.data, d.tags, d.queries, K, 40, s);
        print("   {:>10.0%}  | {:5.1f}, {:.3f}, {:5.0f}        | {:.3f}, {:5.0f}          | {:5.0f}", s, r.post_hits,
              r.post_recall, r.post_cost, r.in_recall, r.in_cost, r.pre_cost);
    }
}

int main() {
    const Dataset d = dataset({.n = N, .dim = DIM, .k = K});
    print(
        "{:,} vectors, {} dims, 24 overlapping clusters; {} queries; recall@{} vs brute force ({:,} distance "
        "computations per query)",
        N, DIM, d.queries.size(), K, N);
    const HNSW index = build_hnsw(d.data, {.M = 8, .ef_construction = 64, .seed = 2});
    show_ef(index, d);
    show_degree(d);
    show_neighbour_selection(d);
    show_ivf(d);
    show_filters(index, d);
}
