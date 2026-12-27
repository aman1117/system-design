/// Print every table of estimate.hpp: latency numbers, rules of thumb with their error, why adding
/// servers stops helping, what surviving a zone loss costs, and three complete estimates.
///
///     ./run estimation/estimate
///
/// Change one assumption in twitter_like() and run it again to see which rows move.
#include "estimation/estimate.hpp"

using namespace estimation;

void print_latency_tables() {
    print("Latency numbers (classic, ~2010)                        value   if L1 = 1 second");
    for (const Latency& l : LATENCY_CLASSIC)
        print("  {:<48} {:>9}  {:>12}", l.operation, human_time(l.ns * 1e-9), human_time(l.ns / 0.5));
    print("\nLatency numbers (2020s, order of magnitude)");
    for (const Latency& l : LATENCY_MODERN) print("  {:<52} {:>9}", l.operation, human_time(l.ns * 1e-9));
    print("\n  Speed-of-light floor, New York <-> London (5,570 km): {:.0f} ms RTT", min_rtt_ms(5'570));
}

void print_rules_of_thumb() {
    print("\nRules of thumb and their error");
    for (const RuleOfThumb& r : rules_of_thumb())
        print("  {:<28} exact {:>18,.2f}   error {:+6.1f}%", r.name, r.exact, 100 * r.error());
}

void print_usl() {
    const double sigma = 0.05, kappa = 0.001;
    print("\nScaling is not linear: USL with sigma = {} (contention), kappa = {} (coherence)", sigma, kappa);
    for (const int n : {1, 8, 16, 32, 64, 128})
        print("  {:>4} nodes: throughput {:5.1f}x one node   (Amdahl alone: {:5.1f}x, linear: {}x)", n,
              usl(n, sigma, kappa), usl(n, sigma, 0), n);
    print("  peak at n* = sqrt((1 - sigma) / kappa) = {:.1f} nodes", usl_peak(sigma, kappa));
}

void print_capacity_policies() {
    const double peak = 50'000, per_server = 1'000, util = 0.6;
    print("\nCapacity after a zone loss: {:,.0f} QPS peak, {:,.0f} QPS/server, {:.0%} target, N+2", peak, per_server,
          util);
    for (const int zones : {3, 2}) {
        const auto busy = [&](i64 servers) {  // when one zone is gone
            const i64 survivors = servers - servers / zones;
            return peak / (survivors * per_server);
        };
        const i64 a = servers_needed(peak, per_server, util, zones);
        const i64 b = servers_needed(peak, per_server, util, zones, 2, 0.85);
        print("  {} zones: policy A (survivors stay at {:.0%})  {:>4} servers, {:.0%} busy after a zone loss", zones,
              util, a, busy(a));
        print("           policy B (survivors may reach 85%) {:>4} servers, {:.0%} busy after a zone loss", b, busy(b));
    }
}

int main() {
    print_latency_tables();
    print_rules_of_thumb();
    print_usl();
    print_capacity_policies();
    for (const Calc& example : {twitter_like(), chat_app(), video_site()}) print("\n{}", example.table());
}
