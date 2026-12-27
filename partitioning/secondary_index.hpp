#pragma once
/// @file
/// Secondary indexes on a partitioned table: local (document-partitioned) vs global (term-
/// partitioned), and why scatter-gather queries get slower as you add shards.
///
///   LOCAL index: every shard indexes only its own rows. A write touches ONE shard (row + index in
///   one local transaction). A query by the secondary attribute must ask EVERY shard and merge
///   ("scatter-gather"), so its latency is the MAX of P shard latencies. (MongoDB, Elasticsearch,
///   Cassandra local secondary indexes, DynamoDB LSIs.)
///
///   GLOBAL index: the index itself is partitioned by the indexed TERM. A query reads ONE index
///   partition. A write must update the row's shard AND the index partition of every term it adds or
///   removes, usually asynchronously, so a read right after a write can miss the new row. (DynamoDB
///   GSIs; Spanner/CockroachDB global indexes are synchronous but cost a distributed transaction.)
///
/// The tail-latency arithmetic (Dean & Barroso, "The Tail at Scale", 2013): if each shard is slow
/// with probability q, all n shards are fast with probability (1 - q)^n, so a fan-out to n shards is
/// slow with probability 1 - (1 - q)^n. With q = 1% and n = 100 that is 63%: the rare slow shard
/// becomes the common case.
///
///     ./run partitioning/secondary_index

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "common/random.hpp"
#include "partitioning/hashing.hpp"

namespace partitioning {

/// The indexed fields of a car listing and their possible values.
inline const std::vector<std::pair<std::string, Names>> FIELDS = {
    {"color", {"red", "blue", "green", "black", "white", "silver"}},
    {"make", {"audi", "bmw", "ford", "honda", "kia", "tesla", "toyota", "vw"}},
    {"city", numbered("city", 40)}};

using Record = std::map<std::string, std::string>;  ///< field -> value

/// The row with id i is rows[i].
inline std::vector<Record> make_rows(int n, u64 seed) {
    Random rng(seed);
    std::vector<Record> rows(n);
    for (Record& row : rows)
        for (const auto& [field, values] : FIELDS) row[field] = rng.choice(values);
    return rows;
}

/// What the index is keyed by: {"city=city7", "color=red", "make=kia"}.
inline std::set<std::string> terms(const Record& row) {
    std::set<std::string> out;
    for (const auto& [field, value] : row) out.insert(field + "=" + value);
    return out;
}

using Index = std::map<std::string, std::set<int>>;  ///< term -> ids of the rows that contain it

struct QueryResult {
    std::set<int> ids;
    int partitions = 0;  ///< how many had to be asked
};

/// Rows sharded by id; each shard keeps an index of its own rows only.
class LocalIndexTable {
  public:
    explicit LocalIndexTable(int shards) : p(shards), rows_(shards), index_(shards) {}

    /// Returns the number of partitions this write touched (always 1).
    int put(int id, const Record& row) {
        const int s = static_cast<int>(h64(f("row:{}", id)) % p);
        if (const auto old = rows_[s].find(id); old != rows_[s].end())
            for (const std::string& t : terms(old->second)) index_[s][t].erase(id);
        rows_[s][id] = row;
        for (const std::string& t : terms(row)) index_[s][t].insert(id);
        return 1;
    }
    /// Scatter to every shard, gather the union.
    QueryResult query(const std::string& term) const {
        QueryResult out{{}, p};
        for (const Index& index : index_)
            if (const auto it = index.find(term); it != index.end())
                out.ids.insert(it->second.begin(), it->second.end());
        return out;
    }

    int p;

  private:
    std::vector<std::map<int, Record>> rows_;  // per shard
    std::vector<Index> index_;                 // per shard, of the shard's own rows
};

/// Rows sharded by id; the index is sharded by term. Index updates go through a queue that is
/// applied `lag` updates later (lag = 0: synchronous, like a distributed transaction).
class GlobalIndexTable {
  public:
    explicit GlobalIndexTable(int shards, std::size_t lag = 0) : p(shards), lag(lag), rows_(shards), index_(shards) {}

    /// Returns the number of partitions this write touched: the row's shard + index partitions. (Row
    /// shard 3 and index partition 3 count as two: they are different tables.)
    int put(int id, const Record& row) {
        Record& stored = rows_[h64(f("row:{}", id)) % p][id];  // empty if the row is new
        const std::set<std::string> before = terms(stored), after = terms(row);
        stored = row;
        std::set<int> touched;
        for (const std::string& t : before)
            if (!after.count(t)) pending_.push_back({false, t, id}), touched.insert(partition(t));
        for (const std::string& t : after)
            if (!before.count(t)) pending_.push_back({true, t, id}), touched.insert(partition(t));
        drain(lag);
        return 1 + static_cast<int>(touched.size());
    }
    /// Apply every queued index update.
    void flush() { drain(0); }

    /// One index partition holds all ids of a term.
    QueryResult query(const std::string& term) const {
        const Index& index = index_[partition(term)];
        const auto it = index.find(term);
        return {it == index.end() ? std::set<int>{} : it->second, 1};
    }

    int p;
    std::size_t lag;

  private:
    struct Update {
        bool add;  // or remove
        std::string term;
        int id;
    };
    int partition(const std::string& term) const { return static_cast<int>(h64("term:" + term) % p); }
    void drain(std::size_t keep) {
        while (pending_.size() > keep) {
            const Update u = pending_.front();
            pending_.pop_front();
            std::set<int>& ids = index_[partition(u.term)][u.term];
            if (u.add) ids.insert(u.id);
            else ids.erase(u.id);
        }
    }
    std::vector<std::map<int, Record>> rows_;  // per shard
    std::vector<Index> index_;                 // per index partition, of the terms it owns
    std::deque<Update> pending_;
};

/// The reference answer: look at every row.
inline std::set<int> brute_force(const std::vector<Record>& rows, const std::string& term) {
    const std::string field = term.substr(0, term.find('=')), value = term.substr(term.find('=') + 1);
    std::set<int> out;
    for (std::size_t i = 0; i < rows.size(); ++i)
        if (rows[i].at(field) == value) out.insert(static_cast<int>(i));
    return out;
}

// ---------------------------------------------------------------- scatter-gather tail latency

/// One shard's response time in ms: lognormal around 2 ms, and with probability slow_p a 'hiccup'
/// (GC pause, compaction, noisy neighbour) of 50-150 ms.
inline double shard_latency(Random& rng, double slow_p = 0.01) {
    if (rng.random() < slow_p) return rng.uniform(50.0, 150.0);
    return 2.0 * std::exp(rng.gauss(0.0, 0.35));
}

/// Latencies of `trials` queries that must each wait for ALL `fanout` shards (the max).
inline std::vector<double> scatter_gather(int fanout, int trials, u64 seed, double slow_p = 0.01) {
    Random rng(seed);
    std::vector<double> out(trials);
    for (double& slowest : out)
        for (int shard = 0; shard < fanout; ++shard) slowest = std::max(slowest, shard_latency(rng, slow_p));
    return out;
}

/// Share of queries that met a hiccup.
inline double slow_share(const std::vector<double>& latencies) {
    const auto slow = std::ranges::count_if(latencies, [](double ms) { return ms >= 50.0; });
    return static_cast<double>(slow) / static_cast<double>(latencies.size());
}

/// The q-th percentile by nearest rank: the smallest latency that at least q% of the queries do not
/// exceed. p99 is the time that 99 of 100 queries beat or match.
inline double nearest_rank(std::vector<double> ms, double q) {
    std::ranges::sort(ms);
    const auto rank = static_cast<std::size_t>(std::ceil(q / 100.0 * static_cast<double>(ms.size())));
    return ms[std::min(ms.size(), rank) - 1];
}

}  // namespace partitioning
