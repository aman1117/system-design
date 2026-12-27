/// Seven experiments with resilience.hpp: a retry storm, retry amplification, the closed-form retry
/// arithmetic, a circuit breaker, a bulkhead, adaptive throttling and hedged requests.
///
///     ./run reliability/resilience
#include "reliability/resilience.hpp"

#include <numeric>

#include "common/text.hpp"

using namespace reliability;

/// Sum over the seconds [20, 50) of the outage.
template <class T> double during_outage(const std::vector<T>& per_second) {
    return std::accumulate(per_second.begin() + 20, per_second.begin() + 50, 0.0);
}

int main() {
    print("1. Retry storm: 100 clients, server takes 5 per 10 ms slot, base 10 ms, cap 10 s");
    print("   {:<14}{:>8}{:>13}{:>19}", "backoff", "calls", "done at (s)", "peak retries/slot");
    for (const std::string& kind : BACKOFFS) {
        const Contention r = simulate_contention(kind);
        print("   {:<14}{:>8}{:>13.3f}{:>19}", kind, r.calls, r.done_at, r.peak_retry);
    }

    print("\n2. Retry amplification: deepest layer always fails, 3 attempts per layer");
    for (const int depth : {1, 2, 3, 5})
        print("   depth {}: no budget {:7.1f}x (3^{} = {}),  10% budget {:5.2f}x (1.1^{} = {:.2f})", depth,
              stack_amplification(depth, 3), depth, std::lround(std::pow(3, depth)),
              stack_amplification(depth, 3, {.budget = 0.1}), depth, std::pow(1.1, depth));

    print("\n3. Retries vs independent failures (k attempts): success, load multiplier");
    for (const double p : {0.001, 0.01, 0.1, 0.5}) {
        std::vector<std::string> cells;
        for (const int k : {1, 2, 3}) {
            const auto [success, load] = retry_math(p, k);
            cells.push_back(f("k={}: {:.6f} / {:.3f}x", k, success, load));
        }
        print("   p={:<6} {}", p, join(cells, "  "));
    }

    print("\n4. Circuit breaker: dependency hangs from t=20 s to t=50 s, 50 req/s, 1 s timeout");
    for (const bool use : {false, true}) {
        const BreakerRun r = simulate_breaker(use);
        print("   breaker={:<6s} calls sent during outage {:5.0f}, caller thread-seconds burned {:7.1f}", use,
              during_outage(r.sent), during_outage(r.busy));
    }
    std::vector<std::string> moves;
    for (const auto& [t, from, to] : simulate_breaker(true).transitions)
        moves.push_back(f("{:.1f}s {}->{}", t, state_name(from), state_name(to)));
    print("   transitions: {}", join(moves, ", "));

    print("\n5. Bulkhead: 40 threads; A healthy 200 req/s x 20 ms; B sick 20 req/s x 2.5 s");
    for (const auto& limit : std::vector<std::optional<int>>{std::nullopt, 10}) {
        const EndpointSuccess r = simulate_bulkhead(limit);
        print("   bulkhead for B = {:<5} success A {:.3f}   B {:.3f}", limit, r.A, r.B);
    }

    print("\n6. Adaptive throttling: demand 400 req/s, backend accepts 100 req/s");
    for (const auto& k : std::vector<std::optional<double>>{std::nullopt, 2.0, 1.1}) {
        const ThrottleRun r = simulate_throttle(k);
        print("   K={:<5} backend receives {:6.1f}/s, accepts {:6.1f}/s", k, r.received, r.accepted);
    }

    print("\n7. Hedged requests");
    const double p95 = percentile(simulate_hedging().latencies, 95);
    for (const auto& d : std::vector<std::optional<double>>{std::nullopt, p95, 0.05}) {
        const HedgingRun r = simulate_hedging(d);
        const auto ms = [&](double p) { return percentile(r.latencies, p) * 1000; };
        print("   {:<20} p50 {:6.1f} ms  p99 {:6.1f} ms  p99.9 {:6.1f} ms  extra load {:4.1f}%",
              d ? f("hedge at {:.1f} ms", *d * 1000) : "no hedge", ms(50), ms(99), ms(99.9), r.extra_load * 100);
    }
}
