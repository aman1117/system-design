#pragma once
/// @file
/// Synthetic access traces: the workloads that make eviction policies win or lose.
///
/// Real cache traffic is skewed: a few keys get most requests. The standard model is Zipf: the key of
/// popularity rank r is requested with probability
///
///     p(r) = r^(-alpha) / H(N, alpha),      H(N, alpha) = sum_{i=1..N} i^(-alpha)
///
/// With 3 keys and alpha = 1 the weights are 1, 1/2 and 1/3. They add up to 11/6, so the keys get 55%,
/// 27% and 18% of the requests. alpha ~ 0.6-1.2 fits web, CDN, key-value and database traffic in most
/// published traces. On top of that, real traffic has *patterns* that break naive policies:
///
///   zipf_trace          independent draws (the "independent reference model", IRM)
///   scan_polluted       Zipf plus periodic one-time sequential scans (batch jobs, crawlers, backups)
///   shifting_hot_set    Zipf whose hot keys change every phase (news, trends, deploys)
///   loop_trace          a cyclic loop over slightly more keys than the cache holds (LRU's worst case)
///
/// Also here: the exact and approximate generalized harmonic number H(N, alpha), and a log-bucketed
/// Zipf, so you can reason about catalogues of 10^9 keys without storing 10^9 numbers.
///
///     ./run caching/workloads         popularity tables for alpha = 0.6 to 1.2

#include <algorithm>
#include <cmath>
#include <numeric>
#include <set>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"

namespace caching {

using namespace lab;

/// The keys requested, in order.
using Trace = std::vector<i64>;

/// The probability of each key, most popular first.
inline std::vector<double> zipf_probs(i64 n_keys, double alpha) {
    std::vector<double> p;
    for (i64 r = 1; r <= n_keys; ++r) p.push_back(std::pow(r, -alpha));
    const double sum = total(p);
    for (double& x : p) x /= sum;
    return p;
}

/// Draws ranks 0..n-1 with P(rank r) proportional to (r + 1)^(-alpha). It adds the probabilities up
/// (the cumulative distribution) and finds where a uniform random number falls by binary search.
class ZipfSampler {
  public:
    ZipfSampler(i64 n_keys, double alpha) : cumulative_(zipf_probs(n_keys, alpha)) {
        std::partial_sum(cumulative_.begin(), cumulative_.end(), cumulative_.begin());
        cumulative_.back() = 1.0;  // it can miss 1 by a rounding error
    }
    i64 draw(Random& rng) const {
        return std::lower_bound(cumulative_.begin(), cumulative_.end(), rng.random()) - cumulative_.begin();
    }

  private:
    std::vector<double> cumulative_;
};

/// Independent Zipf draws. Key ids are popularity ranks (0 = most popular).
inline Trace zipf_trace(i64 n_keys, double alpha, std::size_t length, i64 seed = 0) {
    Random rng(seed);
    const ZipfSampler sampler(n_keys, alpha);
    Trace trace(length);
    for (i64& key : trace) key = sampler.draw(rng);
    return trace;
}

/// Zipf traffic, but after every `scan_every` requests a scan reads `scan_len` keys that are never
/// used again. Scan keys are negative, so they never collide with the Zipf keys.
inline Trace scan_polluted(i64 n_keys, double alpha, std::size_t length, int scan_every = 2000, int scan_len = 1000,
                           i64 seed = 0) {
    Random rng(seed);
    const ZipfSampler sampler(n_keys, alpha);
    Trace trace;
    i64 next_scan_key = -1;
    while (trace.size() < length) {
        for (int i = 0; i < scan_every; ++i) trace.push_back(sampler.draw(rng));
        for (int i = 0; i < scan_len; ++i) trace.push_back(next_scan_key--);
    }
    trace.resize(length);
    return trace;
}

/// Zipf whose rank -> key mapping is reshuffled at the start of each phase.
inline Trace shifting_hot_set(i64 n_keys, double alpha, std::size_t length, int phases = 4, i64 seed = 0) {
    Random rng(seed);
    const ZipfSampler sampler(n_keys, alpha);
    const std::size_t per_phase = length / static_cast<std::size_t>(phases);
    Trace trace, key_of_rank(static_cast<std::size_t>(n_keys));
    for (int phase = 0; phase < phases; ++phase) {
        std::iota(key_of_rank.begin(), key_of_rank.end(), 0);
        rng.shuffle(key_of_rank);
        for (std::size_t i = 0; i < per_phase; ++i) trace.push_back(key_of_rank[sampler.draw(rng)]);
    }
    return trace;
}

inline Trace loop_trace(i64 n_keys, std::size_t length) {
    Trace trace;
    for (std::size_t i = 0; i < length; ++i) trace.push_back(static_cast<i64>(i) % n_keys);
    return trace;
}

// ---------------------------------------------------------------- Zipf maths for big catalogues

inline constexpr i64 EXACT_UPTO = 10'000;

/// sum_{r=lo..hi} r^(-alpha): exact for small ranks, an integral beyond.
///
/// The term r^(-alpha) is close to the area under x^(-alpha) from r - 1/2 to r + 1/2, so the sum is
/// close to the area from lo - 1/2 to hi + 1/2. The relative error of a term is about
/// alpha (alpha + 1) / (24 r^2), below 10^-8 for r > 10^4: far smaller than anything we print.
inline double partial_sum(i64 lo, i64 hi, double alpha) {
    if (hi < lo) return 0.0;
    if (hi <= EXACT_UPTO) {
        std::vector<double> terms;
        for (i64 r = lo; r <= hi; ++r) terms.push_back(std::pow(r, -alpha));
        return fsum(terms);
    }
    if (lo <= EXACT_UPTO) return partial_sum(lo, EXACT_UPTO, alpha) + partial_sum(EXACT_UPTO + 1, hi, alpha);
    const double a = lo - 0.5, b = hi + 0.5;
    if (std::fabs(alpha - 1.0) < 1e-12) return std::log(b / a);
    return (std::pow(b, 1 - alpha) - std::pow(a, 1 - alpha)) / (1 - alpha);
}

/// H(n, alpha) = sum_{r=1..n} r^(-alpha), the number that turns Zipf weights into probabilities.
inline double harmonic(i64 n, double alpha) { return partial_sum(1, n, alpha); }

/// Fraction of requests that go to the k most popular keys = H(k) / H(n).
///
/// This is also the hit ratio of a *perfect* static cache of the top k keys: the best a cache of size
/// k can do when requests are independent and it cannot see the future (Belady can, and does better).
inline double top_k_share(i64 n, double alpha, i64 k) { return harmonic(k, alpha) / harmonic(n, alpha); }

/// Keys that are about equally popular.
struct Bucket {
    double count;  ///< how many keys
    double p;      ///< the request probability of each one
};
/// Group ranks 1..n into log-spaced buckets. Formulas that sum over keys (like Che's approximation in
/// cache_sim.hpp) can sum over buckets instead: 10^9 keys -> 2,000 terms.
inline std::vector<Bucket> zipf_buckets(i64 n, double alpha, int buckets = 2000) {
    std::set<i64> edges = {1, n + 1};
    for (int i = 0; i <= buckets; ++i) edges.insert(round_even(std::pow(n, static_cast<double>(i) / buckets)));
    const double all = harmonic(n, alpha);
    std::vector<Bucket> out;
    for (auto lo = edges.begin(), hi = std::next(lo); hi != edges.end(); ++lo, ++hi) {
        const auto count = static_cast<double>(*hi - *lo);
        out.push_back({count, partial_sum(*lo, *hi - 1, alpha) / all / count});
    }
    return out;
}

}  // namespace caching
