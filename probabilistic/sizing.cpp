/// The memory table for 10^9 items, bits per item of the membership filters, and HLL precision.
///
///     ./run probabilistic/sizing
#include "probabilistic/sizing.hpp"

using namespace probabilistic;

int main() {
    const double n = 1e9;
    print("Memory for n = {:,.0f} items", n);
    print("  {:<15} {:<62} {:>12}  error", "question", "structure", "memory");
    for (const MemoryRow& r : memory_table(n))
        print("  {:<15} {:<62} {:>12}  {}", r.question, r.structure, human(r.bytes), r.error);

    print("\nBits per item for approximate membership:");
    print("  {:>8} {:>7} {:>7} {:>7}", "FPR", "floor", "Bloom", "cuckoo");
    for (const double p : {0.1, 0.03, 0.01, 0.003, 0.001, 1e-4, 1e-6})
        print("  {:>8g} {:>7.2f} {:>7.2f} {:>7.2f}", p, lower_bound_bits_per_item(p), bloom_bits_per_item(p),
              cuckoo_bits_per_item(p));

    print("\nHLL precision for a target error:");
    for (const double error : {0.05, 0.02, 0.01, 0.005, 0.002}) {
        const int p = hll_precision(error);
        print("  {:>6.1%} -> p = {:>2} ({:>7,} registers, {:>9})", error, p, 1 << p,
              human(static_cast<double>(hll_bytes(p))));
    }
}
