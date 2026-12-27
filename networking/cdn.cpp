/// Check the TTL-cache formula against a simulation, then see how the number of PoPs and an origin
/// shield change the load on the origin (cdn.hpp).
///
///     ./run networking/cdn
#include "networking/cdn.hpp"

using namespace networking;

int main() {
    print("TTL cache hit ratio: formula vs simulation (one object, Poisson requests)");
    Random rng(1);
    const std::vector<std::pair<double, double>> cases = {{0.1, 10}, {1, 10}, {10, 60}};
    for (const auto& [rate, ttl] : cases)
        print("  rate {:5.1f}/s TTL {:4.0f} s: formula {:.4f}  simulated {:.4f}", rate, ttl, ttl_hit_ratio(rate, ttl),
              simulated_hit_ratio(rate, ttl, 20000, rng));

    const std::vector<double> weights = zipf_weights(20000, 0.9);
    print("\n500 req/s over 20,000 Zipf(0.9) objects, TTL 60 s: origin load in req/s");
    print("(formula = exact no-shield rate; sims = 360 s with 120 s warm-up, 120k requests)");
    print("  {:>5} {:>9} {:>8} {:>7} {:>11} {:>13}", "PoPs", "edge hit", "formula", "sim", "shield sim",
          "shield bound");
    for (const int pops : {1, 10, 100}) {
        const OriginLoad exact = origin_rate_analytic(500, weights, pops, 60);
        const CdnRun run{.duration = 360, .warmup = 120, .seed = pops};
        const CdnResult plain = simulate_cdn(500, weights, {pops, 60, false}, run);
        const CdnResult shielded = simulate_cdn(500, weights, {pops, 60, true}, run);
        print("  {:5d} {:8.1f}% {:8.1f} {:7.1f} {:11.1f} {:13.1f}", pops, 100 * exact.edge_hit_ratio, exact.no_shield,
              plain.origin_rate, shielded.origin_rate, exact.shield_bound);
    }
}
