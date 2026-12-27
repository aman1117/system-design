#pragma once
/// @file
/// Rate limiters from scratch: the six classic algorithms and three ways to run one across many
/// gateway nodes.
///
/// Every limiter answers one question, `allow(now)`, for a request arriving at time `now` (seconds).
/// They differ in what they remember and in which promise they keep:
///
///   TokenBucket           rate r, burst b: in ANY interval of length d at most b + r*d requests pass.
///   LeakyBucketMeter      the same promise seen upside down (a bucket that fills and leaks).
///   GCRA                  the same promise again, storing ONE timestamp instead of (tokens, last).
///   LeakyBucketQueue      a shaper, not a policer: it delays requests so they leave evenly spaced.
///   FixedWindow           at most N per aligned window, but up to 2N across a window boundary.
///   SlidingLog            exactly at most N in any window of length W, at the cost of N timestamps.
///   SlidingWindowCounter  two counters and a weighted estimate: <= N + prev * f (f = window elapsed).
///
/// The key idea: a limiter is defined by its invariant, and reliability_check.cpp tests each
/// invariant by brute force over every window of a random trace. The token bucket family is a
/// template over the number type, so the check can feed it fractions and get exact (not
/// approximate) equivalences.
///
/// simulate_distributed() runs one global limit over several gateway nodes with three strategies: a
/// central counter (exact, one network round trip per request), a static local split (no network,
/// under-admits under skew) and local counters synchronised every S seconds (overshoots by about
/// the demand that arrives in S seconds).
///
/// rate_limiters.cpp prints the comparison tables: ./run reliability/rate_limiters

#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace reliability {

using namespace lab;

// ---------------------------------------------------------------- the token bucket family

/// Holds up to `burst` tokens, refilled continuously at `rate` tokens/s; a request takes one.
template <class Num = double> class TokenBucket {
  public:
    TokenBucket(Num rate, Num burst) : rate(rate), burst(burst), tokens(burst) {}

    /// Refill by (now - last) * rate, capped at `burst`, then take `cost` tokens if there are that
    /// many: return true (admitted) or false (tokens unchanged). `now` never decreases.
    /// Invariant: admitted cost in any [t_i, t_j] <= burst + rate * (t_j - t_i), and the decisions
    /// equal GCRA's exactly. Graded by reliability_check.cpp sections 1-2 (README section 8).
    bool allow(Num now, Num cost = 1) {
        if (last) tokens = std::min(burst, tokens + (now - *last) * rate);
        last = now;
        if (tokens < cost) return false;
        tokens -= cost;
        return true;
    }

    Num rate, burst;
    Num tokens;
    std::optional<Num> last;  ///< time of the previous request; empty before the first one
};

/// A bucket of size `capacity` that leaks `rate` units/s; a request adds one unit if it fits.
/// level == burst - tokens of the equivalent token bucket, so the decisions are identical.
template <class Num = double> class LeakyBucketMeter {
  public:
    LeakyBucketMeter(Num rate, Num capacity) : rate(rate), capacity(capacity) {}

    bool allow(Num now, Num cost = 1) {
        if (last) level = std::max(Num(0), level - (now - *last) * rate);
        last = now;
        if (level + cost > capacity) return false;
        level += cost;
        return true;
    }

    Num rate, capacity;
    Num level = 0;
    std::optional<Num> last;
};

/// Generic Cell Rate Algorithm (from ATM networks; used by many Redis rate limiters).
///
/// Its state is one number, the theoretical arrival time `tat`: the time at which the bucket would
/// be full again. Each request pushes it `interval` = 1/rate into the future; a request is allowed
/// if that does not push it more than burst * interval ahead of now.
template <class Num = double> class GCRA {
  public:
    GCRA(Num rate, Num burst) : interval(Num(1) / rate), limit(burst * interval) {}

    /// One number of state: new_tat = max(tat, now) + cost * interval would be the new theoretical
    /// arrival time; admit (and store it) only if new_tat - now <= burst * interval, else return
    /// false and leave tat unchanged. Must make exactly the token bucket's decisions (checked with
    /// exact fractions). Graded by reliability_check.cpp section 1 (README section 8).
    bool allow(Num now, Num cost = 1) {
        const Num new_tat = std::max(tat.value_or(now), now) + cost * interval;
        if (new_tat - now > limit) return false;
        tat = new_tat;
        return true;
    }

    Num interval, limit;
    std::optional<Num> tat;  ///< empty before the first request: the bucket is full
};

/// The leaky bucket as a queue (a traffic shaper): requests wait in a FIFO of `capacity` and leave
/// at a constant `rate`.
class LeakyBucketQueue {
  public:
    LeakyBucketQueue(double rate, int capacity) : interval(1 / rate), capacity(capacity) {}

    /// The departure time of a request that arrives at `now`, or nothing if the queue is full.
    std::optional<double> offer(double now) {
        while (!departures.empty() && departures.front() <= now) departures.pop_front();
        if (std::ssize(departures) >= capacity) return std::nullopt;
        last_departure = last_departure ? std::max(now, *last_departure + interval) : now;
        departures.push_back(*last_departure);
        return last_departure;
    }
    bool allow(double now) { return offer(now).has_value(); }

    double interval;
    int capacity;
    std::deque<double> departures;  ///< of the requests still waiting
    std::optional<double> last_departure;
};

// ---------------------------------------------------------------- the window family

/// Number w of the aligned window [w*W, (w+1)*W) that contains `now`. The obvious floor(now / W) can
/// round a time just before a boundary up into the next window; fmod() is exact, so this cannot.
inline i64 window_of(double now, double window) {
    return static_cast<i64>(std::round((now - std::fmod(now, window)) / window));
}

/// At most `limit` requests per aligned window. One counter per key.
class FixedWindow {
  public:
    FixedWindow(double limit, double window) : limit(limit), window(window) {}

    bool allow(double now, int cost = 1) {
        const i64 w = window_of(now, window);
        if (w != current) current = w, count = 0;
        if (count + cost > limit) return false;
        count += cost;
        return true;
    }

    double limit, window;
    i64 current = -1;  ///< the window being counted; -1 before the first request
    int count = 0;
};

/// Keeps the timestamp of every admitted request in the last W seconds: exact, O(N) memory.
class SlidingLog {
  public:
    SlidingLog(int limit, double window) : limit(limit), window(window) {}

    bool allow(double now, int cost = 1) {
        while (!log.empty() && log.front() <= now - window) log.pop_front();
        if (std::ssize(log) + cost > limit) return false;
        log.insert(log.end(), static_cast<std::size_t>(cost), now);
        return true;
    }

    int limit;
    double window;
    std::deque<double> log;
};

/// Two counters (previous and current aligned window) and a weighted estimate of the sliding count:
/// prev * (1 - f) + curr, where f is the fraction of the current window that has elapsed. Exact if
/// the previous window's requests were spread evenly; never worse than N + prev * f.
class SlidingWindowCounter {
  public:
    SlidingWindowCounter(int limit, double window) : limit(limit), window(window) {}

    /// Weighted count of the sliding window ending at `now`: prev * (1 - f) + curr, where f is the
    /// elapsed fraction of the current aligned window. Rolls the counters when `now` enters a new
    /// window (prev = curr only if the windows are adjacent, else 0). Error bound checked by
    /// reliability_check.cpp section 5, including ~2N on a ramp (README section 8).
    double estimate(double now) {
        const i64 w = window_of(now, window);
        if (w != current) {
            prev = current == w - 1 ? curr : 0;
            current = w, curr = 0;
        }
        const double f = (now - w * window) / window;
        return prev * (1 - f) + curr;
    }
    bool allow(double now, int cost = 1) {
        if (estimate(now) + cost > limit) return false;
        curr += cost;
        return true;
    }

    int limit;
    double window;
    i64 current = -1;  ///< the window being counted; -1 before the first request
    int curr = 0, prev = 0;
};

// ---------------------------------------------------------------- one interface, traces, measurements

/// Any limiter, behind the one question they all answer.
struct Limiter {
    std::function<bool(double)> allow;
};

inline const std::vector<std::string> LIMITERS = {"token_bucket", "leaky_meter", "gcra",           "leaky_queue",
                                                  "fixed_window", "sliding_log", "sliding_counter"};

/// Every limiter configured for the same headline policy: `limit` requests per `window` s.
inline Limiter make_limiter(const std::string& name, int limit, double window) {
    const auto wrap = [](auto limiter) {
        return Limiter{[limiter](double now) mutable { return limiter.allow(now); }};
    };
    const double rate = limit / window;
    if (name == "token_bucket") return wrap(TokenBucket<>(rate, limit));
    if (name == "leaky_meter") return wrap(LeakyBucketMeter<>(rate, limit));
    if (name == "gcra") return wrap(GCRA<>(rate, limit));
    if (name == "leaky_queue") return wrap(LeakyBucketQueue(rate, limit));
    if (name == "fixed_window") return wrap(FixedWindow(limit, window));
    if (name == "sliding_log") return wrap(SlidingLog(limit, window));
    if (name == "sliding_counter") return wrap(SlidingWindowCounter(limit, window));
    throw std::invalid_argument("unknown limiter " + name);
}

/// Feed a sorted trace of arrival times to a fresh limiter; return the admitted timestamps.
template <class L> std::vector<double> run(L limiter, const std::vector<double>& times) {
    std::vector<double> admitted;
    for (const double t : times)
        if (limiter.allow(t)) admitted.push_back(t);
    return admitted;
}

/// The most admitted requests in any window (t - W, t] (two pointers over a sorted list).
inline int max_in_window(const std::vector<double>& admitted, double window) {
    std::size_t lo = 0, best = 0;
    for (std::size_t hi = 0; hi < admitted.size(); ++hi) {
        while (admitted[lo] <= admitted[hi] - window) ++lo;
        best = std::max(best, hi - lo + 1);
    }
    return static_cast<int>(best);
}

/// Random arrivals (a Poisson process): independent gaps, exponentially distributed with mean 1/rate.
inline std::vector<double> poisson_trace(double rate, double duration, Random& rng, double start = 0.0) {
    std::vector<double> times;
    for (double t = start + rng.expovariate(rate); t < start + duration; t += rng.expovariate(rate)) times.push_back(t);
    return times;
}

/// Poisson background plus a dense burst every few seconds (a client in a retry loop).
inline std::vector<double> bursty_trace(double base_rate, double duration, Random& rng, double burst_every = 3.0,
                                        int burst_size = 150, double burst_len = 0.05) {
    std::vector<double> times = poisson_trace(base_rate, duration, rng);
    for (double t = rng.uniform(0, burst_every); t < duration; t += burst_every * rng.uniform(0.5, 1.5))
        for (int i = 0; i < burst_size; ++i) times.push_back(t + rng.uniform(0, burst_len));
    std::sort(times.begin(), times.end());
    return times;
}

/// The fixed-window exploit: `limit` requests just before a boundary, `limit` just after.
inline std::vector<double> boundary_attack(int limit, double window, int n_windows = 3, double eps = 1e-3) {
    std::vector<double> times;
    for (int k = 1; k <= n_windows; ++k) {
        const double b = k * window * 2;
        for (int i = 0; i < limit; ++i) times.push_back(b - eps + eps * i / limit);
        for (int i = 0; i < limit; ++i) times.push_back(b + eps * i / limit);
    }
    std::sort(times.begin(), times.end());
    return times;
}

/// The sliding-window-counter exploit: `limit` requests just before a boundary (the previous window
/// is now full), then one request every `step` s through the next window. The counter weights the
/// previous window by (1 - f) although all of its requests are still inside the sliding window, so
/// it admits about limit * f more: close to 2N by the end of the window.
inline std::vector<double> ramp_attack(int limit, double window, int n_windows = 3, double eps = 1e-3,
                                       double step = 1e-3) {
    std::vector<double> times;
    for (int k = 0; k < n_windows; ++k) {
        const double b = (2 * k + 1) * window * 2;
        for (int i = 0; i < limit; ++i) times.push_back(b - eps + eps * i / limit);
        for (int i = 0; i < static_cast<int>(window / step); ++i) times.push_back(b + step * i);
    }
    std::sort(times.begin(), times.end());
    return times;
}

// ---------------------------------------------------------------- one limit, many gateways

struct DistributedRun {
    std::vector<int> admitted;  ///< per 1-s window
    i64 round_trips = 0;        ///< to the shared store
};

/// One client is limited to `limit` req/s (fixed 1-s windows) across `nodes` gateways.
///
///   "central"  every request asks one shared counter (exact; costs a round trip each).
///   "split"    each node enforces limit / nodes locally (no coordination at all).
///   "sync"     each node admits against (global count at its last sync + its own count since), and
///              pushes its delta / pulls the global count every `sync` s.
///
/// `skew` in [0, 1): fraction of the traffic that a load balancer pins to node 0.
inline DistributedRun simulate_distributed(const std::string& strategy, int nodes, int limit, double demand,
                                           double duration, Random rng, double sync = 0.1, double skew = 0.0) {
    const std::vector<double> times = poisson_trace(demand, duration, rng);
    std::vector<int> route;  // the gateway each request lands on
    for (std::size_t i = 0; i < times.size(); ++i)
        route.push_back(rng.random() < skew ? 0 : static_cast<int>(rng.randrange(nodes)));

    DistributedRun out{std::vector<int>(static_cast<std::size_t>(duration)), 0};
    const auto admit = [&](double t) { ++out.admitted[static_cast<std::size_t>(t)]; };
    if (strategy == "central") {
        FixedWindow counter(limit, 1.0);
        for (const double t : times)
            if (counter.allow(t)) admit(t);
        out.round_trips = std::ssize(times);
        return out;
    }
    if (strategy == "split") {
        std::vector<FixedWindow> local(static_cast<std::size_t>(nodes), {static_cast<double>(limit) / nodes, 1.0});
        for (std::size_t i = 0; i < times.size(); ++i)
            if (local[route[i]].allow(times[i])) admit(times[i]);
        return out;
    }
    if (strategy != "sync") throw std::invalid_argument("unknown strategy " + strategy);

    // Requests and sync ticks in time order. The nodes take turns: their ticks are spread over `sync`.
    struct Event {
        double t;
        bool is_request;
        int node;
        auto operator<=>(const Event&) const = default;
    };
    std::vector<Event> events;
    for (std::size_t i = 0; i < times.size(); ++i) events.push_back({times[i], true, route[i]});
    for (int k = 1; k * sync < duration; ++k)
        for (int n = 0; n < nodes; ++n) events.push_back({k * sync - sync * n / nodes, false, n});
    std::sort(events.begin(), events.end());

    struct Node {
        int known = 0;   // global count of this window at the last sync
        int since = 0;   // admitted here since then
        int window = 0;  // the 1-s window both counts belong to
    };
    std::vector<Node> node(static_cast<std::size_t>(nodes));
    std::vector<int> shared(out.admitted.size());  // the store: what the nodes have reported, per window
    for (const auto& [t, is_request, n] : events) {
        const int w = static_cast<int>(t);
        Node& me = node[n];
        if (me.window != w || !is_request) {
            shared[me.window] += me.since;  // push our delta, pull the global count
            me = {shared[w], 0, w};
            ++out.round_trips;
        }
        if (is_request && me.known + me.since < limit) {
            ++me.since;
            admit(t);
        }
    }
    return out;
}

// ---------------------------------------------------------------- the accuracy table

inline const std::vector<std::string> TRACES = {"boundary attack", "ramp attack", "bursty", "poisson 2x"};

struct Accuracy {
    std::string limiter;
    std::vector<double> worst;   ///< per trace: the most admitted in any window, as a multiple of the limit
    double false_allow_pct = 0;  ///< of the bursty trace: allowed, but the exact sliding log denies
    double false_deny_pct = 0;   ///< denied, but the exact sliding log allows
};

/// Max admitted in any sliding window for each limiter on the four TRACES, plus disagreement with
/// the exact sliding log on the bursty trace.
inline std::vector<Accuracy> accuracy_table(int limit = 100, double window = 1.0, u64 seed = 1) {
    Random rng(seed);
    const std::vector<double> bursty = bursty_trace(60, 30.0, rng);
    const std::vector<std::vector<double>> traces = {boundary_attack(limit, window), ramp_attack(limit, window), bursty,
                                                     poisson_trace(2 * limit / window, 30.0, rng)};
    const auto decisions = [&](const std::string& name) {
        const std::vector<double> admitted = run(make_limiter(name, limit, window), bursty);
        return std::set<double>(admitted.begin(), admitted.end());
    };
    // Per cent of the bursty trace that is in `a` but not in `b`.
    const auto only_in_first = [&](const std::set<double>& a, const std::set<double>& b) {
        const auto n = std::count_if(a.begin(), a.end(), [&](double t) { return b.count(t) == 0; });
        return 100.0 * static_cast<double>(n) / static_cast<double>(bursty.size());
    };
    const std::set<double> exact = decisions("sliding_log");
    std::vector<Accuracy> rows;
    for (const std::string& name : LIMITERS) {
        Accuracy row{name, {}, only_in_first(decisions(name), exact), only_in_first(exact, decisions(name))};
        for (const std::vector<double>& times : traces) {
            const std::vector<double> admitted = run(make_limiter(name, limit, window), times);
            row.worst.push_back(static_cast<double>(max_in_window(admitted, window)) / limit);
        }
        rows.push_back(row);
    }
    return rows;
}

}  // namespace reliability
