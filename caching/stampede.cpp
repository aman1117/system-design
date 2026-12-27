/// One hot key under each strategy of stampede.hpp, then an avalanche of 2,000 keys with and without
/// TTL jitter.
///
///     ./run caching/stampede
#include "caching/stampede.hpp"

using namespace caching;

void one_hot_key() {
    const Scenario s{.seed = 7};
    const XFetchTheory theory = expected_xfetch(s.rate, s.compute, s.beta);
    print("One hot key: {:,.0f} req/s, TTL {:.0f} s, recompute {:.0f} ms, {:.0f} s simulated", s.rate, s.ttl,
          s.compute * 1000, s.duration);
    print("  expected calls per expiry with no protection = 1 + lambda*delta = {:.0f}",
          expected_none_calls_per_expiry(s.rate, s.compute));
    print("  XFetch (beta 1) expected lead {:.2f} s before expiry, {:.2f} calls per refresh\n", theory.lead,
          theory.calls);
    for (const Strategy strategy : STRATEGIES) {
        const StampedeResult r = simulate(strategy, s);
        print("{}", summarize(strategy, r));
        if (strategy != Strategy::XFetch) continue;
        print("  {:13} early recomputations happened {:.2f} s before expiry on average ({} of them)", "",
              average(r.early_leads), r.early_leads.size());
        Scenario longer = s;
        longer.duration = 300;
        const StampedeResult l = simulate(strategy, longer);
        print(
            "  {:13} only {} refresh episodes: noisy. Over 300 s: {:.2f} calls per episode ({} episodes) "
            "vs e^(1/beta) = {:.2f}",
            "", r.episodes, l.calls_per_episode(), l.episodes, theory.calls);
    }
}

void avalanche() {
    print("\nAvalanche: 2,000 keys (Zipf 0.8), 20,000 req/s, TTL 20 s, singleflight per key, 60 s simulated");
    Scenario s{.rate = 20'000, .ttl = 20, .compute = 0.05, .duration = 60, .n_keys = 2000, .alpha = 0.8, .seed = 11};
    const auto report = [&](const char* label) {
        const StampedeResult r = simulate(Strategy::Singleflight, s);
        const std::vector<i64> calls = r.calls_per_bucket(0.1, s.duration);
        const auto peak = std::max_element(calls.begin(), calls.end());
        const auto later_peak = std::max_element(calls.begin() + 100, calls.end());
        print("  {:24} backend calls {:5,d}  peak {:6,d} QPS (at t = {:4.1f} s)  peak after t=10 s {:6,d} QPS", label,
              r.calls.size(), *peak * 10, static_cast<double>(peak - calls.begin()) / 10, *later_peak * 10);
    };
    s.preload = false;
    report("cold start");
    s.preload = true;
    report("preloaded, no jitter");
    s.jitter = 0.2;
    report("preloaded, +-20% jitter");
}

int main() {
    one_hot_key();
    avalanche();
}
