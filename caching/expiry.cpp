/// What a TTL costs: the stale share and the CPU time of expiry at a low and a high rate, lazy expiry
/// alone, and an expiry storm with and without TTL jitter.
///
///     ./run caching/expiry
#include "caching/expiry.hpp"

using namespace caching;

int main() {
    print(
        "Redis-style expiry: hz 10, 20 keys per loop, repeat while > 10% expired, "
        "a 25 ms budget per 100 ms slow cycle, 1 ms fast cycles, 1 us per tested key");

    const ExpiryStats low =
        simulate_expiry({.duration = 3000, .write_rate = 5, .ttl = {500, 1500}, .measure_from = 1600});
    const double n = average(low.keys);
    print("\n1. Low expiry rate: 5 keys/s expire out of ~{:,.0f} keys with a TTL", n);
    print(
        "   stale fraction {:.2%} vs E/(hz*k) = {:.2%}; "
        "a never-read key lingers ~{:.0f} s (N / (hz*k)) after its TTL",
        average(low.stale_share), expected_stale_fraction(5), n / 200);

    print("\n2. High expiry rate: 2,000 keys/s expire (TTL 30-90 s)");
    const ExpiryScenario busy{.duration = 300, .write_rate = 2000, .ttl = {30, 90}, .measure_from = 150};
    for (const bool fast : {false, true}) {
        ExpiryScenario s = busy;
        s.config.fast_cycles = fast;
        const ExpiryStats r = simulate_expiry(s);
        const double stale = average(r.stale_share);
        const std::vector<double> settled(r.all_ms.begin() + 1500, r.all_ms.end());  // from t = 150 s
        print("   {}: ~{:,.0f} keys, stale fraction {:.1%}, expiry CPU {:.2%} (E x 1 us / stale = {:.2%})",
              fast ? "slow + fast cycles" : "slow cycle only   ", average(r.keys), stale, average(settled) / 100,
              2000 * 1e-6 / stale);
    }

    ExpiryScenario s = busy;
    s.config.active = false;
    const ExpiryStats lazy = simulate_expiry(s);
    print(
        "\n3. Lazy expiry only (negative control): stale fraction {:.0%} at t = 300 s, {:,.0f} keys resident: "
        "expired keys nobody reads stay in memory until something touches them",
        lazy.stale_share.back(), lazy.keys.back());

    print("\n4. Expiry storm: 500,000 keys written at t = 0 (plus 200 writes/s of other keys)");
    const std::vector<std::pair<std::string, Ttl>> cases = {{"same 60 s TTL     ", 60.0},
                                                            {"TTL x U(0.8, 1.2) ", {48, 72}}};
    for (const auto& [label, ttl] : cases) {
        const Storm x = storm(500'000, ttl);
        print(
            "   {}: longest single block {:.1f} ms, {} slow cycles at the {:.0f} ms budget, "
            "peak main-thread share spent expiring {:.0%} of a 100 ms window",
            label, x.worst_block_ms, x.cycles_at_budget, x.budget_ms, x.peak_cpu);
    }
}
