#pragma once
/// @file
/// Rebalancing: how data moves when the cluster changes, and how clients keep finding it.
///
/// Three mechanisms, each the toy version of a real system:
///
///   1. FIXED PARTITIONS (Riak, Elasticsearch, Couchbase vBuckets, Redis Cluster's 16,384 slots):
///      create many more partitions than nodes up front (P >> N); a key's partition never changes
///      (hash(key) mod P); only whole partitions move between nodes. `rebalance()` computes the
///      assignment that is balanced (every node holds floor(P/N) or ceil(P/N)) with the MINIMUM
///      number of partition moves.
///   2. DYNAMIC RANGE SPLITTING (Bigtable tablets, HBase regions, Spanner splits, CockroachDB
///      ranges): keys are kept sorted; a range that grows past a size threshold splits at its median.
///      Range scans stay cheap, but monotonically increasing keys (timestamps, auto-increment IDs)
///      send every write to the last range: a hot spot no split can fix.
///   3. REQUEST ROUTING with a versioned map: a client caches the partition -> node map; a node that
///      no longer owns a partition answers MOVED(new owner) (Redis Cluster style) and the client
///      fixes its cache and retries. Stale maps cost one extra hop, never a wrong answer.
///
///     ./run partitioning/rebalance

#include <map>
#include <optional>
#include <span>

#include "partitioning/hashing.hpp"

namespace partitioning {

// ---------------------------------------------------------------- 1. a fixed number of partitions

/// The key -> partition step never changes, so resizing the cluster never rehashes a key.
inline int partition_of(std::string_view key, int num_partitions) {
    return static_cast<int>(h64(key) % num_partitions);
}

/// assignment[p] = the node that holds partition p.
using Assignment = Names;

inline Assignment initial_assignment(int p, const Names& nodes) {
    Assignment a;
    for (int part = 0; part < p; ++part) a.push_back(nodes[part % nodes.size()]);
    return a;
}

/// Balanced target counts: floor(P/N) each, and the P mod N extra partitions go to the nodes that
/// already hold the most (so they have to give away the least).
inline Dict<std::string, int> targets(const Dict<std::string, int>& held, const Names& nodes, int p) {
    const int n = static_cast<int>(nodes.size()), base = p / n, extra = p % n;
    Names ranked = nodes;  // fullest first, then by name
    std::ranges::sort(ranked, {}, [&](const std::string& node) { return std::pair(-held.get(node), node); });
    Dict<std::string, int> out;
    for (int i = 0; i < n; ++i) out[ranked[i]] = base + (i < extra ? 1 : 0);
    return out;
}

struct Rebalanced {
    Assignment assignment;
    int moves = 0;
};

/// The new assignment for a new node list, and how many partitions change node. Orphans (partitions
/// of removed nodes) and the excess of over-full nodes go into a pool; under-full nodes take from the
/// pool; nothing else moves. Result: every node holds floor(P/N) or ceil(P/N) partitions, with the
/// fewest possible moves.
/// README section 6; graded by check section 2 ("fixed partitions: balanced and moves == brute-force
/// minimum").
inline Rebalanced rebalance(const Assignment& assignment, const Names& nodes) {
    const int p = static_cast<int>(assignment.size());
    Dict<std::string, std::vector<int>> owned;
    for (const std::string& node : nodes) owned[node] = {};
    std::vector<int> pool;  // partitions that need a new home
    for (int part = 0; part < p; ++part) {
        const auto owner = owned.find(assignment[part]);
        (owner != owned.end() ? owner->second : pool).push_back(part);  // its node is gone: an orphan
    }
    Dict<std::string, int> held;
    for (const auto& [node, parts] : owned) held[node] = static_cast<int>(parts.size());
    const Dict<std::string, int> target = targets(held, nodes, p);

    for (auto& [node, parts] : owned)
        for (; held[node] > target.at(node); --held[node]) pool.push_back(parts.back()), parts.pop_back();
    Rebalanced out{assignment, 0};
    for (const std::string& node : nodes)
        for (; held[node] < target.at(node); ++held[node], ++out.moves)
            out.assignment[pool.back()] = node, pool.pop_back();
    return out;
}

/// Partitions held by each of `nodes`, in that order.
inline std::vector<i64> partition_counts(const Assignment& a, const Names& nodes) {
    std::vector<i64> out;
    for (const std::string& node : nodes) out.push_back(std::ranges::count(a, node));
    return out;
}

// ---------------------------------------------------------------- 2. range partitioning, split on size

/// Sorted key ranges [lows[i], lows[i+1]). lows[0] is "" (the smallest string), so every key has
/// exactly one range. A range with more than `max_keys` keys splits at its median key.
class RangePartitioner {
  public:
    explicit RangePartitioner(std::size_t max_keys = 1000) : max_keys(max_keys) {}

    /// Binary search: the last range whose low bound is not above the key.
    int range_index(std::string_view key) const {
        return static_cast<int>(std::ranges::upper_bound(lows, key) - lows.begin()) - 1;
    }

    /// Returns the range the key went to (before any split).
    int insert(const std::string& key) {
        const int i = range_index(key);  // binary search over the low bounds of the ranges
        Names& rows = data[i];
        const auto at = std::ranges::lower_bound(rows, key);
        if (at != rows.end() && *at == key) return i;  // already stored
        rows.insert(at, key);
        if (rows.size() > max_keys) {
            const auto middle = rows.begin() + std::ssize(rows) / 2;
            Names upper(middle, rows.end());
            rows.erase(middle, rows.end());
            lows.insert(lows.begin() + i + 1, upper.front());  // the new boundary is the median key
            data.insert(data.begin() + i + 1, std::move(upper));
            ++splits;
        }
        return i;
    }

    struct Scan {
        Names keys;
        int partitions = 0;  ///< how many ranges it had to touch
    };
    /// All keys in [lo, hi), in order.
    Scan scan(std::string_view lo, std::string_view hi) const {
        const int first = range_index(lo), last = range_index(hi);
        Scan out{{}, last - first + 1};
        for (int i = first; i <= last; ++i) {
            const Names& rows = data[i];
            out.keys.insert(out.keys.end(), std::ranges::lower_bound(rows, lo), std::ranges::lower_bound(rows, hi));
        }
        return out;
    }

    std::size_t max_keys;
    Names lows = {""};
    std::vector<Names> data = {{}};  ///< the sorted keys of each range
    int splits = 0;
};

enum class By { range, hash };

/// Share of the LAST `window` writes that land on the busiest partition, for keys written in order.
/// By::range: the ranges were split on the history (~num_partitions of them) and every new key is
/// larger than all of them, so it lands in the last range (if that range splits, the writes simply
/// follow the new last range: the hot spot moves, it never spreads). By::hash: hash(key) mod P.
inline double hot_spot_share(const Names& keys, int num_partitions, By by, int window) {
    const std::span history = std::span(keys).first(keys.size() - window), recent = std::span(keys).last(window);
    RangePartitioner ranges(std::max<std::size_t>(2, 2 * history.size() / num_partitions));
    if (by == By::range)
        for (const std::string& k : history) ranges.insert(k);
    std::map<int, int> writes;  // per partition
    int busiest = 0;
    for (const std::string& k : recent) {
        const int part = by == By::range ? ranges.range_index(k) : partition_of(k, num_partitions);
        busiest = std::max(busiest, ++writes[part]);
    }
    return static_cast<double>(busiest) / window;
}

// ---------------------------------------------------------------- 3. routing: stale maps + MOVED redirects

enum class Op { get, put };

struct Reply {
    enum Status { OK, MOVED } status;
    std::optional<std::string> payload;  ///< MOVED: the new owner. OK: the value read, if there is one.
};

/// Nodes that own partitions. A node that does not own the partition of a request answers MOVED with
/// the owner, never with data.
class Cluster {
  public:
    explicit Cluster(Assignment a) : assignment(std::move(a)), store(assignment.size()) {}

    /// A rebalance finished. `store` is kept per partition, so a partition's data moves with it.
    void apply(Assignment a) {
        assignment = std::move(a);
        ++epoch;
    }
    Reply request(const std::string& node, int part, Op op, const std::string& key, const std::string& value = "") {
        const std::string& owner = assignment[part];
        if (owner != node) return {Reply::MOVED, owner};
        if (op == Op::put) {
            store[part][key] = value;
            return {Reply::OK, {}};
        }
        const auto it = store[part].find(key);
        return {Reply::OK, it == store[part].end() ? std::nullopt : std::optional(it->second)};
    }

    Assignment assignment;
    std::vector<std::map<std::string, std::string>> store;  ///< the rows of each partition
    int epoch = 1;                                          ///< version of the map
};

/// Caches the partition map and learns about moves lazily, from MOVED replies.
class Client {
  public:
    Client(Cluster& cluster, int num_partitions) : map(cluster.assignment), cluster_(cluster), p_(num_partitions) {}

    std::optional<std::string> call(Op op, const std::string& key, const std::string& value = "") {
        const int part = partition_of(key, p_);
        std::string& node = map[part];
        for (int tries = 0; tries < 3; ++tries) {
            const Reply reply = cluster_.request(node, part, op, key, value);
            if (reply.status == Reply::OK) return reply.payload;
            ++redirects;
            node = *reply.payload;  // fix this one entry of the cached map, and retry there
        }
        throw std::runtime_error("too many redirects");
    }

    Assignment map;
    int redirects = 0;

  private:
    Cluster& cluster_;
    int p_;
};

}  // namespace partitioning
