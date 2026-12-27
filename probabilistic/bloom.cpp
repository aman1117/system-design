/// Bloom filter sizing, and measured vs predicted false-positive rates.
///
///     ./run probabilistic/bloom
#include "probabilistic/bloom.hpp"

using namespace probabilistic;

int main() {
    print("Sizing: bits per item and hash count for a target FPR (independent of item size)");
    print("  {:>10}  {:>9}  {:>3}  {:>10}", "target FPR", "bits/item", "k", "1e9 items");
    for (const double p : {0.1, 0.01, 0.001, 0.0001, 1e-6}) {
        const FilterSize size = optimal_parameters(1'000'000, p);
        const double bits_per_item = static_cast<double>(size.m) / 1e6;
        print("  {:>10g}  {:>9.2f}  {:>3}  {:>8.2f} GiB", p, bits_per_item, size.k,
              bits_per_item * 1e9 / 8 / (1 << 30));
    }

    const i64 n = 20'000, queries = 100'000;
    print("\nMeasured FPR: insert {:,} keys, query {:,} unseen keys", n, queries);
    for (const double p : {0.1, 0.01, 0.001}) {
        BloomFilter filter = BloomFilter::for_capacity(n, p);
        for (i64 i = 0; i < n; ++i) filter.add(i);
        print("  target {:<6}  m={:>7,} bits  k={:>2}  predicted {:.4%}  measured {:.4%}  estimated n = {:,.0f}", p,
              filter.m, filter.k, expected_fpr(n, {filter.m, filter.k}), measure_fpr(filter, queries),
              filter.estimated_count());
    }
    BrokenBloomFilter broken(optimal_parameters(n, 0.01));
    for (i64 i = 0; i < n; ++i) broken.add(i);
    print("  broken (same hash for all k): measured {:.3%}  (k=1 formula {:.3%})", measure_fpr(broken, queries),
          expected_fpr(n, {broken.m, 1}));

    ScalableBloomFilter scalable({.initial_capacity = 1000, .fpr = 0.01});
    for (i64 i = 0; i < 50'000; ++i) scalable.add(i);
    print("\nScalable filter after 50,000 adds: {} filters, {:.1f} KiB, FPR bound {:.3%}, measured {:.3%}",
          scalable.filters.size(), static_cast<double>(scalable.size_bytes()) / 1024, scalable.fpr_bound(),
          measure_fpr(scalable, 30'000));
}
