/// Race every balancer against a silently slow server, then look at the theory behind the winners:
/// balls into bins, stale load information, and consistent hashing with bounded loads (lb_sim.hpp).
///
///     ./run networking/lb_sim
#include "networking/lb_sim.hpp"

using namespace networking;

int main() {
    const Race race = run_all();
    print("10 backends (one 5x slow, one 2x big), Poisson + 2x bursts, 60% nominal load,");
    print("20,000 requests, nominal mean service time 20 ms\n");
    print("  {:20} {:>8} {:>9} {:>9} {:>8}", "algorithm", "p50 ms", "p99 ms", "p99.9 ms", "to slow");
    const auto row = [](const SimResult& r) {
        print("  {:20} {:8.1f} {:9.1f} {:9.1f} {:7.1f}%", r.name, r.p50, r.p99, r.p999, 100 * r.share.back());
    };
    row(race.healthy);
    for (const SimResult& r : race.results) row(r);

    Random rng(3);
    print("\nBalls into bins, m = n balls, mean max load over 20 trials:");
    for (const int n : {100, 1000, 10000}) {
        const double one = mean_max_load(n, 1, 20, rng), two = mean_max_load(n, 2, 20, rng);
        print("  n={:6d}  random {:4.1f} (ln n/ln ln n = {:.2f})   P2C {:4.1f} (ln ln n/ln 2 = {:.2f})", n, one,
              theory_random(n), two, theory_d_choice(n));
    }

    print("\nStale load info, 50 backends, snapshot refreshed every 50 requests:");
    const std::vector<std::pair<std::string, Placement>> policies = {
        {"random", Placement::random}, {"least loaded", Placement::least_loaded}, {"P2C", Placement::two_choices}};
    for (const auto& [name, policy] : policies) {
        Random same(5);
        print("  {:13} worst backend holds {} requests (mean is 25)", name, stale_herding(50, 20000, 50, policy, same));
    }

    print("\nConsistent hashing with bounded loads, 10 backends, ~400 in flight:");
    const std::vector<std::optional<double>> bounds = {std::nullopt, 0.1, 0.25, 0.5, 1.0};
    for (const double alpha : {0.0, 1.0})
        for (const std::optional<double>& eps : bounds) {
            const BoundedLoad r = bounded_load_experiment(eps, alpha);
            print("  keys Zipf({}) {:11} worst max/avg {:4.2f}, {:4.1f}% of requests off their home backend", alpha,
                  eps ? f("eps = {}", *eps) : "plain ring", r.worst_ratio, 100 * r.off_home);
        }
}
