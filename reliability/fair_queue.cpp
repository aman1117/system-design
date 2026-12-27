/// One tenant floods a server and three quiet ones share it: a shared FIFO against deficit round
/// robin (fair_queue.hpp). Then weights, and the largest service gap between two busy tenants.
///
///     ./run reliability/fair_queue
#include "reliability/fair_queue.hpp"

#include "common/fmt.hpp"
#include "common/text.hpp"

using namespace reliability;

int main() {
    print("One server, 100 req/s of capacity; tenant 'flooder' sends 400 req/s, a/b/c 10 each.");
    print("  {:6s} {:8s} {:>9s} {:>9s} {:>6s} {:>6s}", "policy", "tenant", "offered/s", "served/s", "share", "p99 s");
    for (const std::string policy : {"fifo", "drr"})
        for (const auto& [tenant, r] : simulate_tenants(policy, NOISY))
            print("  {:6s} {:8s} {:9.1f} {:9.1f} {:6.0%} {:6.3f}", policy, tenant, r.offered, r.served,
                  r.served / r.offered, r.p99);

    print("\nAll four tenants flooding (400 req/s each), weights 1/1/2/4, DRR:");
    const Dict<std::string, double> everyone = {{"a", 400.0}, {"b", 400.0}, {"c", 400.0}, {"d", 400.0}};
    const auto result =
        simulate_tenants("drr", everyone, {.weights = {{"a", 1.0}, {"b", 1.0}, {"c", 2.0}, {"d", 4.0}}});
    double total = 0;
    for (const auto& [tenant, r] : result) total += r.served;
    std::vector<std::string> shares;
    for (const auto& [tenant, r] : result) shares.push_back(f("{} {:.1%}", tenant, r.served / total));
    print("  shares: {}", join(shares, ", "));

    Random rng(1);
    std::vector<Request> arrivals;  // tenant a sends three times as much as b
    for (int i = 0; i < 3000; ++i) {
        const std::string tenant(1, rng.choice("aaab"));
        arrivals.push_back({tenant, static_cast<double>(1 + rng.below(3))});
    }
    const auto show = [&](const std::string& name, const std::vector<ServiceStep>& trace) {
        print("  {}: worst service gap while both backlogged = {:.0f} units (DRR bound: 3 + 2 x 3 = 9)", name,
              max_unfairness(trace, "a", "b"));
    };
    show("drr", service_trace(DRRQueue(3.0), arrivals, 2000, Random(2)));
    show("fifo", service_trace(FifoQueue(), arrivals, 2000, Random(2)));
}
