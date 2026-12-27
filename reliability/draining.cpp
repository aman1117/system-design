/// Failed requests per rolling deploy for six ways to stop an instance (draining.hpp), and how long
/// a lame duck has to wait.
///
///     ./run reliability/draining
#include "reliability/draining.hpp"

#include "common/fmt.hpp"
#include "common/text.hpp"

using namespace reliability;

int main() {
    print("Rolling deploy of 4 instances at 200 req/s (3% of requests take 2-8 s); the load");
    print("balancer learns of each termination 1-3 s late. Per deploy, mean of 5 seeds:\n");
    print("  {:<30}{:>9}{:>9}{:>10}", "shutdown policy", "refused", "killed", "failed %");
    for (const auto& [name, refused, killed, total] : policy_table())
        print("  {:<30}{:>9.1f}{:>9.1f}{:>10.3f}", name, refused, killed, 100 * (refused + killed) / total);

    print("\nLame duck: failed requests per deploy vs preStop delay");
    const std::vector<double> pre_stops = {0.0, 0.5, 1.0, 2.0, 3.0, 4.0};
    for (const std::pair<double, double> propagation : {std::pair(0.5, 1.0), std::pair(1.0, 3.0)}) {
        const std::vector<double> failed = pre_stop_sweep(pre_stops, propagation);
        std::vector<std::string> cells;
        for (std::size_t i = 0; i < failed.size(); ++i) cells.push_back(f("{:g} s -> {:.1f}", pre_stops[i], failed[i]));
        print("  propagation {}-{} s: {}", propagation.first, propagation.second, join(cells, ", "));
    }
}
