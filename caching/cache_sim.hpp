#pragma once
/// @file
/// Hit-ratio curves and the maths around them: what a cache of size C buys you, in hits, latency and
/// dollars.
///
///   hit_ratio()            replay a trace through a policy, count hits (after a warm-up)
///   lru_curve()            Mattson's stack algorithm: the LRU hit ratio for EVERY size in one pass
///                          (LRU is a "stack algorithm": a bigger LRU always holds a superset)
///   che_lru_hit_ratio()    Che's approximation: the LRU hit ratio under Zipf from a formula, no trace
///   mean_latency()         h * t_hit + (1 - h) * t_miss, and a sampled latency distribution
///   cost_per_month()       RAM dollars vs database dollars: the cache size that minimizes the bill
///
/// The one number to remember: backend load is proportional to the MISS ratio. Going from 90% to 95%
/// hits halves the database load; going from 99% to 99.5% halves it again.
///
///     ./run caching/cache_sim         hit-ratio tables, Che vs simulation, latency, cost

#include <cmath>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "caching/policies.hpp"
#include "caching/workloads.hpp"

namespace caching {

// ---------------------------------------------------------------- replaying a trace

/// Hits / requests over the part of the trace after the first `warmup` fraction.
inline double hit_ratio(const std::string& policy, std::size_t capacity, const Trace& trace, double warmup = 0.5) {
    const auto cache = make(policy, capacity, trace);
    const auto start = static_cast<std::size_t>(static_cast<double>(trace.size()) * warmup);
    double hits = 0;
    for (std::size_t i = 0; i < trace.size(); ++i)
        if (cache->access(trace[i]) && i >= start) ++hits;
    return hits / static_cast<double>(std::max<std::size_t>(1, trace.size() - start));
}

/// Hit ratio in consecutive windows of `window` requests, to watch a policy adapt over time.
inline std::vector<double> windowed_hit_ratio(const std::string& policy, std::size_t capacity, const Trace& trace,
                                              int window) {
    const auto cache = make(policy, capacity, trace);
    std::vector<double> out;
    int seen = 0, hits = 0;
    for (const i64 key : trace) {
        hits += cache->access(key);
        if (++seen == window) {
            out.push_back(static_cast<double>(hits) / window);
            seen = hits = 0;
        }
    }
    return out;
}

// ---------------------------------------------------------------- Mattson's stack algorithm (1970)

/// An array of numbers with fast prefix sums: add() and prefix() both take O(log n).
/// tree_[i] holds the sum of the (i & -i) positions that end at i; i & -i is the lowest 1-bit of i.
class Fenwick {
  public:
    explicit Fenwick(i64 n) : size_(n), tree_(static_cast<std::size_t>(n) + 1, 0) {}
    void add(i64 position, i64 delta) {
        for (i64 i = position + 1; i <= size_; i += i & -i) tree_[i] += delta;
    }
    /// Sum of positions 0..n-1.
    i64 prefix(i64 n) const {
        i64 sum = 0;
        for (i64 i = n; i > 0; i -= i & -i) sum += tree_[i];
        return sum;
    }

  private:
    i64 size_;
    std::vector<i64> tree_;
};

/// For each access: the number of DISTINCT keys touched since the previous access to the same key,
/// plus one; nothing for the first access to a key. An LRU of size C hits exactly when this distance
/// is <= C. A Fenwick tree over "is this position the latest access of its key?" counts the distinct
/// keys in between in O(log n), so the total is O(n log n), not O(n * C).
inline std::vector<std::optional<i64>> stack_distances(const Trace& trace) {
    const auto n = static_cast<i64>(trace.size());
    Fenwick latest(n);
    std::unordered_map<i64, i64> last;  // key -> position of its latest access
    std::vector<std::optional<i64>> out;
    for (i64 i = 0; i < n; ++i) {
        const auto [it, first_time] = last.try_emplace(trace[i], i);
        if (first_time) {
            out.push_back(std::nullopt);  // cold miss
        } else {
            const i64 prev = it->second;
            out.push_back(latest.prefix(i) - latest.prefix(prev + 1) + 1);  // distinct keys since prev
            latest.add(prev, -1);
            it->second = i;
        }
        latest.add(i, 1);
    }
    return out;
}

/// LRU hit ratio at every size in `sizes`, from a single pass over the trace.
inline std::vector<double> lru_curve(const Trace& trace, const std::vector<i64>& sizes, double warmup = 0.5) {
    const auto distances = stack_distances(trace);
    const auto start = static_cast<i64>(static_cast<double>(trace.size()) * warmup);
    const auto counted = std::max<i64>(1, static_cast<i64>(trace.size()) - start);
    std::vector<double> out;
    for (const i64 size : sizes) {
        const auto is_hit = [&](const std::optional<i64>& distance) { return distance && *distance <= size; };
        const auto hits = std::count_if(distances.begin() + start, distances.end(), is_hit);
        out.push_back(static_cast<double>(hits) / static_cast<double>(counted));
    }
    return out;
}

// ---------------------------------------------------------------- Che's approximation (Che, Tung & Wang, 2002)

/// LRU under independent requests behaves as if every key stayed in the cache for the same
/// "characteristic time" T after its last request (T is counted in requests).
///
/// 1 - exp(-p_i T) is the chance that key i is requested within T. Added up over the keys it is the
/// expected number of distinct keys requested within T, and that number must fill the cache:
///
///     sum_i (1 - exp(-p_i T)) = C
///
/// The left side only grows with T, so bisection finds T: start with an interval that contains it and
/// halve it (here on a log scale) 60 times.
inline double che_time(const std::vector<Bucket>& keys, i64 capacity) {
    const auto distinct_keys_within = [&](double t) {
        std::vector<double> terms;
        for (const Bucket& k : keys) terms.push_back(k.count * -std::expm1(-k.p * t));  // -expm1(-x) = 1 - e^-x
        return fsum(terms);
    };
    const auto c = static_cast<double>(capacity);
    double lo = 1e-9, hi = 1.0;
    while (distinct_keys_within(hi) < c) hi *= 2;
    for (int i = 0; i < 60; ++i) {
        const double mid = std::sqrt(lo * hi);
        (distinct_keys_within(mid) < c ? lo : hi) = mid;
    }
    return std::sqrt(lo * hi);
}

/// The hit ratio of that LRU: a request for key i (probability p_i) hits if the key was also requested
/// within the last T, so h = sum_i p_i (1 - exp(-p_i T)). Takes zipf_buckets(), so a catalogue of
/// 10^9 keys costs milliseconds.
inline double che_lru_hit_ratio(const std::vector<Bucket>& keys, i64 capacity) {
    double n_keys = 0;
    for (const Bucket& k : keys) n_keys += k.count;
    if (static_cast<double>(capacity) >= n_keys) return 1.0;
    const double t = che_time(keys, capacity);
    std::vector<double> terms;
    for (const Bucket& k : keys) terms.push_back(k.count * k.p * -std::expm1(-k.p * t));
    return fsum(terms);
}
/// The same from the probability of every single key.
inline double che_lru_hit_ratio(const std::vector<double>& probs, i64 capacity) {
    std::vector<Bucket> keys;
    for (const double p : probs) keys.push_back({1, p});
    return che_lru_hit_ratio(keys, capacity);
}

// ---------------------------------------------------------------- latency

/// Expected latency. A miss usually pays t_hit too (the cache lookup): include it in t_miss.
inline double mean_latency(double h, double t_hit, double t_miss) { return h * t_hit + (1 - h) * t_miss; }

/// Latencies of n requests in ms: every request pays a cache lookup of `hit_ms` on average; with
/// probability 1 - h it also pays a database read of `miss_ms` on average.
///
/// Both are lognormal, e^X with X normal: mostly a bit below the mean, with a few slow ones that pull
/// the mean up. Shifting X by -sigma^2 / 2 makes the mean exactly hit_ms; the median is then
/// hit_ms * e^(-sigma^2 / 2), here 0.88 * hit_ms.
inline std::vector<double> sample_latencies(double h, int n = 20'000, i64 seed = 0, double hit_ms = 0.5,
                                            double miss_ms = 10.0, double sigma = 0.5) {
    Random rng(seed);
    const double shift = -sigma * sigma / 2;
    std::vector<double> out;
    for (int i = 0; i < n; ++i) {
        double ms = hit_ms * std::exp(rng.gauss(shift, sigma));
        if (rng.random() >= h) ms += miss_ms * std::exp(rng.gauss(shift, sigma));
        out.push_back(ms);
    }
    return out;
}

// ---------------------------------------------------------------- cost

/// The assumptions of the cost model: round numbers you can defend. Change them for your cloud.
struct CostModel {
    double qps = 300'000;                ///< read requests per second at peak
    i64 n_objects = 1'000'000'000;       ///< catalogue size
    double object_kb = 4.0;              ///< value size
    double overhead_kb = 0.1;            ///< key + metadata + allocator slack per item
    double alpha = 0.9;                  ///< Zipf skew
    double ram_usd_per_gb_month = 10.0;  ///< in-memory cache capacity, all-in
    double db_qps_per_node = 5'000;      ///< point reads one database node serves at the latency SLO
    double db_usd_per_node_month = 1'500;
};

/// What a cache of `objects` objects with hit ratio `hit` costs per month, with the database behind it.
struct Cost {
    i64 objects;
    double hit;
    double gb, ram;  ///< cache size in GB, and its price in dollars
    double miss_qps;
    i64 db_nodes;  ///< whole nodes, at least one
    double db;     ///< their price in dollars
    double total;
};
inline Cost cost_per_month(i64 objects, double hit, const CostModel& m) {
    Cost c{};
    c.objects = objects;
    c.hit = hit;
    c.gb = static_cast<double>(objects) * (m.object_kb + m.overhead_kb) / 1e6;
    c.ram = c.gb * m.ram_usd_per_gb_month;
    c.miss_qps = m.qps * (1 - hit);
    c.db_nodes = std::max<i64>(1, static_cast<i64>(std::ceil(c.miss_qps / m.db_qps_per_node)));
    c.db = static_cast<double>(c.db_nodes) * m.db_usd_per_node_month;
    c.total = c.ram + c.db;
    return c;
}
/// The same for an LRU cache, whose hit ratio comes from Che's approximation over `keys`.
inline Cost lru_cost(i64 objects, const CostModel& m, const std::vector<Bucket>& keys) {
    return cost_per_month(objects, che_lru_hit_ratio(keys, objects), m);
}

/// The exact minimum of the cost curve. Database capacity comes in whole nodes, so for each node
/// count n the cheapest cache is the smallest one whose hit ratio keeps the misses within n nodes
/// (found by bisection); the optimum sits just right of a step in the staircase.
inline Cost cost_optimum(const CostModel& m, const std::vector<Bucket>& keys) {
    Cost best = lru_cost(m.n_objects, m, keys);
    for (int percent = 1; percent < 100; ++percent)  // where, roughly?
        if (const Cost c = lru_cost(m.n_objects * percent / 100, m, keys); c.total < best.total) best = c;
    const i64 about = best.db_nodes;
    for (i64 n = std::max<i64>(1, about - 4); n <= about + 4; ++n) {
        const double needed_hit = 1 - static_cast<double>(n) * m.db_qps_per_node / m.qps;
        i64 lo = 0, hi = m.n_objects;
        while (hi - lo > m.n_objects / 4096) {
            const i64 mid = (lo + hi) / 2;
            (che_lru_hit_ratio(keys, mid) >= needed_hit ? hi : lo) = mid;
        }
        if (const Cost c = lru_cost(hi, m, keys); c.total < best.total) best = c;
    }
    return best;
}

}  // namespace caching
