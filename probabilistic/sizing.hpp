#pragma once
/// @file
/// Sizing calculator: how much memory each structure needs for a given error, at any scale.
///
/// The interview question is never "what is a Bloom filter?", it is "you have 10 billion URLs, how
/// much RAM do you need to check whether you've seen one?". This file turns every formula of the
/// folder into a sizing function; sizing.cpp prints the comparison table at 10^9 items:
///
///   bloom_bits_per_item(p)          -ln p / (ln 2)^2 = 1.44 log2(1/p)
///   cuckoo_bits_per_item(p, b, a)   ceil(log2(2b / p)) / a   (fingerprint bits / load factor)
///   lower_bound_bits_per_item(p)    log2(1/p): no approximate-membership structure can do better
///   hll_precision(rel_err)          smallest p with 1.04 / sqrt(2^p) <= rel_err
///   cms_dimensions(eps, delta)      w = ceil(e / eps), d = ceil(ln(1 / delta))
///   memory_table(n)                 rows (question, structure, bytes, what you give up)
///
/// Key idea: sketch size depends on the ERROR you accept, not on the data: an HLL with 0.81% error
/// is 12 KiB for a thousand items or a trillion. Exact answers grow linearly with n.

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <vector>

#include "common/fmt.hpp"

namespace probabilistic {

using namespace lab;

inline double bloom_bits_per_item(double p) { return -std::log(p) / (std::numbers::ln2 * std::numbers::ln2); }
inline int bloom_hashes(double p) { return std::max(1, static_cast<int>(round_even(std::log2(1.0 / p)))); }

inline double cuckoo_bits_per_item(double p, int bucket_size = 4, double load = 0.955) {
    return std::ceil(std::log2(2 * bucket_size / p)) / load;
}

inline double lower_bound_bits_per_item(double p) { return std::log2(1.0 / p); }

inline int hll_precision(double rel_err) {
    return std::max(4, static_cast<int>(std::ceil(2 * std::log2(1.04 / rel_err))));
}
inline i64 hll_bytes(int p) { return (i64{1} << p) * 6 / 8; }

struct CmsDimensions {
    i64 width, depth;
};
inline CmsDimensions cms_dimensions(double eps, double delta) {
    return {static_cast<i64>(std::ceil(std::numbers::e / eps)), static_cast<i64>(std::ceil(std::log(1.0 / delta)))};
}

/// Bytes for people: "12.0 KiB", "1.5 TiB".
inline std::string human(double bytes) {
    if (bytes < 1024) return f("{:,.0f} B", bytes);
    std::string unit;
    for (const char* next : {"KiB", "MiB", "GiB", "TiB"}) {
        bytes /= 1024;
        unit = next;
        if (bytes < 1024) break;
    }
    return f("{:,.1f} {}", bytes, unit);
}

struct MemoryRow {
    std::string question, structure;
    double bytes;
    std::string error;  ///< what you give up
};
/// The memory of every structure of this folder at n items.
inline std::vector<MemoryRow> memory_table(double n = 1e9, double distinct_keys = 1e8) {
    const auto [w, d] = cms_dimensions(1e-6, 1e-3);
    return {
        {"membership", "exact set of 64-bit fingerprints (hash table, 50% load)", n * 8 * 2,
         "exact for keys; birthday collisions ~n^2/2^65"},
        {"membership", "Bloom filter, 1% FPR", n * bloom_bits_per_item(0.01) / 8, "1% false positives"},
        {"membership", "Bloom filter, 0.1% FPR", n * bloom_bits_per_item(0.001) / 8, "0.1% false positives"},
        {"membership", "cuckoo filter, ~0.1% FPR, deletes", n * cuckoo_bits_per_item(0.001) / 8,
         "0.1% FPR; inserts can fail near full"},
        {"membership", "information-theoretic floor, 0.1%", n * lower_bound_bits_per_item(0.001) / 8,
         "no structure can be smaller"},
        {"count distinct", "exact set of 64-bit hashes", n * 8 * 2, "exact"},
        {"count distinct", "HyperLogLog p=14 (Redis)", static_cast<double>(hll_bytes(14)), "0.81% standard error"},
        {"count distinct", "HyperLogLog p=18", static_cast<double>(hll_bytes(18)), "0.20% standard error"},
        {"frequency", f("exact hash map, {:,.0f} keys x (8 B key + 8 B count)", distinct_keys), distinct_keys * 16 * 2,
         "exact"},
        {"frequency", f("Count-Min eps=1e-6, delta=1e-3 ({:,} x {}, 4 B)", w, d), static_cast<double>(w * d * 4),
         f("overestimate <= {:,.0f} events w.p. 99.9%", n * 1e-6)},
        {"top-k", "Space-Saving, 10,000 counters (~48 B each)", 10'000 * 48, "every item above N/10,000 found"},
        {"similarity", "exact 4-word shingle sets, 200 shingles x 8 B", n * 200 * 8, "exact"},
        {"similarity", "MinHash 128 x 4 B per doc", n * 128 * 4, "J +- 0.044"},
        {"similarity", "SimHash 64-bit per doc", n * 8, "cosine angle, coarse"},
    };
}

}  // namespace probabilistic
