/// Two tables about rate_limiters.hpp: what each limiter really lets through when it is configured
/// as "100 requests per second", and what it costs to share one limit between 10 gateways.
///
///     ./run reliability/rate_limiters
#include "reliability/rate_limiters.hpp"

#include <numeric>

using namespace reliability;

struct DistributedCase {
    std::string strategy;
    double sync, skew;
    int demand;  ///< requests/s of the client
};
const std::vector<DistributedCase> DISTRIBUTED_CASES = {
    {"central", 0, 0.0, 300}, {"split", 0, 0.0, 300},  {"split", 0, 0.0, 150},  {"split", 0, 0.5, 150},
    {"sync", 0.01, 0.0, 300}, {"sync", 0.1, 0.0, 300}, {"sync", 0.5, 0.0, 300}, {"sync", 1.0, 0.0, 300}};

int main() {
    print("Max admitted in any sliding 1-s window, as a multiple of the limit (100 req/s):\n");
    out("  {:<16}", "limiter");
    for (const std::string& trace : TRACES) out("{:>16}", trace);
    print("{:>16}{:>16}", "false allow %", "false deny %");
    for (const Accuracy& row : accuracy_table()) {
        out("  {:<16}", row.limiter);
        for (const double worst : row.worst) out("{:>16.3f}", worst);
        print("{:>16.3f}{:>16.3f}", row.false_allow_pct, row.false_deny_pct);
    }
    print("\n  (false allow/deny: decisions that differ from the exact sliding log, bursty trace)");

    print("\nDistributed limit of 100 req/s over 10 nodes, 60 s of Poisson traffic:\n");
    print("  {:<22}{:>8}{:>12}{:>11}{:>13}", "strategy", "demand", "mean/limit", "max/limit", "round trips");
    for (const auto& [strategy, sync, skew, demand] : DISTRIBUTED_CASES) {
        const DistributedRun r = simulate_distributed(strategy, 10, 100, demand, 60.0, Random(7), sync, skew);
        std::string label = strategy;
        if (strategy == "sync") label += f(" S={}s", sync);
        if (skew > 0) label += f(" skew={}", skew);
        const double mean = std::accumulate(r.admitted.begin(), r.admitted.end(), 0.0) / std::ssize(r.admitted);
        const double most = *std::max_element(r.admitted.begin(), r.admitted.end());
        print("  {:<22}{:>8}{:>12.2f}{:>11.2f}{:>13,}", label, demand, mean / 100, most / 100, r.round_trips);
    }
}
