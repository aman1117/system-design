#pragma once
/// @file
/// Cache stampedes (thundering herds) and avalanches, simulated: what happens to the database at the
/// instant a hot key expires, and four ways to handle it.
///
/// When a key that serves lambda requests/s expires and recomputing it takes delta seconds, every
/// request that arrives during those delta seconds also misses. With no protection the backend
/// receives about 1 + lambda * delta identical queries per expiry (2,000 req/s and a 200 ms query:
/// ~400 copies of the same query, all at once). The strategies:
///
///   none            every miss queries the backend                          (the stampede)
///   singleflight    the first miss queries; concurrent misses wait for it   (request coalescing,
///                   Go's singleflight, Facebook's memcache leases, Instagram's promise cache)
///   xfetch          each hit recomputes EARLY with probability exp(-gap / (delta * beta)),
///                   gap = time left before expiry (Vattani, Chierichetti & Lowenstein, VLDB 2015)
///   swr             stale-while-revalidate: after the soft TTL serve the stale value instantly and
///                   refresh once in the background (RFC 5861 for HTTP caches)
///
/// An *avalanche* is the many-key version: thousands of keys written at the same moment (a deploy, a
/// cache flush, a cold start) expire at the same moment. The fix is TTL jitter.
///
/// Everything runs on simulated time with seeded Poisson arrivals: no sleeps, deterministic.
///
///     ./run caching/stampede          one hot key under each strategy, then an avalanche

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <queue>
#include <string>
#include <tuple>
#include <vector>

#include "caching/workloads.hpp"

namespace caching {

enum class Strategy { None, Singleflight, XFetch, StaleWhileRevalidate };
inline const std::vector<Strategy> STRATEGIES = {Strategy::None, Strategy::Singleflight, Strategy::XFetch,
                                                 Strategy::StaleWhileRevalidate};
inline std::string to_string(Strategy s) {
    static const std::vector<std::string> names = {"none", "singleflight", "xfetch", "swr"};
    return names[static_cast<std::size_t>(s)];
}

/// The traffic and the cache of one simulation. Times are in seconds.
struct Scenario {
    double rate = 2000;  ///< requests per second (lambda)
    double ttl = 5;
    double compute = 0.2;  ///< how long one backend query takes (delta)
    double duration = 30;
    i64 n_keys = 1;
    double alpha = 1;          ///< Zipf skew of the keys
    double jitter = 0;         ///< each TTL is multiplied by a uniform factor in [1 - jitter, 1 + jitter]
    double beta = 1;           ///< xfetch: above 1 refreshes earlier, below 1 later
    double stale_window = 30;  ///< swr: how long after its TTL a value may still be served
    /// true: every key is in the cache at t = 0, all written at the same instant (an avalanche waiting
    /// to happen); false: the cache starts cold.
    bool preload = true;
    i64 seed = 0;
};

enum class Reason { Miss, Early, Background };

struct StampedeResult {
    struct Call {
        double start;
        i64 key;
        Reason reason;
    };
    std::vector<Call> calls;    ///< every backend query
    std::vector<double> waits;  ///< per request: seconds the client waited (0 for a hit)
    i64 refreshes = 0;          ///< completed backend queries, each (re)filled the cache
    i64 episodes = 0;           ///< refresh episodes: calls started while none was in flight for that key
    i64 stale_served = 0;
    std::vector<double> early_leads;  ///< xfetch: seconds before expiry of each episode's first call
    int max_in_flight_per_key = 0;

    i64 clients_blocked() const {
        return std::count_if(waits.begin(), waits.end(), [](double w) { return w > 0; });
    }
    double calls_per_episode() const {
        return static_cast<double>(calls.size()) / static_cast<double>(std::max<i64>(1, episodes));
    }
    /// Backend queries started in each interval of `width` seconds.
    std::vector<i64> calls_per_bucket(double width, double duration) const {
        std::vector<i64> counts(static_cast<std::size_t>(std::ceil(duration / width)), 0);
        for (const Call& c : calls)
            if (const auto i = static_cast<std::size_t>(c.start / width); i < counts.size()) ++counts[i];
        return counts;
    }
};

/// Arrival times of independent requests: the gaps between them are exponential with mean 1 / rate.
inline std::vector<double> poisson_arrivals(double rate, double duration, Random& rng) {
    std::vector<double> times;
    for (double t = rng.expovariate(rate); t < duration; t += rng.expovariate(rate)) times.push_back(t);
    return times;
}

/// Replay Poisson requests, with Zipf keys, against a TTL cache in front of a slow backend.
inline StampedeResult simulate(Strategy strategy, const Scenario& s) {
    struct KeyState {
        double expiry = -INFINITY;       // of the cached value; -infinity: nothing is cached
        double hard_expiry = -INFINITY;  // swr: from here on the value may not even be served stale
        double delta = 0;                // how long the cached value took to compute
        int in_flight = 0;               // backend queries running for this key
        std::optional<double> shared;    // singleflight, swr: when the one query that others join is done
    };
    // Separate generators, so that a strategy that draws more numbers still sees the same traffic.
    Random rng(s.seed), ttl_rng(s.seed + 1), key_rng(s.seed + 2);
    const ZipfSampler popularity(s.n_keys, s.alpha);
    std::vector<KeyState> keys(static_cast<std::size_t>(s.n_keys));
    StampedeResult result;

    const auto store = [&](KeyState& k, double now) {
        const double factor = s.jitter > 0 ? 1.0 + s.jitter * (2.0 * ttl_rng.random() - 1.0) : 1.0;
        k.expiry = now + s.ttl * factor;
        k.hard_expiry = k.expiry + s.stale_window;
        k.delta = s.compute;
    };
    if (s.preload)
        for (KeyState& k : keys) store(k, 0.0);

    using Completion = std::tuple<double, i64, i64>;  // (time, sequence number, key), earliest first
    std::priority_queue<Completion, std::vector<Completion>, std::greater<>> running;

    /// Query the backend for `key`; returns when the answer is there.
    const auto start_call = [&](i64 key, double now, Reason reason) {
        KeyState& k = keys[key];
        if (k.in_flight == 0) {
            ++result.episodes;
            if (reason == Reason::Early) result.early_leads.push_back(k.expiry - now);
        }
        const double done = now + s.compute;
        running.push({done, static_cast<i64>(result.calls.size()), key});
        result.calls.push_back({now, key, reason});
        result.max_in_flight_per_key = std::max(result.max_in_flight_per_key, ++k.in_flight);
        if (strategy == Strategy::Singleflight || strategy == Strategy::StaleWhileRevalidate) k.shared = done;
        return done;
    };

    for (const double now : poisson_arrivals(s.rate, s.duration, rng)) {
        while (!running.empty() && std::get<0>(running.top()) <= now) {
            const auto [done, sequence, key] = running.top();
            running.pop();
            KeyState& k = keys[key];
            store(k, done);
            ++result.refreshes;
            --k.in_flight;
            if (k.shared == done) k.shared.reset();
        }
        const i64 key = popularity.draw(key_rng);
        KeyState& k = keys[key];
        const bool fresh = now < k.expiry;
        double answered = now;  // a client that finds a usable value does not wait
        switch (strategy) {
            case Strategy::None:
                if (!fresh) answered = start_call(key, now, Reason::Miss);
                break;
            case Strategy::Singleflight:
                if (!fresh) answered = k.shared ? *k.shared : start_call(key, now, Reason::Miss);
                break;
            case Strategy::XFetch: {
                // With d = delta * beta and u uniform in (0, 1]: -d * ln(u) >= gap means u <= exp(-gap / d),
                // and a uniform number is that small with exactly this probability.
                const double gap = k.expiry - now;
                if (!fresh) answered = start_call(key, now, Reason::Miss);
                else if (-k.delta * s.beta * std::log(1.0 - rng.random()) >= gap)
                    answered = start_call(key, now, Reason::Early);  // refresh before expiry
                break;
            }
            case Strategy::StaleWhileRevalidate:
                if (fresh) break;
                if (now < k.hard_expiry) {
                    ++result.stale_served;
                    if (!k.shared) start_call(key, now, Reason::Background);
                } else {
                    answered = k.shared ? *k.shared : start_call(key, now, Reason::Miss);
                }
                break;
        }
        result.waits.push_back(answered - now);
    }
    return result;
}

/// The first miss plus every Poisson arrival during the recompute window.
inline double expected_none_calls_per_expiry(double rate, double compute) { return 1.0 + rate * compute; }

struct XFetchTheory {
    double lead;   ///< mean time before expiry at which the first early recompute starts
    double calls;  ///< mean backend calls per refresh
};
/// XFetch from probability theory. Write d = delta * beta.
///
/// Lead: a request at gap g triggers with probability exp(-g / d), so triggers form a Poisson process of
/// intensity rate * exp(-g / d). The mean number of triggers earlier than gap g is the area under it,
/// rate * d * exp(-g / d), so P(none before gap g) = exp(-rate * d * exp(-g / d)): the gap G of the first
/// trigger has a Gumbel distribution, whose mean is E[G] = d (ln(rate * d) + 0.5772).
///
/// Calls: requests that arrive while the first one recomputes (gaps G - delta to G) can trigger too. The
/// area there is X (e^(1/beta) - 1) with X = rate * d * exp(-G / d), and X averages 1. So there are
/// e^(1/beta) - 1 extra calls on average, e^(1/beta) in total.
inline XFetchTheory expected_xfetch(double rate, double compute, double beta) {
    const double euler_gamma = 0.5772156649, d = compute * beta;
    return {d * (std::log(rate * d) + euler_gamma), std::exp(1.0 / beta)};
}

inline std::string summarize(Strategy strategy, const StampedeResult& r) {
    std::vector<double> waits = r.waits;
    std::sort(waits.begin(), waits.end());
    const double p99 = waits.empty() ? 0.0 : waits[99 * (waits.size() - 1) / 100];
    return f(
        "  {:13} backend calls {:6,d}  episodes {:4d}  calls/episode {:6.1f}  "
        "clients blocked {:6,d}  p99 wait {:6.1f} ms  stale served {:5,d}",
        to_string(strategy), r.calls.size(), r.episodes, r.calls_per_episode(), r.clients_blocked(), p99 * 1000,
        r.stale_served);
}

}  // namespace caching
