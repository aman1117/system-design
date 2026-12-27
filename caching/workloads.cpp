/// How skewed Zipf traffic is: the share of requests that the most popular keys receive.
///
///     ./run caching/workloads
#include "caching/workloads.hpp"

using namespace caching;

int main() {
    const i64 n = 100'000;
    print("Zipf popularity over N = {:,} keys: share of requests going to the top keys\n", n);
    print("  {:>5} {:>9} {:>8} {:>8} {:>10}", "alpha", "top 0.1%", "top 1%", "top 10%", "p(rank 1)");
    for (const double alpha : {0.6, 0.8, 1.0, 1.2})
        print("  {:5.1f} {:8.1%} {:8.1%} {:8.1%} {:10.2%}", alpha, top_k_share(n, alpha, n / 1000),
              top_k_share(n, alpha, n / 100), top_k_share(n, alpha, n / 10), 1 / harmonic(n, alpha));

    const i64 big = 1'000'000'000;
    print("\nAt N = 10^9 keys (the same formula, Euler-Maclaurin tail):");
    for (const double alpha : {0.8, 1.0})
        print("  alpha {}: top 0.1% of keys (10^6) get {:.1%} of requests, top 1% get {:.1%}", alpha,
              top_k_share(big, alpha, big / 1000), top_k_share(big, alpha, big / 100));

    const Trace trace = scan_polluted(1000, 1.0, 10'000, 2000, 1000, 1);
    const auto scans = std::count_if(trace.begin(), trace.end(), [](i64 key) { return key < 0; });
    print("\nscan_polluted(1000 keys, 10,000 requests): {:,} scan requests, {:,} distinct keys", scans,
          std::set<i64>(trace.begin(), trace.end()).size());
}
