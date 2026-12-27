#pragma once
/// @file
/// Distributed search from scratch: document-partitioned shards, scatter-gather, top-k merge,
/// global vs local IDF, the fan-out tail and hedged requests, and what term partitioning costs.
///
/// Builds:
///   - Cluster: N shards, each a full InvertedIndex over a subset of documents (routing by
///     hash(doc id) or by a custom key such as topic). search() = scatter the query to every shard,
///     each returns its local top k, the coordinator merges them into the global top k.
///   - Two scoring modes: local stats (each shard uses its own N, avgdl, df: Elasticsearch's default
///     "query_then_fetch") and global stats (a first round collects df from every shard:
///     "dfs_query_then_fetch"). Only global stats give exactly the single-index ranking.
///   - simulate_fanout(): a query waits for the slowest of S shards, so a rare per-shard hiccup
///     becomes common per query: P(slow) = 1 - (1 - p)^S. Hedged requests cut that tail.
///   - term_partition_cost(): the alternative (each machine owns some terms) and the posting bytes
///     an AND query must ship between machines.
///
/// Key idea: shard by document so each shard answers independently and only k results per shard
/// cross the network; pay for it with fan-out to every shard on every query.
///
///     ./run search_geo/distributed_search

#include <algorithm>
#include <cmath>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <vector>

#include "common/hash.hpp"
#include "common/random.hpp"
#include "search_geo/inverted_index.hpp"

namespace search_geo {

/// A hash that is the same on every machine and in every run, as routing needs.
inline u32 stable_hash(const std::string& key) { return crc32(key); }

/// Coordinator: k-way merge of sorted shard results. The heap holds the best unread hit of every
/// shard, so its top is the next one overall. Each shard sent only k hits, which is enough: a
/// document in the global top k is necessarily in its own shard's top k.
inline std::vector<Hit> merge_top_k(const std::vector<std::vector<Hit>>& lists, int k) {
    struct Head {
        std::size_t list, at;
    };
    const auto hit = [&](const Head& h) { return lists[h.list][h.at]; };
    const auto worse = [&](const Head& a, const Head& b) { return Better()(hit(b), hit(a)); };
    std::priority_queue<Head, std::vector<Head>, decltype(worse)> heads(worse);
    for (std::size_t i = 0; i < lists.size(); ++i)
        if (!lists[i].empty()) heads.push({i, 0});
    std::vector<Hit> out;
    while (!heads.empty() && std::ssize(out) < k) {
        const Head best = heads.top();
        heads.pop();
        out.push_back(hit(best));
        if (best.at + 1 < lists[best.list].size()) heads.push({best.list, best.at + 1});
    }
    return out;
}

/// Document-partitioned index. Doc ids are global and increasing inside every shard, so ties (equal
/// scores) break by doc id identically on shards and on a single index.
class Cluster {
  public:
    explicit Cluster(int n_shards) : shards(static_cast<std::size_t>(n_shards)) {}

    std::vector<InvertedIndex> shards;

    /// Route by hash of the doc id, or by a key of your own.
    void add(int doc, const Tokens& tokens, std::optional<u32> routing = {}) {
        const u32 key = routing ? *routing : stable_hash(std::to_string(doc));
        shards[key % shards.size()].add_tokens(doc, tokens);
    }

    /// The DFS phase: one extra round trip that sums N, total length and df per term.
    Stats global_stats(const Tokens& terms) const {
        Stats sum;
        for (const std::string& t : terms) sum.df[t] = 0;
        for (const InvertedIndex& s : shards) {
            sum.n_docs += s.n_docs();
            sum.total_len += s.total_len;
            for (auto& [term, df] : sum.df) df += s.df(term);
        }
        return sum;
    }

    std::vector<Hit> search(const Tokens& query, int k, bool global_idf = true) const {
        const Stats global = global_idf ? global_stats(query) : Stats();
        std::vector<std::vector<Hit>> per_shard;
        for (const InvertedIndex& s : shards) per_shard.push_back(s.top_k(query, k, global_idf ? &global : nullptr));
        return merge_top_k(per_shard, k);
    }
};

// ---------------------------------------------------------------- tail latency

/// One shard's response time in ms: log-normal around 10 ms, plus a rare 50-150 ms hiccup (GC pause,
/// compaction, a cold cache) with probability hiccup_p.
inline double shard_latency(Random& rng, double hiccup_p = 0.01) {
    double t = rng.lognormvariate(2.3, 0.25);
    if (rng.random() < hiccup_p) t += rng.uniform(50.0, 150.0);
    return t;
}

/// The value at the nearest rank, without interpolation: always a latency that really occurred.
inline double percentile_at_rank(std::vector<double> values, double q) {
    std::sort(values.begin(), values.end());
    const i64 last = std::ssize(values) - 1;
    return values[std::clamp<i64>(round_even(q / 100.0 * static_cast<double>(last)), 0, last)];
}

struct FanoutOptions {
    int trials = 4000, seed = 0;
    std::optional<double> hedge_after = {};  ///< ms to wait before asking a second replica; empty = never
    double hiccup_p = 0.01;
};
struct Fanout {
    std::vector<double> latencies;  ///< ms, one per query
    i64 extra = 0;                  ///< hedged requests sent
};
/// Latency of a scatter-gather query = the maximum over the shards (+ 1 ms to merge). With hedging,
/// a shard request still pending after hedge_after ms is sent again to a replica, and the shard's
/// answer is whichever returns first.
inline Fanout simulate_fanout(int n_shards, const FanoutOptions& opt = {}) {
    Random rng(opt.seed);
    Fanout r;
    for (int trial = 0; trial < opt.trials; ++trial) {
        double slowest = 0;
        for (int s = 0; s < n_shards; ++s) {
            double t = shard_latency(rng, opt.hiccup_p);
            if (opt.hedge_after && t > *opt.hedge_after) {
                ++r.extra;
                t = std::min(t, *opt.hedge_after + shard_latency(rng, opt.hiccup_p));
            }
            slowest = std::max(slowest, t);
        }
        r.latencies.push_back(slowest + 1.0);
    }
    return r;
}

/// The chance that at least one of n shards is slow, if each is slow with probability p
/// independently of the others: all n are fast with probability (1 - p)^n.
inline double p_any_slow(double p, int n) { return 1.0 - std::pow(1.0 - p, n); }

// ---------------------------------------------------------------- term partitioning

struct TermPartitionCost {
    std::size_t machines = 0;
    i64 bytes_shipped = 0;
};
/// Term-partitioned: machine hash(term) % M owns the whole postings list of the term. An AND query
/// touches one machine per distinct term and must ship all but the longest of the (compressed)
/// posting lists to one place to intersect them.
inline TermPartitionCost term_partition_cost(const InvertedIndex& index, const Tokens& terms, u32 n_machines) {
    std::set<u32> machines;
    i64 total = 0, longest = 0;
    for (const std::string& t : terms) {
        machines.insert(stable_hash(t) % n_machines);
        const i64 size = doc_id_bytes(index.docs(t));
        total += size;
        longest = std::max(longest, size);
    }
    return {machines.size(), total - longest};
}

}  // namespace search_geo
