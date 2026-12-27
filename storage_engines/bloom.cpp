/// Measured false-positive rate of the Bloom filter in bloom.hpp against the formula, from 2 to 16
/// bits per key.
///
///     ./run storage_engines/bloom
#include "storage_engines/bloom.hpp"

using namespace storage_engines;

int main() {
    print("bits/key   k   measured FPR   formula (1-e^(-kn/m))^k");
    for (const int bits_per_key : {2, 4, 6, 8, 10, 12, 16}) {
        const FprTest t = measure_fpr(bits_per_key);
        print("  {:>4}    {:>2}   {:>10.4%}   {:>10.4%}", bits_per_key, t.k, t.measured, t.formula);
    }
    print("\n10 bits/key: memory for 1 billion keys = {:.2f} GB", 1e9 * 10 / 8 / 1e9);
}
