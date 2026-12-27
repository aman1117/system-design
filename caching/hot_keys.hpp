#pragma once
/// @file
/// Hot keys in a distributed cache: why consistent hashing balances KEYS but not LOAD, and three
/// schemes, measured.
///
/// A distributed cache spreads keys over shards with a hash ring (see ../partitioning/). With Zipf
/// traffic one key can carry several percent of ALL requests, and a single key lives on a single shard:
/// that shard saturates (CPU, NIC, or a single-threaded Redis core) while the rest idle. Adding shards
/// does not help: the hot key still lands on one of them.
///
///   baseline         ring with virtual nodes; every request goes to the key's shard
///   l1_local         each app server keeps a tiny in-process LRU with a short TTL in front of the
///                    distributed cache: a hot key costs each app server ~1 fetch per TTL
///   replicate_hot    the top-k keys are stored as r copies (key#0..key#r-1) on different shards; a read
///                    picks a random copy (writes must update all r: the price)
///
///     ./run caching/hot_keys          shard load imbalance for each scheme

#include <algorithm>
#include <deque>
#include <numeric>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "caching/policies.hpp"
#include "caching/workloads.hpp"
#include "common/hash.hpp"

namespace caching {

/// A 64-bit hash that every client computes the same way: the first 8 bytes of MD5.
inline u64 h64(const std::string& text) { return from_be(md5(text).substr(0, 8)); }

/// Consistent hashing with `vnodes` points per shard (the minimal version; the full treatment, with the
/// maths of how many keys move, is in ../partitioning/).
class Ring {
  public:
    explicit Ring(int shards, int vnodes = 100) {
        for (int s = 0; s < shards; ++s)
            for (int v = 0; v < vnodes; ++v) points_.push_back({h64(f("shard-{}-vn-{}", s, v)), s});
        std::sort(points_.begin(), points_.end());
    }
    /// The owner of the first point clockwise from the key's hash.
    int shard(const std::string& key) const {
        const auto after = [](u64 hash, const std::pair<u64, int>& point) { return hash < point.first; };
        const auto it = std::upper_bound(points_.begin(), points_.end(), h64(key), after);
        return it == points_.end() ? points_.front().second : it->second;  // past the last point: wrap around
    }

  private:
    std::vector<std::pair<u64, int>> points_;  // (position on the circle, shard)
};

/// An in-process L1: an LRU of `capacity` entries that also expire after `ttl` seconds.
class TTLLRU {
  public:
    TTLLRU(std::size_t capacity, double ttl) : lru_(capacity), ttl_(ttl) {}

    /// True if served locally; false if it had to go to the distributed cache.
    bool get_or_fetch(Key key, double now) {
        const auto it = expiry_.find(key);
        const bool fresh = it != expiry_.end() && it->second > now;
        if (lru_.access(key) && fresh) return true;
        expiry_[key] = now + ttl_;
        // Forget the expiry times of evicted keys once in a while, not on every eviction.
        if (expiry_.size() > 4 * lru_.capacity)
            std::erase_if(expiry_, [&](const auto& e) { return !lru_.contains(e.first); });
        return false;
    }

  private:
    LRU lru_;
    double ttl_;
    std::unordered_map<Key, double> expiry_;
};

enum class Scheme { Baseline, L1Local, ReplicateHot };
inline const std::vector<Scheme> SCHEMES = {Scheme::Baseline, Scheme::L1Local, Scheme::ReplicateHot};
inline std::string to_string(Scheme s) {
    static const std::vector<std::string> names = {"baseline", "l1_local", "replicate_hot"};
    return names[static_cast<std::size_t>(s)];
}

struct Fleet {
    i64 n_keys = 100'000;
    double alpha = 1.1;  ///< Zipf skew
    i64 requests = 200'000;
    double qps = 100'000;
    int shards = 16;
    int app_servers = 50;
    std::size_t l1_size = 100;
    double l1_ttl = 1.0;  ///< seconds
    i64 hot_k = 10;       ///< how many of the hottest keys are replicated
    int copies = 8;
    i64 seed = 0;
};

struct ShardLoads {
    std::vector<double> qps;  ///< requests per second that reach each shard
    double max_over_mean;
    double max_qps, mean_qps;
    double absorbed;                    ///< share of the requests that an L1 served
    double top_key_share_of_hot_shard;  ///< of the hottest shard's load, what its most popular key brings
    double p_top_key;                   ///< share of all requests that reach a shard for key 0
};

/// Send Zipf traffic through one scheme and count what every shard has to serve.
inline ShardLoads shard_loads(Scheme scheme, const Fleet& fleet = {}) {
    Random rng(fleet.seed), key_rng(fleet.seed + 1);
    const ZipfSampler sampler(fleet.n_keys, fleet.alpha);
    const Ring ring(fleet.shards);
    std::deque<TTLLRU> l1;  // one per app server
    for (int i = 0; i < fleet.app_servers; ++i) l1.emplace_back(fleet.l1_size, fleet.l1_ttl);

    std::vector<i64> load(static_cast<std::size_t>(fleet.shards), 0);
    std::vector<std::unordered_map<Key, i64>> requests_of(load.size());  // per shard: key -> requests
    i64 absorbed = 0;
    for (i64 i = 0; i < fleet.requests; ++i) {
        const Key key = sampler.draw(key_rng);
        const double now = static_cast<double>(i) / fleet.qps;
        if (scheme == Scheme::L1Local && l1[rng.randrange(fleet.app_servers)].get_or_fetch(key, now)) {
            ++absorbed;
            continue;
        }
        std::string name = std::to_string(key);
        if (scheme == Scheme::ReplicateHot && key < fleet.hot_k) name += f("#{}", rng.randrange(fleet.copies));
        const int shard = ring.shard(name);
        ++load[shard];
        ++requests_of[shard][key];
    }

    ShardLoads out;
    const double seconds = static_cast<double>(fleet.requests) / fleet.qps;
    for (const i64 n : load) out.qps.push_back(static_cast<double>(n) / seconds);
    const auto hottest = std::max_element(load.begin(), load.end()) - load.begin();
    out.max_qps = out.qps[hottest];
    out.mean_qps = average(out.qps);
    out.max_over_mean = out.max_qps / out.mean_qps;
    const auto requests = static_cast<double>(fleet.requests);
    out.absorbed = static_cast<double>(absorbed) / requests;
    i64 top = 0, key0 = 0;
    for (const auto& [key, n] : requests_of[hottest]) top = std::max(top, n);
    for (const auto& per_key : requests_of)
        if (const auto it = per_key.find(0); it != per_key.end()) key0 += it->second;
    out.top_key_share_of_hot_shard = static_cast<double>(top) / static_cast<double>(load[hottest]);
    out.p_top_key = static_cast<double>(key0) / requests;
    return out;
}

/// Max/mean number of KEYS per shard: consistent hashing does balance this well.
inline double key_balance(i64 n_keys = 100'000, int shards = 16) {
    const Ring ring(shards);
    std::vector<i64> count(static_cast<std::size_t>(shards), 0);
    for (i64 key = 0; key < n_keys; ++key) ++count[ring.shard(std::to_string(key))];
    return static_cast<double>(*std::max_element(count.begin(), count.end())) / average(count);
}

}  // namespace caching
