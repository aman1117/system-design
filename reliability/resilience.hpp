#pragma once
/// @file
/// Resilience patterns from scratch: timeouts, retries with backoff and jitter, retry budgets,
/// circuit breakers, bulkheads, client-side adaptive throttling and hedged requests.
///
/// Each pattern is a small class or function plus a deterministic simulation that measures what it
/// buys you and what it costs:
///
///   timeout_from_latencies   set a timeout from the latency distribution, not from a guess
///   Deadline                 an absolute deadline that shrinks as it is passed down a call chain
///   backoff                  none / exponential / full / equal / decorrelated jitter (AWS)
///   simulate_contention      N clients hit a server with fixed capacity at the same instant and
///                            retry; shows the retry waves that jitter breaks up
///   RetryBudget              retries allowed only up to `ratio` x first attempts (Finagle-style)
///   stack_amplification      a call stack where every layer retries: k^depth without budgets,
///                            about (1 + ratio)^depth with them
///   retry_math               success probability and load multiplier of k attempts (closed form)
///   CircuitBreaker           closed -> open -> half-open state machine over a rolling window
///   simulate_breaker         a dependency that dies for 30 s: calls sent, latency, state over time
///   Bulkhead                 a counting semaphore per dependency
///   simulate_bulkhead        one slow dependency exhausts a shared thread pool unless isolated
///   AdaptiveThrottle         Google SRE client-side throttling: p = max(0, (req - K*acc)/(req + 1))
///   simulate_hedging         send a backup request after the p95: tail latency vs extra load
///
/// resilience.cpp runs them all and prints what they measured: ./run reliability/resilience

#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "reliability/rate_limiters.hpp"  // poisson_trace

namespace reliability {

using namespace lab;

/// The event queue of a simulation: the smallest (= earliest) element comes out first.
template <class T> using MinHeap = std::priority_queue<T, std::vector<T>, std::greater<T>>;

template <class T> T pop_min(MinHeap<T>& heap) {
    T first = heap.top();
    heap.pop();
    return first;
}

// ---------------------------------------------------------------- timeouts and deadlines

/// Nearest-rank percentile, p in [0, 100]: the smallest value that at least p% of the values do not
/// exceed. Always a value that occurred (lab::percentile interpolates between two of them).
inline double percentile(std::vector<double> values, double p) {
    std::sort(values.begin(), values.end());
    const auto n = std::ssize(values);
    const auto rank = static_cast<std::ptrdiff_t>(std::ceil(p / 100 * static_cast<double>(n)));
    return values[static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(rank - 1, 0, n - 1))];
}

/// A timeout that fires on roughly (100 - p)% of healthy calls: the p-th percentile with some
/// headroom. Too low and you retry healthy-but-slow calls; too high and threads wait forever.
inline double timeout_from_latencies(const std::vector<double>& latencies, double p = 99.9, double headroom = 1.5) {
    return percentile(latencies, p) * headroom;
}

/// An absolute point in time, not a per-hop duration: each hop gets what is left.
struct Deadline {
    double expires_at = 0;

    double remaining(double now) const { return std::max(0.0, expires_at - now); }
    bool expired(double now) const { return now >= expires_at; }
    /// Deadline for a downstream call, keeping `reserve` seconds to handle the reply.
    Deadline child(double now, double reserve = 0.0) const { return {std::max(now, expires_at - reserve)}; }
};

// ---------------------------------------------------------------- backoff and jitter

inline const std::vector<std::string> BACKOFFS = {"none", "exponential", "full", "equal", "decorrelated"};

/// Seconds to wait before retry number `attempt` (1, 2, ...). With exp = min(cap, base * 2^attempt):
/// "none" waits `base`; "exponential" waits exp; "full" draws uniformly from [0, exp]; "equal" waits
/// half of exp and draws the other half; "decorrelated" draws from [base, 3 * prev], at most `cap`,
/// where `prev` is this client's previous wait (0 = it has none yet: use base). Each kind of jitter
/// draws exactly one random number; an unknown kind throws. The formulas are from the AWS Architecture
/// blog, "Exponential Backoff And Jitter" (Marc Brooker, 2015). Graded by reliability_check.cpp
/// section 8 (README section 3).
inline double backoff(const std::string& kind, int attempt, double base, double cap, Random& rng, double prev = 0) {
    const double exp = std::min(cap, base * std::pow(2.0, attempt));
    if (kind == "none") return base;
    if (kind == "exponential") return exp;
    if (kind == "full") return rng.uniform(0, exp);
    if (kind == "equal") return exp / 2 + rng.uniform(0, exp / 2);
    if (kind == "decorrelated") return std::min(cap, rng.uniform(base, (prev > 0 ? prev : base) * 3));
    throw std::invalid_argument("unknown backoff " + kind);
}

struct ContentionOptions {
    int clients = 100;
    int capacity = 5;                ///< requests the server completes per slot
    double slot = 0.01;              ///< seconds
    double base = 0.01, cap = 10.0;  ///< of the backoff, in seconds
    u64 seed = 0;
    int max_attempts = 60;
};
struct Contention {
    int calls = 0;                ///< total attempts of all clients
    double done_at = 0;           ///< when the last client succeeded
    int failed = 0;               ///< clients that gave up
    std::map<i64, int> arrivals;  ///< attempts per slot
    int peak_retry = 0;           ///< max attempts in one slot from the fourth on: are the retries still in step?
};

/// All clients send at t = 0 (say, right after a brief outage). The server completes at most
/// `capacity` requests per slot and instantly rejects the rest; each rejected client sleeps
/// backoff(kind, ...) and tries again.
inline Contention simulate_contention(const std::string& kind, const ContentionOptions& o = {}) {
    struct Attempt {
        double t;
        int client, number;
        double waited;  // the delay before this attempt
        auto operator<=>(const Attempt&) const = default;
    };
    Random rng(o.seed);
    MinHeap<Attempt> events;
    for (int c = 0; c < o.clients; ++c) events.push({0.0, c, 0, 0.0});
    std::map<i64, int> used;  // requests completed per slot
    Contention r;
    while (!events.empty()) {
        const auto [t, client, number, waited] = pop_min(events);
        const auto slot = static_cast<i64>(t / o.slot + 1e-9);
        ++r.calls;
        ++r.arrivals[slot];
        if (used[slot] < o.capacity) {
            ++used[slot];
            r.done_at = std::max(r.done_at, t);
        } else if (number + 1 >= o.max_attempts) {
            ++r.failed;
        } else {
            const double wait = backoff(kind, number + 1, o.base, o.cap, rng, waited);
            events.push({t + wait, client, number + 1, wait});
        }
    }
    for (const auto& [slot, n] : r.arrivals)
        if (slot >= 3) r.peak_retry = std::max(r.peak_retry, n);
    return r;
}

// ---------------------------------------------------------------- retry budgets and amplification

/// Every first attempt deposits `ratio` tokens; every retry withdraws one. So over any period
/// retries <= initial + ratio * first_attempts: apart from the `initial` tokens, the load is at most
/// (1 + ratio) times the first attempts.
class RetryBudget {
  public:
    explicit RetryBudget(double ratio = 0.1, double initial = 10.0, double max_tokens = 100.0)
        : ratio(ratio), max_tokens(max_tokens), tokens(initial) {}

    void record_request() {
        ++first_attempts;
        tokens = std::min(max_tokens, tokens + ratio);
    }
    bool can_retry() {
        if (tokens < 1) return false;
        tokens -= 1;
        ++retries;
        return true;
    }

    double ratio, max_tokens, tokens;
    int first_attempts = 0, retries = 0;
};

struct RetryMath {
    double success;  ///< P(at least one of the attempts succeeds)
    double load;     ///< expected number of attempts per request
};
/// Independent failures with probability p: P(success within k attempts) = 1 - p^k, and the
/// expected number of attempts is 1 + p + ... + p^(k-1) = (1 - p^k)/(1 - p), or k when p = 1.
inline RetryMath retry_math(double p_fail, int attempts) {
    const double all_fail = std::pow(p_fail, attempts);
    return {1 - all_fail, p_fail == 1 ? attempts : (1 - all_fail) / (1 - p_fail)};
}

struct StackOptions {
    double p_fail = 1.0;                ///< of a call that reaches the deepest layer
    std::optional<double> budget = {};  ///< give every layer its own RetryBudget with this ratio
    int requests = 1000;                ///< of users, arriving at layer 0
    u64 seed = 0;
    bool edge_only = false;  ///< only layer 0 retries
};
/// A chain of `depth` services (layer 0 = the edge) where each layer makes up to `attempts` tries on
/// the layer below. Returns the calls that reached the deepest layer per user request.
inline double stack_amplification(int depth, int attempts, const StackOptions& o = {}) {
    Random rng(o.seed);
    std::vector<std::optional<RetryBudget>> budgets(static_cast<std::size_t>(depth));
    if (o.budget)
        for (auto& b : budgets) b.emplace(*o.budget);
    int bottom = 0;
    const std::function<bool(int)> call = [&](int layer) {
        if (layer == depth) {
            ++bottom;
            return rng.random() >= o.p_fail;
        }
        std::optional<RetryBudget>& budget = budgets[layer];
        if (budget) budget->record_request();
        const int tries = layer == 0 || !o.edge_only ? attempts : 1;
        for (int i = 0; i < tries; ++i) {
            if (i > 0 && budget && !budget->can_retry()) return false;
            if (call(layer + 1)) return true;
        }
        return false;
    };
    for (int i = 0; i < o.requests; ++i) call(0);
    return static_cast<double>(bottom) / o.requests;
}

// ---------------------------------------------------------------- circuit breaker

enum class BreakerState { Closed, Open, HalfOpen };
inline std::string state_name(BreakerState s) {
    return s == BreakerState::Closed ? "closed" : s == BreakerState::Open ? "open" : "half_open";
}

struct BreakerOptions {
    int window = 20, min_calls = 10;
    double failure_rate = 0.5;
    double open_for = 5.0;  ///< seconds
    int probes = 3;
};

/// Closed: calls flow and outcomes go into a rolling window of the last `window` calls; when at
/// least `min_calls` are recorded and the failure rate >= `failure_rate`, trip to open.
/// Open: fail fast without calling for `open_for` seconds, then go half-open.
/// Half-open: let `probes` calls through; all succeed -> closed, any fails -> open again.
class CircuitBreaker {
  public:
    using enum BreakerState;
    struct Transition {
        double t;
        BreakerState from, to;
        bool operator==(const Transition&) const = default;
    };

    explicit CircuitBreaker(const BreakerOptions& options = {}) : o(options) {}

    /// May a call go out at time `now`?
    bool allow(double now) {
        if (state == Open && now >= opened_at + o.open_for) move(now, HalfOpen);
        if (state == Open) return false;  // fail fast: no call, no thread, no load
        if (state == HalfOpen) {
            if (probes_sent >= o.probes) return false;
            ++probes_sent;  // let a few probes through
        }
        return true;
    }

    /// Feed back the outcome of a call that allow() let through, at time `now`. Half-open: a failure
    /// re-opens at once (opened_at = now); `probes` successes close and clear the window. Closed:
    /// append to the rolling window (last `window` calls) and trip to open when n >= min_calls and
    /// failures / n >= failure_rate. Open: ignore (late replies). Every move is appended to
    /// `transitions`; graded by reliability_check.cpp section 11 (README section 4).
    void record(double now, bool success) {
        if (state == HalfOpen) {
            if (!success) move(now, Open);
            else if (++probes_ok >= o.probes) move(now, Closed);
        } else if (state == Closed) {
            outcomes.push_back(success);
            if (std::ssize(outcomes) > o.window) outcomes.pop_front();
            const auto n = static_cast<double>(outcomes.size());
            const auto failures = static_cast<double>(std::count(outcomes.begin(), outcomes.end(), false));
            if (n >= o.min_calls && failures / n >= o.failure_rate) move(now, Open);
        }
    }

    BreakerOptions o;
    BreakerState state = Closed;
    std::deque<bool> outcomes;  ///< of the last calls: true = success
    double opened_at = 0;
    int probes_sent = 0, probes_ok = 0;
    std::vector<Transition> transitions;

  private:
    void move(double now, BreakerState to) {
        transitions.push_back({now, state, to});
        state = to;
        if (to == Open) opened_at = now;
        if (to == HalfOpen) probes_sent = probes_ok = 0;
        if (to == Closed) outcomes.clear();
    }
};

struct OutageOptions {
    double duration = 90.0, rate = 50.0;          ///< seconds, calls per second
    double outage_from = 20.0, outage_to = 50.0;  ///< the dependency hangs in between
    double timeout = 1.0, healthy_latency = 0.02;
    u64 seed = 0;
};
/// One entry per second.
struct BreakerRun {
    std::vector<int> sent;        ///< calls that went out to the dependency
    std::vector<double> latency;  ///< mean latency the caller saw
    std::vector<double> busy;     ///< seconds that caller threads spent waiting
    std::vector<BreakerState> state;
    std::vector<CircuitBreaker::Transition> transitions;
};

/// A client calls a dependency at `rate` req/s. During the outage the dependency hangs, so every
/// call waits the full `timeout` and fails.
inline BreakerRun simulate_breaker(bool use_breaker, const OutageOptions& o = {}) {
    Random rng(o.seed);
    CircuitBreaker breaker;
    const auto n = static_cast<std::size_t>(o.duration);
    BreakerRun r;
    r.sent.resize(n), r.latency.resize(n), r.busy.resize(n), r.state.resize(n, BreakerState::Closed);
    std::vector<int> calls(n);
    MinHeap<std::pair<double, bool>> pending;  // calls in flight: (time of the outcome, success)
    for (double t = rng.expovariate(o.rate); t < o.duration; t += rng.expovariate(o.rate)) {
        while (!pending.empty() && pending.top().first <= t) {
            const auto [done, ok] = pop_min(pending);
            breaker.record(done, ok);
        }
        const auto sec = static_cast<std::size_t>(t);
        double latency = 0.0;  // of a call that the breaker refuses
        if (!use_breaker || breaker.allow(t)) {
            const bool sick = o.outage_from <= t && t < o.outage_to;
            latency = sick ? o.timeout : o.healthy_latency * rng.uniform(0.5, 1.5);
            ++r.sent[sec];
            if (use_breaker) pending.push({t + latency, !sick});
        }
        ++calls[sec];
        r.busy[sec] += latency;
        r.state[sec] = breaker.state;
    }
    for (std::size_t i = 0; i < n; ++i) r.latency[i] = calls[i] ? r.busy[i] / calls[i] : 0.0;
    r.transitions = breaker.transitions;
    return r;
}

// ---------------------------------------------------------------- bulkheads

/// A counting semaphore: at most `limit` concurrent calls to one dependency.
class Bulkhead {
  public:
    explicit Bulkhead(int limit) : limit(limit) {}

    bool try_acquire() {
        if (in_use >= limit) return false;
        ++in_use;
        return true;
    }
    void release() { --in_use; }

    int limit, in_use = 0;
};

struct EndpointSuccess {
    double A = 0, B = 0;  ///< success rate of each endpoint
};
/// A server with a pool of `threads` serves two endpoints. Endpoint A calls a healthy dependency
/// (200 req/s, 20 ms); endpoint B calls a sick one (20 req/s, hangs until a 2.5 s timeout). A
/// request that finds no free thread (or no free bulkhead slot) is rejected.
inline EndpointSuccess simulate_bulkhead(std::optional<int> bulkhead_limit = {}, int threads = 40,
                                         double duration = 60.0, u64 seed = 0) {
    using Event = std::pair<double, char>;  // time, endpoint
    Random rng(seed);
    std::vector<Event> arrivals;
    for (const double t : poisson_trace(200.0, duration, rng)) arrivals.push_back({t, 'A'});
    for (const double t : poisson_trace(20.0, duration, rng)) arrivals.push_back({t, 'B'});
    std::sort(arrivals.begin(), arrivals.end());

    std::optional<Bulkhead> bulkhead;
    if (bulkhead_limit) bulkhead.emplace(*bulkhead_limit);
    int free_threads = threads;
    MinHeap<Event> releases;
    int total_a = 0, ok_a = 0;
    for (const auto& [t, endpoint] : arrivals) {
        while (!releases.empty() && releases.top().first <= t) {
            const char done = pop_min(releases).second;
            ++free_threads;
            if (done == 'B' && bulkhead) bulkhead->release();
        }
        if (endpoint == 'A') ++total_a;
        if (free_threads == 0) continue;
        if (endpoint == 'B' && bulkhead && !bulkhead->try_acquire()) continue;
        --free_threads;
        releases.push({t + (endpoint == 'A' ? 0.02 : 2.5), endpoint});
        if (endpoint == 'A') ++ok_a;
    }
    return {static_cast<double>(ok_a) / total_a, 0.0};  // every call of B times out
}

// ---------------------------------------------------------------- client-side adaptive throttling

/// Google SRE book, "Handling Overload". Each client tracks, over a sliding window, `requests`
/// (everything the application tried, including requests this throttle rejected locally) and
/// `accepts` (requests the backend accepted). It rejects locally with probability
/// max(0, (requests - K*accepts)/(requests + 1)). In steady state the backend sees about K times the
/// traffic it can accept.
class AdaptiveThrottle {
  public:
    explicit AdaptiveThrottle(double k = 2.0, double window = 10.0) : k(k), window(window) {}

    double reject_probability(double now) {
        trim(now);
        const auto n = static_cast<double>(requests.size()), a = static_cast<double>(accepts.size());
        return std::max(0.0, (n - k * a) / (n + 1));
    }
    bool should_send(double now, Random& rng) {
        const double p = reject_probability(now);
        requests.push_back(now);
        return rng.random() >= p;
    }
    void record_accept(double now) { accepts.push_back(now); }

    double k, window;
    std::deque<double> requests, accepts;  ///< timestamps

  private:
    void trim(double now) {
        for (std::deque<double>* q : {&requests, &accepts})
            while (!q->empty() && q->front() <= now - window) q->pop_front();
    }
};

struct ThrottleRun {
    double received = 0, accepted = 0;  ///< by the backend, per second, over the second half of the run
};
/// A client wants `demand` req/s; the backend accepts at most `capacity` req/s (fixed 1-s windows)
/// and rejects the rest (cheaply, but not free). Without `k` the client does not throttle.
inline ThrottleRun simulate_throttle(std::optional<double> k = {}, double demand = 400.0, double capacity = 100.0,
                                     double duration = 60.0, u64 seed = 0) {
    Random rng(seed);
    std::optional<AdaptiveThrottle> throttle;
    if (k) throttle.emplace(*k);
    std::map<int, int> accepted_in;  // per second
    const double half = duration / 2;
    ThrottleRun r;
    for (const double t : poisson_trace(demand, duration, rng)) {
        if (throttle && !throttle->should_send(t, rng)) continue;
        int& accepted = accepted_in[static_cast<int>(t)];
        const bool ok = accepted < capacity;
        if (ok) {
            ++accepted;
            if (throttle) throttle->record_accept(t);
        }
        if (t >= half) r.received += 1, r.accepted += ok;
    }
    return {r.received / half, r.accepted / half};
}

// ---------------------------------------------------------------- hedged requests

/// A latency distribution with a long tail: usually ~10 ms, 2% of the time a 100-500 ms hiccup (GC
/// pause, cache miss, noisy neighbour). In seconds.
inline double service_latency(Random& rng) {
    if (rng.random() < 0.02) return rng.uniform(0.1, 0.5);
    return rng.lognormvariate(std::log(0.010), 0.3);
}

struct HedgingRun {
    std::vector<double> latencies;
    double extra_load = 0;  ///< second copies sent per request
};
/// "The Tail at Scale" (Dean and Barroso, 2013): send the request; if no reply after `hedge_after`
/// seconds, send a second copy to another replica and take whichever answers first.
inline HedgingRun simulate_hedging(std::optional<double> hedge_after = {}, int n = 20000, u64 seed = 0) {
    Random rng(seed);
    HedgingRun r;
    int hedges = 0;
    for (int i = 0; i < n; ++i) {
        double latency = service_latency(rng);
        if (hedge_after && latency > *hedge_after) {
            ++hedges;
            latency = std::min(latency, *hedge_after + service_latency(rng));
        }
        r.latencies.push_back(latency);
    }
    r.extra_load = static_cast<double>(hedges) / n;
    return r;
}

}  // namespace reliability
