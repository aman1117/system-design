/// Error vs cardinality for the three estimators, then merge, intersection and sparse mode.
///
///     ./run probabilistic/hll
#include "probabilistic/hll.hpp"

using namespace probabilistic;

int main() {
    const int p = 14;
    const i64 dense_bytes = HyperLogLog(p).size_bytes();
    print("HyperLogLog p = {}: m = {:,} registers, {:,} bytes, standard error 1.04/sqrt(m) = {:.2%}", p, 1 << p,
          dense_bytes, standard_error(p));
    print("  {:>10} {:>9} {:>9} {:>9}   (relative error)", "n", "raw", "classic", "Ertl");
    HyperLogLog h(p, 1);
    u64 done = 0;
    for (const u64 n : {10, 100, 1'000, 10'000, 20'000, 40'000, 100'000, 1'000'000}) {
        h.add_ints(done, n);
        done = n;
        const auto error = [&](double estimate) { return estimate / static_cast<double>(n) - 1; };
        print("  {:>10,} {:>+9.2%} {:>+9.2%} {:>+9.2%}", n, error(h.raw_estimate()), error(h.classic_estimate()),
              error(h.estimate()));
    }

    HyperLogLog a(p, 1), b(p, 1);
    a.add_ints(0, 600'000);
    b.add_ints(400'000, 1'000'000);
    print(
        "\nMerge: |A| = 600,000, |B| = 600,000, |A u B| = 1,000,000 -> {:,.0f}; |A n B| = 200,000 -> {:,.0f} "
        "(inclusion-exclusion)",
        a.merge(b).estimate(), intersection_estimate(a, b));

    HyperLogLog s(p, 1, /*start_sparse=*/true);
    for (int x = 0; x < 1000; ++x) s.add(x);
    print("Sparse mode with 1,000 items: {:,} bytes instead of {:,}; estimate {:,.1f}", s.size_bytes(), dense_bytes,
          s.estimate());
}
