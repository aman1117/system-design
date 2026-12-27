#pragma once
/// @file
/// A CDN in miniature: edge PoPs (points of presence) with TTL caches in front of an origin,
/// optionally with an origin shield (one mid-tier cache that every PoP fills from). Objects have
/// Zipf popularity, requests are Poisson. It answers the two questions an interviewer asks about a
/// CDN: "what hit ratio will you get?" and "how much traffic still reaches the origin?".
///
/// Key idea: for a TTL cache (every miss fetches the object and keeps it for T seconds) fed by
/// Poisson requests at rate lam, each miss opens a window of length T that serves on average
/// lam * T hits, so
///
///     hit ratio = lam * T / (1 + lam * T),   misses per second = lam / (1 + lam * T)
///
/// Splitting traffic over P PoPs divides each PoP's lam by P and multiplies misses; a shield
/// collapses them back: the origin sees at most one fetch per object per TTL, whatever P is.
/// The same formula is the DNS cache hit ratio (T = the record's TTL) and explains why lowering a
/// DNS TTL before a migration multiplies the load on your authoritative servers.
///
///     ./run networking/cdn

#include <algorithm>
#include <cmath>
#include <numeric>
#include <unordered_map>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace networking {

using namespace lab;

/// Exact for Poisson arrivals and a TTL cache with no capacity limit.
inline double ttl_hit_ratio(double rate, double ttl) { return rate * ttl / (1 + rate * ttl); }
inline double ttl_miss_rate(double rate, double ttl) { return rate / (1 + rate * ttl); }

/// Popularity of n objects: the k-th most popular gets a share proportional to 1 / k^alpha.
inline std::vector<double> zipf_weights(int n, double alpha) {
    std::vector<double> w;
    double total = 0;
    for (int k = 1; k <= n; ++k) {
        w.push_back(1 / std::pow(k, alpha));
        total += w.back();
    }
    for (double& x : w) x /= total;
    return w;
}

struct OriginLoad {
    double no_shield = 0;     ///< origin requests per second when every PoP asks the origin itself
    double shield_bound = 0;  ///< an upper bound on them with a shield
    double edge_hit_ratio = 0;
};
/// Origin requests per second without a shield (exact for Poisson requests), and an upper
/// bound with a shield: per object, never more than the PoPs' misses and never more than one
/// fetch per TTL. (The PoPs' miss streams are not Poisson, a miss is followed by at least T
/// seconds of hits, so the TTL formula does not apply at the shield; simulate_cdn is exact.)
inline OriginLoad origin_rate_analytic(double total_rate, const std::vector<double>& weights, int pops, double ttl) {
    OriginLoad load;
    for (const double w : weights) {
        const double misses = pops * ttl_miss_rate(total_rate * w / pops, ttl);
        load.no_shield += misses;
        load.shield_bound += std::min(misses, 1 / ttl);
    }
    load.edge_hit_ratio = 1 - load.no_shield / total_rate;
    return load;
}

/// Object -> expiry time. A miss (absent or expired) fetches from the next tier.
class TTLCache {
  public:
    explicit TTLCache(double ttl) : ttl_(ttl) {}
    /// Was the object there? Either way it is in the cache afterwards.
    bool get(int object, double now) {
        const auto it = expires_.find(object);
        if (it != expires_.end() && it->second > now) {
            ++hits;
            return true;
        }
        ++misses;
        expires_[object] = now + ttl_;
        return false;
    }
    double hit_ratio() const { return static_cast<double>(hits) / static_cast<double>(hits + misses); }

    i64 hits = 0, misses = 0;

  private:
    double ttl_;
    std::unordered_map<int, double> expires_;
};
/// The hit ratio of one object's cache, measured over `duration` seconds of Poisson requests.
inline double simulated_hit_ratio(double rate, double ttl, double duration, Random& rng) {
    TTLCache cache(ttl);
    for (double t = 0; t < duration;) {
        t += rng.expovariate(rate);
        cache.get(0, t);
    }
    return cache.hit_ratio();
}

struct Cdn {
    int pops = 1;
    double ttl = 60;  ///< seconds
    bool shield = false;
};
struct CdnRun {
    double duration = 360, warmup = 0;  ///< seconds
    int seed = 0;
};
struct CdnResult {
    i64 requests = 0;
    double origin_rate = 0;  ///< requests per second that reach the origin
    double edge_hit_ratio = 0;
    std::vector<int> origin_per_object;  ///< fetches of each object, over the whole run
};
/// Poisson requests for Zipf objects, spread uniformly over PoPs. Rates and hit ratios are
/// measured after `warmup` seconds (a cold cache misses everything at first); the per-object
/// origin fetch counts cover the whole run.
inline CdnResult simulate_cdn(double total_rate, const std::vector<double>& weights, const Cdn& cdn,
                              const CdnRun& run) {
    Random rng(run.seed);
    std::vector<double> cumulative(weights.size());
    std::partial_sum(weights.begin(), weights.end(), cumulative.begin());
    std::vector<TTLCache> edges(cdn.pops, TTLCache(cdn.ttl));
    TTLCache mid_tier(cdn.ttl);
    CdnResult out;
    out.origin_per_object.assign(weights.size(), 0);
    i64 edge_hits = 0, origin = 0;
    for (double t = rng.expovariate(total_rate); t < run.duration; t += rng.expovariate(total_rate)) {
        const bool counted = t >= run.warmup;
        out.requests += counted;
        const auto drawn = std::lower_bound(cumulative.begin(), cumulative.end() - 1, rng.random());
        const int object = static_cast<int>(drawn - cumulative.begin());
        if (edges[rng.below(cdn.pops)].get(object, t)) {
            edge_hits += counted;
            continue;
        }
        if (cdn.shield && mid_tier.get(object, t)) continue;
        ++out.origin_per_object[object];
        origin += counted;
    }
    out.origin_rate = static_cast<double>(origin) / (run.duration - run.warmup);
    out.edge_hit_ratio = static_cast<double>(edge_hits) / static_cast<double>(std::max<i64>(out.requests, 1));
    return out;
}

}  // namespace networking
