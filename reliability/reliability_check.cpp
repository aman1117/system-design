/// Correctness checks for everything in reliability/: each limiter against a brute-force window
/// count or a closed-form invariant, each resilience pattern against its promise, and the metastable
/// and shuffle-sharding simulations against their formulas, over seeded random trials.
///
///   1. token bucket == leaky bucket (meter) == GCRA, decision for decision, in exact arithmetic
///   2. token bucket invariant: any interval of length d admits <= burst + rate * d (all pairs)
///   3. sliding log == brute-force reference; never more than N in any window
///   4. fixed window: <= N per aligned window, but 2N in a sliding window (negative control)
///   5. sliding window counter: within its documented bound N + prev * f; small error vs exact on
///      bursty traffic, but ~2N on an adversarial ramp
///   6. leaky bucket queue: output spaced >= 1/rate, queue <= capacity, delay <= capacity/rate
///   7. distributed limiting: central is exact; local sync overshoots more as sync slows
///   8. backoff formulas stay in range; jitter de-synchronises retries (no jitter = control)
///   9. retry budgets cap amplification: k^depth without; with, 1 + ratio per layer + initial tokens
///  10. retry math: 1 - p^k and (1 - p^k)/(1 - p) vs Monte Carlo
///  11. circuit breaker: exact transitions on a scripted sequence; calls saved in an outage
///  12. bulkhead and adaptive throttling (Google SRE: backend sees ~K x accepted)
///  13. hedged requests: hedging at the p95 costs ~5% extra load and cuts the p99
///  14. metastable failure: stuck without mitigation, recovers with each mitigation; a call never
///      makes more than 4 attempts
///  15. shuffle sharding: overlap distribution == hypergeometric; blast radius == formulas
///  16. graceful shutdown: refusals == rate x propagation delay; lame duck fails nothing; abrupt
///      kill, a too-short preStop and a too-short grace period FAIL
///  17. fair queueing: DRR's service gap <= quantum + 2 max cost (brute force over intervals);
///      max-min fair against a flooder; weights respected; a shared FIFO starves (control)
///
///     ./run reliability/reliability_check
#include <compare>
#include <numeric>

#include "common/check.hpp"
#include "common/text.hpp"
#include "reliability/draining.hpp"
#include "reliability/fair_queue.hpp"
#include "reliability/metastable.hpp"
#include "reliability/rate_limiters.hpp"
#include "reliability/resilience.hpp"
#include "reliability/shuffle_sharding.hpp"

using namespace reliability;

// ---------------------------------------------------------------- helpers

/// An exact rational number. With it, two limiters that disagree cannot blame rounding.
struct Fraction {
    i64 num = 0, den = 1;  // in lowest terms, den > 0

    Fraction(i64 n = 0, i64 d = 1) {  // NOLINT: whole numbers convert implicitly on purpose
        const i64 g = std::gcd(n, d) * (d < 0 ? -1 : 1);
        num = n / g, den = d / g;
    }
    friend Fraction operator+(Fraction a, Fraction b) { return {a.num * b.den + b.num * a.den, a.den * b.den}; }
    friend Fraction operator-(Fraction a, Fraction b) { return {a.num * b.den - b.num * a.den, a.den * b.den}; }
    friend Fraction operator*(Fraction a, Fraction b) { return {a.num * b.num, a.den * b.den}; }
    friend Fraction operator/(Fraction a, Fraction b) { return {a.num * b.den, a.den * b.num}; }
    Fraction& operator+=(Fraction b) { return *this = *this + b; }
    Fraction& operator-=(Fraction b) { return *this = *this - b; }
    friend bool operator==(Fraction a, Fraction b) = default;
    friend auto operator<=>(Fraction a, Fraction b) { return a.num * b.den <=> b.num * a.den; }
};

/// Sorted arrival times with bursts and gaps, in whole milliseconds.
std::vector<i64> random_ms(Random& rng) {
    const std::vector<i64> gaps = {0, 0, 1, 1, 2, 5, 20, 80, 300};
    std::vector<i64> times;
    i64 t = 0;
    for (int i = 0; i < 300; ++i) times.push_back(t += rng.choice(gaps));
    return times;
}
/// The same in seconds.
std::vector<double> random_trace(Random& rng) {
    std::vector<double> times;
    for (const i64 ms : random_ms(rng)) times.push_back(static_cast<double>(ms) / 1000);
    return times;
}

/// Window lengths for the random trials, in seconds.
const std::vector<double> WINDOWS = {0.05, 0.1, 0.5};
/// Entries of `times` in the window (t - W, t].
int count_window(const std::vector<double>& times, double t, double window) {
    return static_cast<int>(
        std::count_if(times.begin(), times.end(), [&](double u) { return t - window < u && u <= t; }));
}

// ---------------------------------------------------------------- rate limiters

void check_token_family(Checks& checks) {
    checks.section("1. Token bucket == leaky bucket (meter) == GCRA (exact arithmetic with Fractions)");
    Random rng(1);
    int same = 0, total = 0;
    for (int trial = 0; trial < 40; ++trial) {
        const i64 p = rng.randint(1, 50), q = rng.randint(1, 5);
        const Fraction rate(p, q), burst(rng.randint(1, 10));
        TokenBucket<Fraction> bucket(rate, burst);
        LeakyBucketMeter<Fraction> meter(rate, burst);
        GCRA<Fraction> gcra(rate, burst);
        for (const i64 ms : random_ms(rng)) {
            const Fraction t(ms, 1000);
            const bool a = bucket.allow(t), b = meter.allow(t), c = gcra.allow(t);
            same += a == b && b == c;
            ++total;
        }
    }
    checks.report("identical decisions on 40 random traces", same == total,
                  f("{:,}/{:,} decisions agree", same, total));
}

void check_token_invariant(Checks& checks) {
    checks.section("2. Token bucket invariant: admitted in [t_i, t_j] <= burst + rate * (t_j - t_i)");
    Random rng(2);
    double worst = 0;
    bool ok = true;
    for (int trial = 0; trial < 30; ++trial) {
        const double rate = rng.uniform(5, 100), burst = static_cast<double>(rng.randint(1, 20));
        const std::vector<double> admitted = run(TokenBucket<>(rate, burst), random_trace(rng));
        for (std::size_t i = 0; i < admitted.size(); ++i)
            for (std::size_t j = i; j < admitted.size(); ++j) {
                const auto n = static_cast<double>(j - i + 1);
                const double bound = burst + rate * (admitted[j] - admitted[i]);
                worst = std::max(worst, n / bound);
                ok &= n <= bound + 1e-9;
            }
    }
    checks.report("holds for every pair of admitted requests, 30 traces", ok,
                  f("tightest interval uses {:.3f} of the bound", worst));
    Random poisson(3);
    const int m = max_in_window(run(TokenBucket<>(100, 100), poisson_trace(200, 30.0, poisson)), 1.0);
    checks.report("so a sliding 1-s window can see up to burst + rate*1 = 2N", 100 < m && m <= 200,
                  f("limit 100/s, burst 100: max {} in one second", m));
}

void check_sliding_log(Checks& checks) {
    checks.section("3. Sliding log: exact");
    Random rng(4);
    bool same = true, bounded = true;
    for (int trial = 0; trial < 30; ++trial) {
        const int n = static_cast<int>(rng.randint(1, 15));
        const double w = rng.choice(WINDOWS);
        const std::vector<double> trace = random_trace(rng);
        const std::vector<double> got = run(SlidingLog(n, w), trace);
        std::vector<double> reference;
        for (const double t : trace)
            if (count_window(reference, t, w) < n) reference.push_back(t);
        same &= got == reference;
        int most = 0;
        for (const double t : got) most = std::max(most, count_window(got, t, w));
        bounded &= most <= n && max_in_window(got, w) == most;
    }
    checks.report("decisions == brute-force reference; never more than N in any window", same && bounded,
                  "30 traces; two-pointer window count == brute force");
}

void check_fixed_window(Checks& checks) {
    checks.section("4. Fixed window: per-window limit holds, sliding windows see 2N");
    Random rng(5);
    bool ok = true;
    for (int trial = 0; trial < 30; ++trial) {
        const int n = static_cast<int>(rng.randint(1, 15));
        const double w = rng.choice(WINDOWS);
        std::map<i64, int> per_window;
        for (const double t : run(FixedWindow(n, w), random_trace(rng))) ok &= ++per_window[window_of(t, w)] <= n;
    }
    checks.report("<= N in every aligned window, 30 traces", ok);
    const int m = max_in_window(run(FixedWindow(100, 1.0), boundary_attack(100, 1.0)), 1.0);
    checks.report("negative control: boundary attack admits 2N within 2 ms", m == 200,
                  f("limit 100, max {} in a sliding 1-s window", m));
}

struct CounterAudit {
    std::vector<double> admitted;
    bool within_bound = true;  ///< count in (t - W, t] <= N + prev * f at every admission
    double worst = 0;          ///< largest such count, as a multiple of N
};
CounterAudit audit_sliding_counter(int n, double w, const std::vector<double>& trace) {
    SlidingWindowCounter counter(n, w);
    CounterAudit a;
    for (const double t : trace) {
        if (!counter.allow(t)) continue;
        a.admitted.push_back(t);
        const double fraction = (t - window_of(t, w) * w) / w;
        const int count = count_window(a.admitted, t, w);
        a.within_bound &= count <= n + counter.prev * fraction + 1e-9;
        a.worst = std::max(a.worst, static_cast<double>(count) / n);
    }
    return a;
}
void check_sliding_counter(Checks& checks) {
    checks.section("5. Sliding window counter: bounded error");
    Random rng(6);
    bool ok = true;
    double worst = 0;
    for (int trial = 0; trial < 30; ++trial) {
        const int n = static_cast<int>(rng.randint(2, 20));
        const double w = rng.choice(WINDOWS);
        const CounterAudit a = audit_sliding_counter(n, w, random_trace(rng));
        ok &= a.within_bound;
        worst = std::max(worst, a.worst);
    }
    checks.report("every admitted request: count in (t-W, t] <= N + prev * f", ok, f("worst window {:.2f} x N", worst));
    const int boundary = max_in_window(run(SlidingWindowCounter(100, 1.0), boundary_attack(100, 1.0)), 1.0);
    checks.report("boundary attack: holds the line where fixed window doubled", boundary <= 100, f("max {}", boundary));

    Random burst_rng(1);
    const std::vector<double> trace = bursty_trace(60, 30.0, burst_rng);
    const std::vector<double> exact = run(SlidingLog(100, 1.0), trace),
                              got = run(SlidingWindowCounter(100, 1.0), trace);
    std::vector<double> differ;  // admitted by exactly one of the two
    std::set_symmetric_difference(exact.begin(), exact.end(), got.begin(), got.end(), std::back_inserter(differ));
    const double wrong = static_cast<double>(differ.size()) / static_cast<double>(trace.size());
    checks.report("bursty trace: decisions differ from exact log on < 5% of requests", wrong < 0.05,
                  f("{:.2f}% of {:,}", wrong * 100, trace.size()));

    const CounterAudit ramp = audit_sliding_counter(100, 1.0, ramp_attack(100, 1.0));
    const int m = max_in_window(ramp.admitted, 1.0);
    checks.report("ramp attack: within N + prev * f, but that bound is ~2N, not 'small'",
                  ramp.within_bound && 150 < m && m <= 200, f("max {} in a 1-s window = {:.2f} x N", m, m / 100.0));
}

void check_leaky_queue(Checks& checks) {
    checks.section("6. Leaky bucket as a queue (shaper)");
    Random rng(7);
    bool spaced = true, prompt = true;
    for (int trial = 0; trial < 30; ++trial) {
        const double rate = rng.uniform(5, 100);
        const int capacity = static_cast<int>(rng.randint(1, 20));
        LeakyBucketQueue queue(rate, capacity);
        std::optional<double> previous;
        for (const double t : random_trace(rng)) {
            const std::optional<double> leave = queue.offer(t);
            if (!leave) continue;
            prompt &= *leave - t <= capacity / rate + 1e-9;
            spaced &= !previous || *leave - *previous >= 1 / rate - 1e-9;
            previous = leave;
        }
    }
    checks.report("departures spaced >= 1/rate and queueing delay <= capacity / rate", spaced && prompt, "30 traces");
}

void check_distributed(Checks& checks) {
    checks.section("7. Distributed limiting: 10 nodes, limit 100 req/s, demand 300 req/s");
    const auto mean = [](const DistributedRun& r) {
        return std::accumulate(r.admitted.begin(), r.admitted.end(), 0.0) / static_cast<double>(r.admitted.size());
    };
    const DistributedRun central = simulate_distributed("central", 10, 100, 300, 30.0, Random(7));
    const int most = *std::max_element(central.admitted.begin(), central.admitted.end());
    checks.report("central counter is exact", most == 100, f("max {}/s, {:,} round trips", most, central.round_trips));
    std::vector<double> over;
    std::vector<std::string> detail;
    for (const double s : {0.01, 0.1, 0.5}) {
        over.push_back(mean(simulate_distributed("sync", 10, 100, 300, 30.0, Random(7), s)) / 100);
        detail.push_back(f("S={}: {:.2f}x", s, over.back()));
    }
    checks.report("local + sync overshoots more as the sync interval grows", over[0] < over[1] && over[1] < over[2],
                  join(detail, " / "));
    const double split = mean(simulate_distributed("split", 10, 100, 150, 30.0, Random(7), 0.1, 0.5));
    checks.report("static split under-admits when traffic is skewed", split < 85,
                  f("{:.1f}/s admitted of a 100/s limit", split));
}

// ---------------------------------------------------------------- retries

void check_backoff(Checks& checks) {
    checks.section("8. Backoff and jitter");
    Random rng(8);
    const auto within = [](double lo, double x, double hi) { return lo <= x && x <= hi; };
    bool ok = true;
    double prev = 0;
    for (int i = 1; i < 2000; ++i) {
        const int attempt = i % 12 + 1;
        const double exp = std::min(10.0, 0.01 * std::pow(2.0, attempt));
        ok &= within(0, backoff("full", attempt, 0.01, 10.0, rng), exp);
        ok &= within(exp / 2, backoff("equal", attempt, 0.01, 10.0, rng), exp);
        const double d = backoff("decorrelated", attempt, 0.01, 10.0, rng, prev);
        ok &= within(0.01, d, std::min(10.0, 3 * (prev > 0 ? prev : 0.01)));
        prev = d;
    }
    checks.report("full in [0, exp], equal in [exp/2, exp], decorrelated in [base, 3*prev]", ok);
    const Contention plain = simulate_contention("exponential"), full = simulate_contention("full");
    checks.report("control: exponential backoff without jitter keeps retries synchronised", plain.peak_retry >= 80,
                  f("peak {} retries in one 10-ms slot", plain.peak_retry));
    checks.report("full jitter cuts the peak and the total work",
                  full.peak_retry * 2 < plain.peak_retry && full.calls * 2 < plain.calls,
                  f("peak {} -> {}, calls {} -> {}, done {:.1f} s -> {:.2f} s", plain.peak_retry, full.peak_retry,
                    plain.calls, full.calls, plain.done_at, full.done_at));
}

void check_retry_budget(Checks& checks) {
    checks.section("9. Retry amplification and budgets (deepest layer always fails, 3 attempts)");
    bool exact = true;
    for (int depth = 1; depth < 6; ++depth)
        exact &= stack_amplification(depth, 3, {.requests = 50}) == std::lround(std::pow(3, depth));
    checks.report("no budget: load on the deepest layer == 3^depth", exact, "3^5 = 243x at depth 5");
    bool ok = true;
    std::vector<std::string> detail;
    for (const int depth : {1, 3, 5}) {
        const double got = stack_amplification(depth, 3, {.budget = 0.1});
        double bound = 1000;  // each layer adds 10% and at most its 10 initial tokens
        for (int layer = 0; layer < depth; ++layer) bound = bound * 1.1 + 10;
        ok &= got <= bound / 1000 + 1e-9;
        detail.push_back(f("depth {}: {:.3f}x <= {:.3f}x", depth, got, bound / 1000));
    }
    checks.report("10% budget: each layer forwards <= 1.1x + 10 initial tokens", ok, join(detail, ", "));
}

void check_retry_math(Checks& checks) {
    checks.section("10. Retries vs independent failures: closed form vs Monte Carlo");
    Random rng(10);
    bool ok = true;
    std::vector<std::string> detail;
    for (const auto& [p, k] : {std::pair(0.1, 3), std::pair(0.5, 2), std::pair(0.3, 4)}) {
        const int n = 40000;
        int succeeded = 0, calls = 0;
        for (int i = 0; i < n; ++i)
            for (int attempt = 0; attempt < k; ++attempt) {
                ++calls;
                if (rng.random() >= p) {
                    ++succeeded;
                    break;
                }
            }
        const double success = static_cast<double>(succeeded) / n, load = static_cast<double>(calls) / n;
        const RetryMath exact = retry_math(p, k);
        ok &= std::abs(success - exact.success) < 0.01 && std::abs(load - exact.load) < 0.02;
        detail.push_back(
            f("p={},k={}: {:.4f} vs {:.4f}, {:.3f}x vs {:.3f}x", p, k, success, exact.success, load, exact.load));
    }
    checks.report("success 1-p^k and load (1-p^k)/(1-p)", ok, join(detail, "; "));
}

// ---------------------------------------------------------------- breaker, bulkhead, throttle, hedge

void check_breaker(Checks& checks) {
    checks.section("11. Circuit breaker");
    CircuitBreaker cb({.window = 10, .min_calls = 5, .failure_rate = 0.5, .open_for = 5.0, .probes = 2});
    for (int t = 0; t < 10; ++t) {  // 5 successes, then failures
        cb.allow(t);
        cb.record(t, t < 5);
    }
    std::vector<bool> answers;
    const auto ask = [&](double t) { answers.push_back(cb.allow(t)); };
    for (const double t : {10.0, 13.9, 14.5, 14.6, 14.7}) ask(t);
    cb.record(14.8, false);
    ask(19.0), ask(20.0);
    cb.record(20.1, true);
    ask(20.2);
    cb.record(20.3, true);
    ask(20.4);
    using enum BreakerState;
    const std::vector<CircuitBreaker::Transition> expected = {{9, Closed, Open},
                                                              {14.5, Open, HalfOpen},
                                                              {14.8, HalfOpen, Open},
                                                              {20.0, Open, HalfOpen},
                                                              {20.3, HalfOpen, Closed}};
    std::vector<std::string> moves;
    for (const auto& [t, from, to] : cb.transitions) moves.push_back(f("{}@{}", state_name(to), t));
    checks.report("transitions on a scripted sequence", cb.transitions == expected, join(moves, " -> "));
    checks.report("allow() answers: fail fast while open, limited probes while half-open",
                  answers == std::vector<bool>{false, false, true, true, false, false, true, true, true},
                  repr(answers));

    const BreakerRun off = simulate_breaker(false), on = simulate_breaker(true);
    const auto outage = [](const auto& per_second) {
        return std::accumulate(per_second.begin() + 20, per_second.begin() + 50, 0.0);
    };
    checks.report("30-s outage: breaker stops hammering the dead dependency", outage(on.sent) * 10 < outage(off.sent),
                  f("{:,.0f} calls without, {:.0f} with; thread-seconds {:.0f} -> {:.0f}", outage(off.sent),
                    outage(on.sent), outage(off.busy), outage(on.busy)));
}

void check_isolation(Checks& checks) {
    checks.section("12. Bulkheads and adaptive throttling");
    const EndpointSuccess shared = simulate_bulkhead(), isolated = simulate_bulkhead(10);
    checks.report("negative control: without a bulkhead the sick dependency starves the healthy one", shared.A < 0.8,
                  f("healthy endpoint success {:.3f}", shared.A));
    checks.report("bulkhead of 10 threads for the sick dependency isolates it", isolated.A > 0.999,
                  f("healthy endpoint success {:.3f}", isolated.A));
    const ThrottleRun plain = simulate_throttle(), k2 = simulate_throttle(2.0);
    const double ratio = k2.received / k2.accepted;
    checks.report("adaptive throttling K=2: backend receives ~2x what it accepts", 1.8 < ratio && ratio < 2.2,
                  f("{:.0f}/s -> {:.0f}/s received, ratio {:.2f}", plain.received, k2.received, ratio));
}

void check_hedging(Checks& checks) {
    checks.section("13. Hedged requests");
    const std::vector<double> base = simulate_hedging().latencies;
    const HedgingRun hedged = simulate_hedging(percentile(base, 95));
    checks.report("hedging at the p95 sends ~5% extra requests", 0.045 < hedged.extra_load && hedged.extra_load < 0.055,
                  f("{:.1f}% extra", hedged.extra_load * 100));
    const double before = percentile(base, 99), after = percentile(hedged.latencies, 99);
    checks.report("and cuts the p99 by > 5x, p50 unchanged",
                  after * 5 < before && std::abs(percentile(hedged.latencies, 50) - percentile(base, 50)) < 1e-3,
                  f("p99 {:.0f} ms -> {:.1f} ms", before * 1000, after * 1000));
}

// ---------------------------------------------------------------- overload, sharding, deploys, fairness

void check_metastable(Checks& checks) {
    checks.section("14. Metastable failure (trigger: capacity 40% for 10 s, then back to 100%)");
    Dict<std::string, OverloadSeries> runs;
    for (const std::string& m : MITIGATIONS) runs[m] = simulate_overload(m);
    const OverloadSeries& stuck = runs.at("none");
    checks.report(
        "no mitigation: overload persists after the trigger is gone", recovered(stuck) < 0.1,
        f("goodput in the last 30 s = {:.0%} of demand, queue {:,.0f}", recovered(stuck), stuck.queue.back()));
    bool all_recover = true;
    int most_attempts = 0;
    std::vector<std::string> goodput, attempts;
    for (const auto& [m, s] : runs) {
        most_attempts = std::max(most_attempts, s.most_attempts);
        attempts.push_back(f("{} {}", m, s.most_attempts));
        if (m == "none") continue;
        all_recover &= recovered(s) > 0.9;
        goodput.push_back(f("{} {:.0%}", m, recovered(s)));
    }
    checks.report("no retries / retry budget / load shedding / adaptive LIFO: each recovers", all_recover,
                  "goodput in the last 30 s: " + join(goodput, ", "));
    checks.report("one call makes at most 4 attempts, also when the server rejects some of them", most_attempts <= 4,
                  "most attempts of one call: " + join(attempts, ", "));
    const double plain = goodput_curve({150}, "none", 100.0, 25.0)[0],
                 shed = goodput_curve({150}, "shed", 100.0, 25.0)[0];
    checks.report("congestion collapse at 1.5x capacity: FIFO goodput ~0, shedding keeps ~capacity",
                  plain < 10 && shed > 80, f("{:.1f} vs {:.1f} req/s (capacity 100)", plain, shed));
}

void check_shuffle(Checks& checks) {
    checks.section("15. Shuffle sharding");
    double worst = 0;
    for (const auto& [n, k] : {std::pair(8, 2), std::pair(20, 4), std::pair(50, 5)}) {
        const std::vector<double> simulated = overlap_histogram(n, k, 30000, static_cast<u64>(n)),
                                  formula = overlap_pmf(n, k);
        for (std::size_t m = 0; m < formula.size(); ++m) worst = std::max(worst, std::abs(simulated[m] - formula[m]));
    }
    checks.report("overlap of two shards == hypergeometric C(k,m)C(n-k,k-m)/C(n,k)", worst < 0.01,
                  f("max |simulated - formula| = {:.4f}", worst));
    const double down = simulate_blast_radius("shuffle", 8, 2, 2000, 40).down;
    checks.report("n=8, k=2: fraction of customers fully down == 1/C(8,2) = 1/28", std::abs(down - 1 / 28.0) < 0.004,
                  f("{:.4f} vs {:.4f}", down, 1 / 28.0));
    const double cells = simulate_blast_radius("cells", 100, 5).down;
    const BlastRadius shuffle = simulate_blast_radius("shuffle", 100, 5);
    const double degraded = 1 - choose(95, 5) / choose(100, 5);
    checks.report(
        "n=100, k=5: cells lose k/n, shuffle loses ~nobody, degrades 1-C(95,5)/C(100,5)",
        std::abs(cells - 0.05) < 0.01 && shuffle.down == 0 && std::abs(shuffle.degraded - degraded) < 0.01,
        f("cells {:.3f}, shuffle down {}, degraded {:.3f} vs {:.3f}", cells, shuffle.down, shuffle.degraded, degraded));
}

void check_draining(Checks& checks) {
    checks.section("16. Graceful shutdown during a rolling deploy (LB learns 1-3 s late)");
    Dict<std::string, Deploy> sum;  // of five deploys per policy
    bool conserved = true;          // every request has exactly one fate
    for (const auto& [name, policy] : POLICIES)
        for (u64 seed = 0; seed < 5; ++seed) {
            const Deploy r = rolling_deploy(policy, {.seed = seed});
            conserved &= r.served + r.refused + r.killed == r.total;
            Deploy& s = sum[name];
            s.total += r.total, s.refused += r.refused, s.killed += r.killed, s.retried += r.retried;
            s.expected_refused += r.expected_refused;
        }
    const Deploy &kill = sum.at("kill on SIGTERM"), &drain = sum.at("drain only"),
                 &lame = sum.at("lame duck, preStop 5 s");
    const Deploy &retry = sum.at("drain + LB retries refused"), &hasty = sum.at("lame duck, preStop 1 s"),
                 &impatient = sum.at("lame duck, grace 6 s");
    checks.report("drain only: refusals == rate share x propagation delay; nothing killed",
                  conserved && drain.killed == 0 &&
                      std::abs(drain.refused - drain.expected_refused) / drain.expected_refused < 0.1,
                  f("{} refused vs {:.0f} expected over 5 deploys", drain.refused, drain.expected_refused));
    checks.report("negative control: kill on SIGTERM fails in-flight AND newly routed requests",
                  kill.killed > 0 && kill.refused > 0,
                  f("{} killed + {} refused over 5 deploys", kill.killed, kill.refused));
    checks.report("LB retry of refused connections (never started) rescues drain-only", retry.failed() == 0,
                  f("{} retried, 0 failed", retry.retried));
    checks.report("lame duck (preStop 5 s >= propagation, grace 30 s): zero failed requests", lame.failed() == 0,
                  f("{:,} requests over 5 deploys", lame.total));
    checks.report("negative control: preStop shorter than propagation, or grace too short, fails",
                  hasty.refused > 0 && impatient.killed > 0,
                  f("preStop 1 s: {} refused; grace 6 s: {} long requests killed", hasty.refused, impatient.killed));
    const std::vector<double> sweep = pre_stop_sweep({0.0, 1.0, 2.0, 3.0, 4.0}, {1.0, 3.0});
    std::vector<std::string> detail;
    for (const double v : sweep) detail.push_back(f("{:.0f}", v));
    checks.report("failures fall monotonically with preStop and hit 0 at the max propagation (3 s)",
                  std::is_sorted(sweep.rbegin(), sweep.rend()) && sweep[3] == 0 && sweep[4] == 0,
                  "failed per deploy at preStop 0-4 s: " + join(detail, ", "));
}

void check_drr_bound(Checks& checks) {
    Random rng(17);
    const std::string tenants = "abc";
    double worst = 0;
    int pairs = 0;
    for (int trial = 0; trial < 40; ++trial) {
        Dict<std::string, double> weights;
        for (const char t : tenants) weights[std::string(1, t)] = static_cast<double>(1 + rng.below(3));
        std::string mix;  // skewed arrival shares
        for (const char t : tenants) mix += std::string(static_cast<std::size_t>(rng.randint(1, 4)), t);
        std::vector<Request> arrivals;
        for (int i = 0; i < 900; ++i)
            arrivals.push_back(
                {std::string(1, rng.choice(std::string_view(mix))), static_cast<double>(rng.randint(1, 3))});
        const auto trace = service_trace(DRRQueue(3.0, weights), arrivals, 600, Random(trial));
        for (const auto& [a, b] : {std::pair("a", "b"), std::pair("a", "c"), std::pair("b", "c")}) {
            worst = std::max(worst, max_unfairness(trace, a, b, weights.at(a), weights.at(b)));
            ++pairs;
        }
    }
    checks.report(
        "DRR: weighted service gap of two backlogged tenants <= quantum + 2 x max cost", worst <= 3.0 + 2 * 3.0,
        f("worst {:.1f} vs bound 9 over {} tenant pairs in 40 random traces (brute force over every interval)", worst,
          pairs));
    std::vector<Request> skewed;
    for (int i = 0; i < 900; ++i)
        skewed.push_back({std::string(1, rng.choice("aaab")), static_cast<double>(rng.randint(1, 3))});
    const double gap = max_unfairness(service_trace(FifoQueue(), skewed, 600, Random(1)), "a", "b");
    checks.report("negative control: a shared FIFO's gap grows with the arrival skew", gap > 9,
                  f("{:.0f} units with a sending 3x as much as b", gap));
}
void check_fair_queueing(Checks& checks) {
    checks.section("17. Per-tenant fair queueing (deficit round robin) vs a shared FIFO");
    check_drr_bound(checks);

    const auto drr = simulate_tenants("drr", NOISY), fifo = simulate_tenants("fifo", NOISY);
    double drr_share = 1, fifo_share = 0, drr_p99 = 0, fifo_p99 = 0, asked = 0;
    for (const char* t : {"a", "b", "c"}) {  // the quiet tenants
        drr_share = std::min(drr_share, drr.at(t).served / drr.at(t).offered);
        fifo_share = std::max(fifo_share, fifo.at(t).served / fifo.at(t).offered);
        drr_p99 = std::max(drr_p99, drr.at(t).p99), fifo_p99 = std::max(fifo_p99, fifo.at(t).p99);
        asked += drr.at(t).offered;
    }
    const double flooder = drr.at("flooder").served, left = 100.0 - asked;
    checks.report("DRR: max-min fair, quiet tenants get all they ask while a flooder sends 400/s",
                  drr_share > 0.99 && std::abs(flooder - left) / left < 0.05,
                  f("quiet tenants served >= {:.0%}, p99 <= {:.0f} ms; flooder {:.1f}/s vs {:.1f} left over", drr_share,
                    drr_p99 * 1000, flooder, left));
    checks.report("negative control: a shared FIFO lets the flooder starve the quiet tenants", fifo_share < 0.3,
                  f("quiet tenants served <= {:.0%} of demand, p99 {:.0f} ms", fifo_share, fifo_p99 * 1000));

    const Dict<std::string, double> weights = {{"a", 1.0}, {"b", 1.0}, {"c", 2.0}, {"d", 4.0}};
    const auto flooded =
        simulate_tenants("drr", {{"a", 400.0}, {"b", 400.0}, {"c", 400.0}, {"d", 400.0}}, {.weights = weights});
    double served = 0, error = 0;
    for (const auto& [t, r] : flooded) served += r.served;
    std::vector<std::string> shares;
    for (const auto& [t, weight] : weights) {
        const double share = flooded.at(t).served / served;
        error = std::max(error, std::abs(share - weight / 8));
        shares.push_back(f("{} {:.1%}", t, share));
    }
    checks.report("DRR weights 1/1/2/4 with everyone flooding: shares 12.5/12.5/25/50%", error < 0.02,
                  join(shares, ", "));
}

int main() {
    Checks checks("Reliability");
    for (const auto check :
         {check_token_family, check_token_invariant, check_sliding_log, check_fixed_window, check_sliding_counter,
          check_leaky_queue, check_distributed, check_backoff, check_retry_budget, check_retry_math, check_breaker,
          check_isolation, check_hedging, check_metastable, check_shuffle, check_draining, check_fair_queueing})
        check(checks);
    return checks.finish();
}
