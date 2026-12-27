/// Facets at work: what a doc-values column costs, and how often the distributed terms aggregation
/// returns the true top 10 as every shard sends more of its list.
///
///     ./run search_geo/aggregations
#include "search_geo/aggregations.hpp"

using namespace search_geo;

int main() {
    print("1. Doc values: the column next to the inverted index");
    Values all;
    for (const Values& shard : catalog(200'000, 8, 5000, 1)) all.insert(all.end(), shard.begin(), shard.end());
    const DocValues column(all);
    i64 raw = 0;
    for (const std::string& v : all) raw += std::ssize(v);
    print("   {:,} docs, {:,} distinct brands: {} bits per doc, {:,.0f} KB vs {:,.0f} KB of raw strings", all.size(),
          column.terms.size(), column.bits_per_doc(), column.size_bytes() / 1e3, raw / 1e3);
    std::vector<int> matching;
    for (int doc = 0; doc < std::ssize(all); doc += 3) matching.push_back(doc);
    std::vector<TermCount> top = rank_terms(column.facet_counts(matching));
    top.resize(3);
    print("   facet over {:,} matching docs: {}", matching.size(), top);

    print(
        "\n2. Terms aggregation (size = 10) over 8 topic-routed shards, 30 catalogs of 40,000 products and 500 brands");
    print("   shard_size   top-10 identical to brute force   worst undercount   bound held");
    std::vector<Shards> catalogs;
    for (int seed = 0; seed < 30; ++seed) catalogs.push_back(catalog(40'000, 8, 500, seed));
    for (const int shard_size : {10, 25, 50, 100, 500}) {
        int exact = 0, held = 0;
        i64 worst = 0;
        for (const Shards& c : catalogs) {
            const Accuracy a = accuracy(c, 10, static_cast<std::size_t>(shard_size));
            exact += a.same;
            held += a.bound_held;
            worst = std::max(worst, a.worst_undercount);
        }
        print("   {:>10}   {:>29}/30   {:>16}   {:>7}/30", shard_size, exact, worst, held);
    }

    const Counts truth = full_histogram(catalogs[0]);
    const Aggregation agg = terms_aggregation(catalogs[0], 10, 10);
    print("\n   catalog 0, shard_size = 10: reported count, error bound, true count");
    for (const Bucket& b : agg.buckets)
        print("   {}: reported {:>5}, bound +{:<4} true {:>5}", b.term, b.count, b.error, truth.at(b.term));
    Values best;
    for (const TermCount& t : exact_terms(catalogs[0], 10)) best.push_back(t.first);
    print("   sum_other_doc_count {:,}; brute-force top 10: {}", agg.other, best);
}
