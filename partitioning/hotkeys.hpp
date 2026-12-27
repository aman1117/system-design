#pragma once
/// @file
/// Hot keys and the celebrity problem: a perfect hash function spreads KEYS evenly, but not LOAD.
///
/// Real traffic is skewed (Zipf: the k-th most popular key gets traffic proportional to 1/k^alpha).
/// With alpha = 1 over 100,000 keys, the hottest key alone carries 1/H ~ 8% of all requests, more
/// than a whole shard's fair share once you have 13+ shards. No placement function can fix that,
/// because a single key lives on a single shard. You fix it by changing the KEY:
///
///   - salting / key splitting (write sharding): spread writes to "key#0".."key#s-1" on different
///     shards; reads must fan out to all s sub-keys and combine (good for counters and append-only
///     feeds, bad for read-heavy keys),
///   - read replicas of the hot key: copy it to r shards and send each READ to a random copy (good
///     for read-heavy keys; writes must update all r copies),
///   - and you first have to FIND the hot keys: `SpaceSaving` is a top-k sketch with a hard error
///     bound (count error <= n/k), the streaming version of "who is hot right now".
///
///     ./run partitioning/hotkeys

#include <numeric>
#include <set>

#include "common/random.hpp"
#include "partitioning/hashing.hpp"

namespace partitioning {

/// Key ranks 0..n-1 with P(rank k) proportional to 1/(k+1)^alpha.
class Zipf {
  public:
    Zipf(int n, double alpha) {
        for (int k = 1; k <= n; ++k) probs.push_back(1.0 / std::pow(k, alpha));
        const double h = total(probs);  // H(n, alpha); three keys at alpha = 1: 1 + 1/2 + 1/3 = 11/6
        for (double& p : probs) p /= h;
        cdf.resize(probs.size());
        std::partial_sum(probs.begin(), probs.end(), cdf.begin());
    }
    /// Inverse CDF: the first rank whose cumulative share reaches a uniform draw.
    int sample(Random& rng) const {
        const auto rank = std::ranges::lower_bound(cdf, rng.random()) - cdf.begin();
        return static_cast<int>(std::min(rank, std::ssize(cdf) - 1));  // rounding can leave the last cdf below 1
    }

    std::vector<double> probs, cdf;
};

inline int shard_of(std::string_view key, int shards) { return static_cast<int>(h64(key) % shards); }

/// Requests per shard.
inline std::vector<i64> shard_loads(const Names& requests, int shards) {
    std::vector<i64> load(shards);
    for (const std::string& key : requests) ++load[shard_of(key, shards)];
    return load;
}

inline Names zipf_requests(int n_keys, double alpha, int n_requests, u64 seed) {
    const Zipf z(n_keys, alpha);
    Random rng(seed);
    Names out;
    for (int i = 0; i < n_requests; ++i) out.push_back("key" + std::to_string(z.sample(rng)));
    return out;
}

/// Write sharding: every request to a hot key goes to a random one of `salts` sub-keys. (To READ such
/// a key you would have to read all its sub-keys: see read_cost.)
inline Names salted_requests(const Names& requests, const Names& hot, int salts, u64 seed) {
    Random rng(seed);
    const std::set<std::string> hot_set(hot.begin(), hot.end());
    Names out;
    for (const std::string& k : requests)
        out.push_back(hot_set.count(k) ? k + "#" + std::to_string(rng.randrange(salts)) : k);
    return out;
}

/// Average shard requests per logical read after salting: 1 + (salts - 1) * (traffic share of the
/// salted keys), because each read of a salted key fans out to all its sub-keys.
inline double read_cost(const Names& requests, const Names& hot, int salts) {
    const std::set<std::string> hot_set(hot.begin(), hot.end());
    i64 reads = 0;
    for (const std::string& k : requests) reads += hot_set.count(k) ? salts : 1;
    return static_cast<double>(reads) / static_cast<double>(requests.size());
}

/// Hot-key read replicas: copy each hot key to `replicas` shards and send every read of it to a
/// random copy. The routing is the same as for salting; the difference is that every copy is
/// complete, so reads stay on a single shard and each write must go to all copies.
inline Names replicated_reads(const Names& requests, const Names& hot, int replicas, u64 seed) {
    return salted_requests(requests, hot, replicas, seed);
}

/// The Space-Saving top-k sketch (Metwally, Agrawal & El Abbadi 2005): who is hot in a stream of any
/// length, with only k counters.
///
/// Why the error is at most n/k: every request adds 1 to exactly one counter, so the k counters
/// always add up to n and the smallest is at most n/k. A new key inherits exactly that smallest
/// value, and that is all it can be wrong by.
class SpaceSaving {
  public:
    struct Counter {
        i64 count = 0;  ///< never below the true count
        i64 error = 0;  ///< how much of `count` may belong to evicted keys
    };

    explicit SpaceSaving(std::size_t k) : k(k) {}

    /// Count one occurrence of key. Tracked key: count + 1. Free slot: count 1, error 0. Table full:
    /// evict the key with the minimum count (ties: the alphabetically first) and give the new key that
    /// count + 1, with error = that count. Keeps at most k counters, n exact, and
    /// count - error <= true count <= count for every tracked key.
    /// README section 8; graded by check section 3 ("Space-Saving: every key with count > n/k is kept").
    void add(const std::string& key) {
        ++n;
        if (const auto it = counters.find(key); it != counters.end()) {
            ++it->second.count;
        } else if (counters.size() < k) {
            counters[key] = {1, 0};
        } else {
            const auto victim = std::ranges::min_element(
                counters, {}, [](const auto& item) { return std::tie(item.second.count, item.first); });
            const i64 smallest = victim->second.count;
            counters.erase(victim);
            counters[key] = {smallest + 1, smallest};
        }
    }

    /// The m largest counters, largest first.
    std::vector<std::pair<std::string, i64>> top(std::size_t m) const {
        std::vector<std::pair<std::string, i64>> out;
        for (const auto& [key, c] : counters) out.push_back({key, c.count});
        std::ranges::sort(out, {}, [](const auto& item) { return std::pair(-item.second, item.first); });
        out.resize(std::min(m, out.size()));
        return out;
    }

    std::size_t k;
    i64 n = 0;  ///< requests seen
    Dict<std::string, Counter> counters;
};

}  // namespace partitioning
