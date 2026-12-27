/// Distributed search at work: does a sharded cluster rank like one big index (with global and with
/// local statistics), how fan-out turns a rare hiccup into a slow query, what hedging buys, and how
/// many bytes a term-partitioned AND query ships.
///
///     ./run search_geo/distributed_search
#include "search_geo/distributed_search.hpp"

using namespace search_geo;

DocIds ids_of(const std::vector<Hit>& hits) {
    DocIds out;
    for (const Hit& h : hits) out.push_back(h.doc);
    return out;
}
int in_common(DocIds a, DocIds b) {
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    return static_cast<int>(intersect_linear(a, b).docs.size());
}

/// Compare the cluster's top 10 with that of one index over all documents.
void compare(const std::string& name, const Cluster& cluster, const InvertedIndex& single,
             const std::vector<Tokens>& queries) {
    int same_global = 0, same_local = 0;
    double overlap = 0;
    for (const Tokens& q : queries) {
        const std::vector<Hit> truth = single.top_k(q, 10);
        same_global += cluster.search(q, 10, true) == truth;
        const DocIds local = ids_of(cluster.search(q, 10, false)), want = ids_of(truth);
        same_local += local == want;
        overlap += static_cast<double>(in_common(local, want)) / std::max(1, static_cast<int>(want.size()));
    }
    int smallest = INT_MAX, largest = 0;
    for (const InvertedIndex& s : cluster.shards)
        smallest = std::min(smallest, s.n_docs()), largest = std::max(largest, s.n_docs());
    print(
        "   {}: shard sizes {}-{} docs | global IDF: {}/200 identical | local IDF: {}/200 identical, mean overlap@10 "
        "{:.2f}",
        name, smallest, largest, same_global, same_local, overlap / static_cast<double>(queries.size()));
}

int main() {
    print("1. Scatter-gather top-10 on 8 shards: global vs local IDF");
    const std::vector<SyntheticDoc> docs =
        synthetic_corpus(8000, {.vocab_size = 3000, .seed = 3, .topics = 8, .topic_share = 0.3});
    const InvertedIndex single = build_index(docs);
    Cluster by_hash(8), by_topic(8);
    for (int i = 0; i < std::ssize(docs); ++i) {
        by_hash.add(i, docs[i].tokens);
        by_topic.add(i, docs[i].tokens, docs[i].topic);
    }
    const Tokens vocab = single.terms_by_df();
    Random rng(1);
    std::vector<Tokens> queries(200);
    for (Tokens& q : queries)
        for (i64 n = rng.randint(1, 3); n > 0; --n) q.push_back(vocab[rng.randrange(0, 2000)]);
    compare("hash routing ", by_hash, single, queries);
    compare("topic routing", by_topic, single, queries);

    print("\n2. Fan-out tail: p50 / p99 query latency vs shards (1% of shard calls hiccup)");
    print("   shards   p50 ms   p99 ms   P(>=1 slow) sim / formula   hedged p99   extra reqs");
    for (const int s : {1, 4, 16, 64, 256}) {
        const std::vector<double> plain = simulate_fanout(s, {.trials = 3000, .seed = s}).latencies;
        const Fanout hedged = simulate_fanout(s, {.trials = 3000, .seed = s, .hedge_after = 20.0});
        const auto slow = std::count_if(plain.begin(), plain.end(), [](double ms) { return ms > 40.0; });
        print("   {:>5} {:>8.1f} {:>8.1f} {:>12.3f} / {:.3f} {:>14.1f} {:>10.1f}%", s, percentile_at_rank(plain, 50),
              percentile_at_rank(plain, 99), slow / 3000.0, p_any_slow(0.01, s),
              percentile_at_rank(hedged.latencies, 99), 100.0 * hedged.extra / (3000 * s));
    }

    print("\n3. Term partitioning: what a 3-term AND query costs on 16 machines");
    for (int i = 0; i < 3; ++i) {
        Tokens terms = queries[i];
        terms.insert(terms.end(), {vocab[5], vocab[50]});
        terms.resize(3);
        std::vector<int> dfs;
        for (const std::string& t : terms) dfs.push_back(single.df(t));
        const TermPartitionCost cost = term_partition_cost(single, terms, 16);
        print("   {}: dfs {}, touches {} machines, ships {:,} bytes of postings (doc-partitioned ships ~10 hits/shard)",
              terms, dfs, cost.machines, cost.bytes_shipped);
    }
}
