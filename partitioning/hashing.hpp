#pragma once
/// @file
/// Five ways to map a key to one of N nodes, built from scratch: mod-N, a consistent-hash ring with
/// virtual nodes, rendezvous (highest-random-weight) hashing, jump consistent hash and the Maglev
/// lookup table. They differ in three numbers you should be able to quote in an interview:
///
///   - how many keys move when a node is added or removed (mod-N: N/(N+1); the rest: ~1/(N+1)),
///   - how evenly keys spread (ring: relative std ~ 1/sqrt(vnodes); the rest: ~perfect),
///   - what a lookup costs (ring: O(log(N*v)); rendezvous: O(N); jump: O(ln N); Maglev: O(1)).
///
/// Key idea: a good placement function is a *pure function of (key, membership)* that every client
/// can evaluate locally, so no lookup service is on the hot path, and whose output changes for as
/// few keys as possible when membership changes.
///
/// All hashing uses a stable 64-bit hash (BLAKE2b), never the hash a language builds in: two
/// processes (or two runs) must agree on where a key lives, and std::hash only promises the same
/// answer within one run of one program.
///
///     ./run partitioning/hashing

#include <algorithm>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "common/dict.hpp"
#include "common/hash.hpp"
#include "common/stats.hpp"

namespace partitioning {

using namespace lab;
using Names = std::vector<std::string>;

/// {"node0", "node1", ...}: names for nodes and keys.
inline Names numbered(const std::string& prefix, int n) {
    Names out;
    for (int i = 0; i < n; ++i) out.push_back(prefix + std::to_string(i));
    return out;
}

/// Stable 64-bit hash of a string: the same value on every machine and in every run.
inline u64 h64(std::string_view s) { return from_be(blake2b(s, 8)); }

/// The splitmix64 finalizer: a fast mixer for 64-bit integers that loses nothing (it is invertible).
inline u64 mix64(u64 x) {
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

/// What all five have in common: every key has exactly one owner.
class Placement {
  public:
    virtual ~Placement() = default;
    virtual const std::string& lookup(std::string_view key) const = 0;
};

// ---------------------------------------------------------------- 1. mod-N

/// owner = hash(key) mod N: the obvious scheme. Perfectly even, O(1), and it moves N/(N+1) of the
/// keys when a node is added.
class ModN : public Placement {
  public:
    explicit ModN(Names nodes) : nodes(std::move(nodes)) {}
    const std::string& lookup(std::string_view key) const override { return nodes[h64(key) % nodes.size()]; }

    Names nodes;
};

// ---------------------------------------------------------------- 2. the ring

/// Consistent hashing with virtual nodes (Karger et al. 1997; Dynamo 2007). Each node owns `vnodes`
/// points (tokens) on a circle of 2^64 positions; a key belongs to the first token clockwise from
/// hash(key). Adding a node steals only the arcs just before its tokens.
class HashRing : public Placement {
  public:
    struct Token {
        u64 at;  ///< position on the circle
        std::string owner;
        auto operator<=>(const Token&) const = default;
    };

    explicit HashRing(const Names& nodes = {}, int vnodes = 100) : vnodes(vnodes) {
        for (const std::string& n : nodes) add(n);
    }
    void add(const std::string& node) {
        for (int i = 0; i < vnodes; ++i) tokens.push_back({h64(node + "#vn" + std::to_string(i)), node});
        std::ranges::sort(tokens);  // keep them in clockwise order
    }
    void remove(const std::string& node) {
        std::erase_if(tokens, [&](const Token& t) { return t.owner == node; });
    }

    /// Binary search for the first token after the key. A key exactly on a token belongs to the
    /// next one: any convention works, as long as every client uses the same.
    const std::string& lookup_hash(u64 key_hash) const {
        auto next = std::ranges::upper_bound(tokens, key_hash, {}, &Token::at);
        if (next == tokens.end()) next = tokens.begin();  // past the last token: wrap around
        return next->owner;
    }
    const std::string& lookup(std::string_view key) const override { return lookup_hash(h64(key)); }

    /// Exact fraction of the circle each node owns: the arcs that end at its tokens.
    Dict<std::string, double> ownership() const {
        if (tokens.size() == 1) return {{tokens[0].owner, 1.0}};
        Dict<std::string, double> share;
        u64 previous = tokens.back().at;
        for (const Token& t : tokens) {
            share[t.owner] += static_cast<double>(t.at - previous) / 0x1p64;  // unsigned: wraps around like the circle
            previous = t.at;
        }
        return share;
    }

    int vnodes;
    std::vector<Token> tokens;
};

/// std/mean of a node's share of a ring with N*v uniform tokens. The share is Beta(v, (N-1)v), which
/// gives sqrt((N-1) / (N*v + 1)) ~ 1/sqrt(v): the average of v random arcs is steadier than one.
inline double ring_share_cv_theory(int n_nodes, int vnodes) {
    return std::sqrt((n_nodes - 1.0) / (static_cast<double>(n_nodes) * vnodes + 1.0));
}

// ---------------------------------------------------------------- 3. rendezvous

/// Rendezvous or highest-random-weight hashing (Thaler & Ravishankar 1996). Every node scores the
/// key and the highest score wins. Removing a node only moves the keys it won; adding one only moves
/// the keys it now wins. O(N) per lookup, no state beyond the node list.
class Rendezvous : public Placement {
  public:
    explicit Rendezvous(Names nodes, std::vector<double> weights = {})
        : nodes(std::move(nodes)), weights(std::move(weights)) {
        for (const std::string& n : this->nodes) seeds.push_back(h64("hrw:" + n));
    }

    /// With weights, the score is w / -ln(u) for a u that is uniform in (0, 1). Why the logarithm:
    /// -ln(u)/w is a random waiting time with rate w, and of several such clocks the one of node i
    /// rings first with probability w_i / (sum of all w). First to ring = highest score.
    double score(std::size_t node, u64 key_hash) const {
        const u64 s = mix64(key_hash ^ seeds[node]);
        if (weights.empty()) return static_cast<double>(s);
        const double u = (static_cast<double>(s) + 0.5) / 0x1p64;  // the hash as a number in (0, 1)
        return weights[node] / -std::log(u);
    }
    const std::string& lookup(std::string_view key) const override {
        const u64 key_hash = h64(key);
        std::size_t best = 0;
        double best_score = score(0, key_hash);
        for (std::size_t i = 1; i < nodes.size(); ++i)
            if (const double s = score(i, key_hash); s > best_score) best = i, best_score = s;
        return nodes[best];
    }
    /// The r highest-scoring nodes: a natural replica set (if one fails, the next in line takes over).
    Names top(std::string_view key, std::size_t r) const {
        const u64 key_hash = h64(key);
        std::vector<std::pair<double, std::string>> ranked;
        for (std::size_t i = 0; i < nodes.size(); ++i) ranked.push_back({-score(i, key_hash), nodes[i]});
        std::ranges::sort(ranked);
        Names out;
        for (std::size_t i = 0; i < std::min(r, ranked.size()); ++i) out.push_back(ranked[i].second);
        return out;
    }

    Names nodes;
    std::vector<double> weights;  ///< one per node, or empty: all equal
    std::vector<u64> seeds;
};

// ---------------------------------------------------------------- 4. jump consistent hash

/// Jump consistent hash (Lamping & Veach, Google 2014): the bucket 0..num_buckets-1 of a 64-bit key.
/// When bucket number j is added, a key 'jumps' to it with probability 1/(j+1) and otherwise stays,
/// so exactly the keys the new bucket should own move. The loop skips the steps without a jump: for
/// a key in bucket b, P(its next bucket is j or later) = (b+1)/(b+2) * ... * (j-1)/j = (b+1)/j, so
/// (b+1)/u, rounded down, for a uniform u in (0, 1] draws the next bucket. The key seeds the u's.
/// No memory, about ln(n) iterations. Limitation: only the LAST bucket can be added or removed.
/// README section 5.2; graded by check section 1 (the "jump: jump(k, n+1) in ..." line).
inline int jump_hash(u64 key, int num_buckets) {
    i64 b = -1, j = 0;
    while (j < num_buckets) {
        b = j;
        key = key * 2862933555777941757ULL + 1;
        j = static_cast<i64>(static_cast<double>(b + 1) * (0x1p31 / static_cast<double>((key >> 33) + 1)));
    }
    return static_cast<int>(b);
}

/// Loop iterations jump_hash needs (its lookup cost): about H(n) = 1 + 1/2 + ... + 1/n.
inline int jump_iterations(u64 key, int num_buckets) {
    int iterations = 0;
    for (i64 j = 0; j < num_buckets; ++iterations) {
        key = key * 2862933555777941757ULL + 1;
        j = static_cast<i64>(static_cast<double>(j + 1) * (0x1p31 / static_cast<double>((key >> 33) + 1)));
    }
    return iterations;
}

class Jump : public Placement {
  public:
    explicit Jump(Names nodes) : nodes(std::move(nodes)) {}
    const std::string& lookup(std::string_view key) const override {
        return nodes[jump_hash(h64(key), static_cast<int>(nodes.size()))];
    }

    Names nodes;
};

// ---------------------------------------------------------------- 5. Maglev

/// Maglev hashing (Eisenbud et al., Google, NSDI 2016): lookup = table[hash(key) % M], one array read.
/// Backends take turns claiming slots of the table, so each gets floor(M/N) or ceil(M/N) of them.
/// Disruption on a membership change is small but not minimal.
class Maglev : public Placement {
  public:
    /// Build the M-slot lookup table (the populate pseudocode of the Maglev paper). Backend i prefers
    /// the slots offset + j * skip (mod M) for j = 0, 1, 2, ..., with offset and skip from h64; the
    /// backends take turns claiming their next preferred slot that is still free, until all M are
    /// taken. Returns the backend index of every slot. M is prime, so every skip visits all slots:
    /// with M = 6 and skip 2 a backend would only ever see 0, 2, 4.
    /// Invariants: every slot filled, each backend owns floor(M/N) or ceil(M/N) slots.
    /// README section 5.3; graded by check section 1 (the "Maglev: every backend gets" line).
    std::vector<int> _populate() const {
        const int n = static_cast<int>(nodes.size());
        std::vector<int> slot, skip;  // the next slot each backend wants, and its step
        for (const std::string& name : nodes) {
            slot.push_back(static_cast<int>(h64("off:" + name) % m));
            skip.push_back(static_cast<int>(h64("skip:" + name) % (m - 1) + 1));
        }
        std::vector<int> owner(m, -1);
        for (int claim = 0; claim < m; ++claim) {
            const int i = claim % n;                                        // the backends take turns
            while (owner[slot[i]] >= 0) slot[i] = (slot[i] + skip[i]) % m;  // taken: on to its next preference
            owner[slot[i]] = i;
        }
        return owner;
    }
    /// table_size must be prime (see _populate) and much larger than the number of nodes.
    explicit Maglev(Names nodes, int table_size = 65537) : nodes(std::move(nodes)), m(table_size), table(_populate()) {}
    const std::string& lookup(std::string_view key) const override { return nodes[table[h64(key) % table.size()]]; }

    Names nodes;
    int m;
    std::vector<int> table;
};

// ---------------------------------------------------------------- measurements

inline const Names SCHEMES = {"modn", "ring", "rendezvous", "jump", "maglev"};

/// One of SCHEMES; `vnodes` only matters for the ring.
inline std::unique_ptr<Placement> make_scheme(const std::string& kind, const Names& nodes, int vnodes = 100) {
    if (kind == "modn") return std::make_unique<ModN>(nodes);
    if (kind == "ring") return std::make_unique<HashRing>(nodes, vnodes);
    if (kind == "rendezvous") return std::make_unique<Rendezvous>(nodes);
    if (kind == "jump") return std::make_unique<Jump>(nodes);
    if (kind == "maglev") return std::make_unique<Maglev>(nodes, 5003);
    throw std::invalid_argument("unknown scheme " + kind);
}

/// Fraction of keys whose owner changes when the cluster grows from n to n+1 nodes.
inline double fraction_moved(const std::string& kind, int n, const Names& keys, int vnodes = 100) {
    const auto before = make_scheme(kind, numbered("node", n), vnodes),
               after = make_scheme(kind, numbered("node", n + 1), vnodes);
    const auto moved =
        std::ranges::count_if(keys, [&](const std::string& k) { return before->lookup(k) != after->lookup(k); });
    return static_cast<double>(moved) / static_cast<double>(keys.size());
}

/// Keys per node.
inline Dict<std::string, i64> loads(const Placement& scheme, const Names& keys) {
    Dict<std::string, i64> out;
    for (const std::string& k : keys) ++out[scheme.lookup(k)];
    return out;
}

/// max / mean: the number that sizes your cluster (the hottest node saturates first).
template <class C>
double imbalance(const C& counts) {
    return static_cast<double>(std::ranges::max(counts)) / average(counts);
}

}  // namespace partitioning
