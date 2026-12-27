#pragma once
/// @file
/// Multi-region writes: what asynchronous replication costs you, measured.
///
/// What it builds:
///   - Active-passive with asynchronous replication: each write reaches the passive region after a
///     random delay with mean `lag`. If the active region dies and you fail over, every write still
///     in flight is gone. Expected loss = write rate x mean lag (the RPO in writes), whatever the
///     shape of the delay distribution.
///   - Active-active with last-writer-wins (LWW): both regions accept writes to the same key; each
///     write reaches the other region after `delay` seconds. Two writes are CONCURRENT if neither had
///     seen the other: |t_a - t_b| < delay. LWW keeps the one with the larger timestamp and silently
///     drops the other (a lost update).
///         concurrent pairs per second = 2 lam_a lam_b d
///         lost writes per second      = lam_a (1 - e^(-lam_b d)) + lam_b (1 - e^(-lam_a d))
///     (an A write is lost if some B write lands in the next d seconds, a Poisson event)
///   - Single-home per key (each key is written only in its home region): zero conflicts, but a user
///     far from the key's home pays the cross-region round trip on every write.
///
/// Key idea: asynchronous replication buys local latency with a number you can compute: lost writes
/// on failover, or silently overwritten writes in active-active.
///
/// The program is regions.cpp: ./run architecture/regions

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace architecture {

using namespace lab;

/// Times of random events that arrive at `rate` per second, from 0 to `horizon`: a Poisson process,
/// whose gaps are independent exponentials with mean 1 / rate.
inline std::vector<double> poisson_times(double rate, double horizon, Random& rng) {
    std::vector<double> out;
    for (double t = rng.expovariate(rate); t < horizon; t += rng.expovariate(rate)) out.push_back(t);
    return out;
}

struct FailoverLoss {
    double mean = 0;   ///< writes lost, averaged over the trials
    double p_any = 0;  ///< share of the trials that lost at least one write
};
/// The active region dies at time F. Each write needs its own replication delay (exponential, mean
/// `lag`) and is lost if t + delay > F. The expected loss is rate x lag for ANY delay distribution:
/// `rate` writes start every second and each is in flight for `lag` seconds on average.
inline FailoverLoss failover_loss(double rate, double lag, int trials, int seed) {
    Random rng(seed);
    const double window = 12 * lag;  // a write older than this has arrived with probability 1 - e^-12
    double lost_total = 0;
    int any_lost = 0;
    for (int i = 0; i < trials; ++i) {
        int lost = 0;
        for (const double t : poisson_times(rate, window, rng)) lost += t + rng.expovariate(1 / lag) > window;
        lost_total += lost;
        any_lost += lost > 0;
    }
    return {lost_total / trials, static_cast<double>(any_lost) / trials};
}

struct Conflicts {
    double pairs = 0;  ///< pairs of writes in different regions that did not see each other
    double lost = 0;   ///< writes silently dropped by last-writer-wins
};

/// Count concurrent cross-region pairs and lost writes in `horizon` seconds of traffic on one key.
inline Conflicts lww_sim(double rate_a, double rate_b, double delay, double horizon, int seed) {
    Random rng(seed);
    const std::vector<double> a = poisson_times(rate_a, horizon, rng), b = poisson_times(rate_b, horizon, rng);
    // How many of the sorted times v lie strictly between `from` and `to`.
    const auto between = [](const std::vector<double>& v, double from, double to) {
        return std::lower_bound(v.begin(), v.end(), to) - std::upper_bound(v.begin(), v.end(), from);
    };
    Conflicts c;
    for (const double t : a) c.pairs += static_cast<double>(between(b, t - delay, t + delay));
    for (const double t : a) c.lost += between(b, t, t + delay) > 0;
    for (const double t : b) c.lost += between(a, t, t + delay) > 0;
    return c;
}

/// The formulas for the same two numbers.
/// Pairs: every A write meets the B writes of the `delay` seconds before it and the `delay` seconds
/// after it, 2 delay rate_b of them on average.
/// Lost: an A write survives only if no B write lands in the next `delay` seconds, probability
/// e^(-rate_b delay); the same with the regions swapped.
inline Conflicts lww_expected(double rate_a, double rate_b, double delay, double horizon) {
    return {2 * rate_a * rate_b * delay * horizon,
            horizon * (rate_a * (1 - std::exp(-rate_b * delay)) + rate_b * (1 - std::exp(-rate_a * delay)))};
}

/// Who accepts a write, which decides what the write costs a user.
enum class WriteStrategy { ActivePassive, ActiveActive, SingleHome };
inline std::string describe(WriteStrategy s) {
    switch (s) {
        case WriteStrategy::ActivePassive: return "active-passive (user in the passive region)";
        case WriteStrategy::ActiveActive: return "active-active (LWW)";
        case WriteStrategy::SingleHome: return "single-home per key";
    }
    return "?";
}

/// Expected write latency for a user, given the share of their writes whose key is homed in their
/// own region (only single-home cares).
inline double write_latency(WriteStrategy s, double local_ms, double rtt_ms, double home_fraction) {
    switch (s) {
        case WriteStrategy::ActivePassive: return local_ms + rtt_ms;
        case WriteStrategy::ActiveActive: return local_ms;
        case WriteStrategy::SingleHome: break;
    }
    return local_ms + (1 - home_fraction) * rtt_ms;
}

}  // namespace architecture
