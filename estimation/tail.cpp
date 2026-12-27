/// Tail latency in tables: what fan-out does to a rare slow leaf, what hedging buys, and how hedges
/// without a budget turn into a storm (the models are in tail.hpp).
///
///     ./run estimation/tail
#include "estimation/tail.hpp"

#include "common/text.hpp"

using namespace estimation;

void print_fanout() {
    const Leaf leaf{.p_slow = 0.01};
    print("1. Fan-out: each leaf is slow (~1 s) with p = 1%, otherwise ~10 ms");
    print("   leaves   P(>=1 slow) formula   simulated   p50 (ms)   p99 (ms)");
    for (const int n : {1, 10, 50, 100, 500}) {
        const std::vector<double> latency = fanout_sim(leaf, n, 4'000, n);
        const double slow = std::count_if(latency.begin(), latency.end(), [](double ms) { return ms > 300; }) / 4'000.0;
        print("   {:5d}     {:8.1%}          {:8.1%}   {:8.0f}   {:8.0f}", n, p_any_slow(0.01, n), slow,
              percentile(latency, 50), percentile(latency, 99));
    }

    print("\n2. Quantile of the max: p99 of an n-way fan-out = leaf quantile at 0.99^(1/n)");
    const Dist body = lognormal(10.0, 0.5);
    for (const int n : {1, 10, 100}) {
        const double p99 = fanout_quantile([&](double q) { return lognormal_quantile(body, q); }, n, 0.99);
        print("   n = {:3d}: leaf quantile {:.4f}%  ->  p99 = {:5.1f} ms", n, 100 * std::pow(0.99, 1.0 / n), p99);
    }
}

/// Prints section 3 and returns the latencies without hedging, which section 6 needs.
std::vector<double> print_hedging() {
    print("\n3. Hedged requests (independent copies), leaf with 2% slow mode");
    const Leaf leaf{.p_slow = 0.02};
    const std::vector<double> base = hedged_sim(leaf, NEVER, 100'000, 7).latency;
    print("   no hedge:            p99 {:7.1f} ms   p99.9 {:7.1f} ms", percentile(base, 99), percentile(base, 99.9));
    for (const int pct : {90, 95, 99}) {
        const double delay = percentile(base, pct);
        const HedgedRun run = hedged_sim(leaf, delay, 100'000, 7);
        print("   hedge at p{} ({:5.1f} ms): p99 {:7.1f} ms   p99.9 {:7.1f} ms   extra requests {:.1%}", pct, delay,
              percentile(run.latency, 99), percentile(run.latency, 99.9), run.extra);
    }
    return base;
}

void print_cluster() {
    print("\n4. Hedging in a cluster with queues (20 servers, lognormal service cv = 2, E[S] = 1 ms)");
    print("   hedge delay = the no-hedge p95 at that load; 'budget' caps hedges at 5% of requests;");
    print("   rho_eff = utilization x (1 + hedges per request), measured on the last tenth of the run");
    const Dist service = lognormal(1.0, 2.0);
    const auto run = [&](double util, int n, i64 seed, const ClusterOptions& options = {}) {
        return cluster_sim(20, util, service, n, seed, options);
    };
    for (const double util : {0.3, 0.5, 0.7, 0.75, 0.85}) {
        const ClusterStats plain = run(util, 60'000, 3);
        const ClusterStats hedged = run(util, 60'000, 3, {.hedge_delay = plain.p95, .windows = 10});
        const ClusterStats capped = run(util, 60'000, 3, {.hedge_delay = plain.p95, .budget = 0.05});
        const double late = hedged.window_rho_eff.back();
        const std::string p99 = f(late < 1 ? "{:7.1f} ms" : "unbounded (p99 {:,.0f} ms and growing)", hedged.p99);
        out("   util {:.0%}: p99 {:5.1f} ms | hedged {} ", util, plain.p99, p99);
        out("(extra load (whole run) +{:.0%}, rho_eff (last tenth) {:.2f}) | ", hedged.extra, late);
        print("hedged + budget {:5.1f} ms (+{:.0%})", capped.p99, capped.extra);
    }

    print("   Where it tips: 5 seeds x 100,000 requests per load, hedge at the no-hedge p95 of a");
    print("   40k-request run (seed 1), no budget; a run tips when rho_eff (last tenth) > 1");
    for (const double util : {0.65, 0.7, 0.75}) {
        const double delay = run(util, 40'000, 1).p95;
        int tipped = 0;
        std::vector<std::string> shown;
        for (const int seed : {1, 2, 3, 4, 5}) {
            const ClusterStats hedged = run(util, 100'000, seed, {.hedge_delay = delay, .windows = 10});
            const double late = hedged.window_rho_eff.back();
            tipped += late > 1;
            shown.push_back(f("{:.2f}", late));
        }
        print("   util {:.0%}: {} of 5 seeds tip; rho_eff (last tenth) {}", util, tipped, join(shown, ", "));
    }

    print("\n5. The hedge storm has no steady state: util 85%, hedge at a fixed 43.6 ms (the no-hedge");
    print("   p95 of a 60k-request run), no budget. Longer run = bigger backlog = higher p99");
    for (const int n : {20'000, 60'000, 120'000, 240'000}) {
        const ClusterStats hedged = run(0.85, n, 3, {.hedge_delay = 43.6});
        const ClusterStats capped = run(0.85, n, 3, {.hedge_delay = 43.6, .budget = 0.05});
        out("   {:>7,} requests ({:4.1f} s simulated): ", n, n / 17'000.0);
        out("p99 {:7,.0f} ms, run-average rho_eff {:.2f} | ", hedged.p99, hedged.rho_eff);
        print("with budget p99 {:5.1f} ms, run-average rho_eff {:.2f}", capped.p99, capped.rho_eff);
    }
}

int main() {
    print_fanout();
    const std::vector<double> latency = print_hedging();
    print_cluster();
    print("\n6. Negative control: estimating p99 from averages (leaf with 2% slow mode)");
    print("   true p99 {:.0f} ms; 'p99 ~ mean' says {:.0f} ms; normal approximation says {:.0f} ms",
          percentile(latency, 99), naive_p99_from_mean(latency), normal_p99(latency));
}
