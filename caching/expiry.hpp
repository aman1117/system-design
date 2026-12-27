#pragma once
/// @file
/// How expired keys actually leave memory: Redis-style lazy + active expiry, simulated.
///
/// Key idea. A TTL does not delete anything by itself. Redis removes an expired key in two ways:
///
///     lazy (passive)  a command that touches the key finds it expired and deletes it
///     active          10 times a second (hz = 10) a "slow cycle" tests 20 keys among the keys that have
///                     a TTL, deletes the expired ones, and repeats while more than 10% of the tested
///                     keys were expired (Redis >= 6; older docs say 25%), but stops after 25% of the
///                     cycle's time (25 ms of every 100 ms) whatever is left
///
/// Consequences you can compute, with N keys that have a TTL and E of them expiring per second:
///
///   * A key that is never read again is removed only when the sampler finds it. The sampler tests k
///     keys hz times a second, so it finds each stale key at rate hz * k / N. In balance as many are
///     found as expire, S * hz * k / N = E, so the stale (expired but resident) fraction settles at
///
///         S / N = E / (hz * k)             while that is below the 10% threshold
///
///     and a never-read key lingers N / (hz * k) seconds on average (10,000 keys -> ~50 s).
///   * Above that rate the cycle loops until a sample is <= 10% expired, yet the stale share settles
///     well above 10%: 30.7% with the slow cycle alone and 14.4% with fast cycles (2,000 expiries/s).
///     The CPU spent is ~ E * cost / stale fraction, because only that fraction of the tests deletes.
///   * Many keys with the same TTL (a cache warm-up, a batch job) expire together: the slow cycle hits
///     its 25 ms budget every 100 ms until the backlog is gone (an expiry storm that adds up to 25 ms to
///     command latency); TTL jitter spreads the same deletions over many seconds.
///
/// Simplifications: random sampling. Redis 6+ instead scans the expires table incrementally with a
/// cursor, visiting every key once per pass of N / (hz * k) seconds, so at low rates an expired key
/// waits about half a pass rather than a random time that averages a whole one: expect a stale fraction
/// nearer E / (2 * hz * k), and a never-read key gone within one pass. Also a simplified fast cycle (1 ms,
/// run when the last slow cycle ran out of time or the stale estimate is above the threshold), one
/// database, a fixed cost per tested key.
///
///     ./run caching/expiry

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"

namespace caching {

using namespace lab;

struct ExpiryConfig {
    int hz = 10;                    ///< slow cycles per second
    int keys_per_loop = 20;         ///< k: keys tested before deciding whether to go on
    double stale_threshold = 0.10;  ///< go on while more than this share of them was expired
    double cpu_budget = 0.25;       ///< share of its period a slow cycle may use: 25 ms of 100 ms
    double us_per_key = 1.0;        ///< cost of testing one key, in microseconds (an assumption)
    bool active = true;             ///< false: lazy expiry only
    bool fast_cycles = true;

    double budget_us() const { return cpu_budget * 1e6 / hz; }
};

/// The keys that have a TTL. (Values do not matter here, so they are not stored.)
class ExpiringStore {
  public:
    explicit ExpiringStore(const ExpiryConfig& config = {}, i64 seed = 0) : config(config), rng_(seed) {}

    void set(i64 key, double now, double ttl) {
        const auto [it, added] = slot_.try_emplace(key, items_.size());
        if (added) items_.push_back({key, 0});
        items_[it->second].expires = now + ttl;
    }
    /// True on a hit. Lazy expiry: an expired key found by a command is deleted.
    bool get(i64 key, double now) {
        const auto it = slot_.find(key);
        if (it == slot_.end()) return false;
        if (items_[it->second].expires > now) return true;
        remove(it->second);
        ++deleted_lazy;
        return false;
    }

    /// One active-expiry cycle at time `now` (seconds); returns the simulated microseconds it used,
    /// us_per_key for every tested key. The budget is config.budget_us() for a slow cycle and FAST_US for
    /// a fast one. Loop: test k random keys (fewer if there are fewer) and delete the expired ones; stop
    /// when the budget is spent (then set ran_out_of_time) or when at most stale_threshold of this sample
    /// was expired. Never deletes a live key. At the end move stale_estimate 5% of the way towards the
    /// expired share of everything tested.
    /// README section 8, "What a TTL costs"; graded by cache_check section 10.
    double active_cycle(double now, bool fast = false) {
        if (!config.active) return 0.0;
        const double budget = fast ? FAST_US : config.budget_us();
        double used = 0;
        int all_tested = 0, all_expired = 0;
        ran_out_of_time = false;
        while (!items_.empty()) {
            const int tested = std::min(config.keys_per_loop, static_cast<int>(items_.size()));
            int expired = 0;
            for (int i = 0; i < tested; ++i) {
                const auto slot = static_cast<std::size_t>(rng_.below(static_cast<i64>(items_.size())));
                used += config.us_per_key;
                if (items_[slot].expires <= now) {
                    remove(slot);
                    ++deleted_active;
                    ++expired;
                }
            }
            all_tested += tested;
            all_expired += expired;
            if (used >= budget) {
                ran_out_of_time = true;
                break;  // resume in the next cycle
            }
            if (expired <= config.stale_threshold * tested) break;  // few enough stale keys in this sample
        }
        if (all_tested > 0) stale_estimate = 0.05 * all_expired / all_tested + 0.95 * stale_estimate;
        return used;
    }
    /// Redis runs a fast cycle before sleeping only if the last cycle ran out of time or the estimated
    /// stale share is at least the threshold.
    bool fast_cycle_due() const {
        return config.active && config.fast_cycles && (ran_out_of_time || stale_estimate >= config.stale_threshold);
    }

    std::size_t size() const { return items_.size(); }
    bool contains(i64 key) const { return slot_.contains(key); }
    /// Keys that have expired and still occupy memory.
    i64 stale(double now) const {
        return std::count_if(items_.begin(), items_.end(), [&](const Item& i) { return i.expires <= now; });
    }

    static constexpr double FAST_US = 1000;  ///< a fast cycle: 1 ms, at most every 2 ms
    const ExpiryConfig config;
    bool ran_out_of_time = false;  ///< did the last cycle spend its whole budget?
    double stale_estimate = 0;     ///< moving average of the expired share of the samples
    i64 deleted_lazy = 0, deleted_active = 0;

  private:
    /// Delete in O(1): the last key moves into the freed slot.
    void remove(std::size_t slot) {
        slot_.erase(items_[slot].key);
        if (slot + 1 < items_.size()) {
            items_[slot] = items_.back();
            slot_[items_[slot].key] = slot;
        }
        items_.pop_back();
    }

    struct Item {
        i64 key;
        double expires;  // absolute time in seconds
    };
    std::vector<Item> items_;                    // without gaps, so a random key costs O(1)
    std::unordered_map<i64, std::size_t> slot_;  // key -> its place in items_
    Random rng_;
};

/// Low-rate regime of the random-sampling model: each stale key is found at rate hz * k / N, so
/// stale / N = E / (hz * k). The cursor scan of Redis 6+ finds it after about half a pass: ~E / (2 * hz * k).
inline double expected_stale_fraction(double expire_rate, int hz = 10, int keys_per_loop = 20) {
    return expire_rate / (hz * keys_per_loop);
}

/// A TTL in seconds: always the same, or drawn uniformly between two bounds (that is TTL jitter).
struct Ttl {
    double lo, hi;
    Ttl(double fixed) : lo(fixed), hi(fixed) {}  // NOLINT: a plain number is a fixed TTL
    Ttl(double lo, double hi) : lo(lo), hi(hi) {}
    double draw(Random& rng) const { return lo == hi ? lo : rng.uniform(lo, hi); }
};

struct ExpiryScenario {
    double duration;    ///< seconds
    double write_rate;  ///< new keys per second
    Ttl ttl;
    double read_rate = 1000;  ///< reads per second, only of the `recent` newest keys:
    i64 recent = 1000;        ///< older ones are never read again, like abandoned sessions
    i64 preload = 0;          ///< keys written at t = 0 ...
    Ttl preload_ttl = 60.0;   ///< ... and their TTL
    double measure_from = 0, measure_every = 1;
    i64 seed = 1;
    ExpiryConfig config = {};
};
struct ExpiryStats {
    std::vector<double> time, stale_share, keys;      ///< one entry per measurement
    std::vector<double> cycle_time, slow_ms, all_ms;  ///< per 100 ms: work of the slow cycle, and with the fast ones
    double budget_ms = 0;
};

/// Write new keys, read recent ones, and let the store expire the rest. One step per slow cycle.
inline ExpiryStats simulate_expiry(const ExpiryScenario& s) {
    Random rng(s.seed);
    ExpiringStore store(s.config, s.seed);
    const double step = 1.0 / s.config.hz;
    i64 next_key = 0;
    for (; next_key < s.preload; ++next_key) store.set(next_key, 0.0, s.preload_ttl.draw(rng));

    ExpiryStats out;
    out.budget_ms = s.config.budget_us() / 1000;
    double writes_due = 0, reads_due = 0, next_measure = s.measure_from;
    for (double now = 0; now < s.duration; now = round_to(now + step, 9)) {  // rounded, so that 0.1 steps do not drift
        for (writes_due += s.write_rate * step; writes_due >= 1; --writes_due)
            store.set(next_key++, now, s.ttl.draw(rng));
        reads_due += s.read_rate * step;
        for (const i64 readable = std::min(s.recent, next_key - s.preload); reads_due >= 1 && readable > 0; --reads_due)
            store.get(next_key - readable + rng.below(readable), now);

        const double slow = store.active_cycle(now);
        double used = slow;
        const double between_fast = 0.002;  // a busy server's event loop comes round this often (seconds)
        const double end = now + step - 1e-12;
        for (double t = now + std::max(slow / 1e6, between_fast); t < end && store.fast_cycle_due(); t += between_fast)
            used += store.active_cycle(t, true);
        out.cycle_time.push_back(now);
        out.slow_ms.push_back(slow / 1000);
        out.all_ms.push_back(used / 1000);

        if (now >= next_measure) {
            const auto n = static_cast<double>(store.size());
            out.time.push_back(now);
            out.keys.push_back(n);
            out.stale_share.push_back(n > 0 ? static_cast<double>(store.stale(now)) / n : 0.0);
            next_measure += s.measure_every;
        }
    }
    return out;
}

/// An expiry storm: n keys written at t = 0 with `ttl`, plus 200 ordinary writes per second.
struct Storm {
    double worst_block_ms;  ///< the longest slow cycle: every client waits for it
    double peak_cpu;        ///< the largest share of a 100 ms window spent expiring
    i64 cycles_at_budget;
    double budget_ms;
};
inline Storm storm(i64 n, Ttl ttl) {
    const ExpiryStats s = simulate_expiry(
        {.duration = 90, .write_rate = 200, .ttl = {30, 90}, .preload = n, .preload_ttl = ttl, .measure_every = 10});
    const auto at_budget = [&](double ms) { return ms >= s.budget_ms - 1e-9; };
    return {*std::max_element(s.slow_ms.begin(), s.slow_ms.end()),
            *std::max_element(s.all_ms.begin(), s.all_ms.end()) / 100,
            std::count_if(s.slow_ms.begin(), s.slow_ms.end(), at_budget), s.budget_ms};
}

}  // namespace caching
