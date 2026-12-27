/// A 10-second trigger against five versions of the same service (metastable.hpp), and the
/// congestion-collapse curve of its server.
///
///     ./run reliability/metastable
#include "reliability/metastable.hpp"

using namespace reliability;

int main() {
    print("Service: capacity 100 req/s, offered 70 req/s, timeout 1 s, up to 4 attempts.");
    print("Trigger: capacity drops to 40% from t=20 s to t=30 s.\n");
    print("  {:<12}{:>14}{:>8}{:>8}{:>9}{:>11}{:>10}  verdict", "mitigation", "goodput 0-20s", "20-30s", "30-60s",
          "90-120s", "max queue", "wasted s");
    for (const std::string& m : MITIGATIONS) {
        const OverloadSeries s = simulate_overload(m);
        const auto goodput = [&](int from, int to) { return mean_over(s.goodput, from, to); };
        print("  {:<12}{:>14.1f}{:>8.1f}{:>8.1f}{:>9.1f}{:>11.0f}{:>10.1f}  {}", m, goodput(0, 20), goodput(20, 30),
              goodput(30, 60), goodput(90, 120), *std::max_element(s.queue.begin(), s.queue.end()),
              std::accumulate(s.wasted.begin(), s.wasted.end(), 0.0),
              recovered(s) > 0.9 ? "recovers" : "STUCK (metastable)");
    }

    const std::vector<double> loads = {50, 80, 100, 120, 150, 200, 300};
    print("\nCongestion collapse (no trigger): goodput (req/s) vs offered load, capacity 100");
    out("  offered   ");
    for (const double load : loads) out("{:>7.0f}", load);
    for (const std::string m : {"none", "no_retries", "shed"}) {
        out("\n  {:<10}", m);
        for (const double g : goodput_curve(loads, m)) out("{:>7.1f}", g);
    }
    print();
}
