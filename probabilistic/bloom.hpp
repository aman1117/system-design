#pragma once
/// @file
/// Bloom filters: "definitely not in the set" or "probably in the set" in ~10 bits per item.
///
/// Builds three filters from scratch, and a broken one:
///
///   BloomFilter          m bits, k hash positions per item (Kirsch-Mitzenmacher double hashing);
///                        add / might_contain; sizing from (n, target FPR); the expected FPR
///                        formula (1 - e^(-kn/m))^k; cardinality estimate from the fill ratio;
///                        union by OR
///   CountingBloomFilter  4-bit saturating counters instead of bits, so items can be removed
///   ScalableBloomFilter  a growing chain of filters with geometrically tighter FPRs (Almeida et
///                        al. 2007) for when you don't know n in advance
///   BrokenBloomFilter    the negative control: a classic bug (the same hash for all k positions),
///                        which silently turns k = 7 into k = 1
///
/// FPR = false-positive rate: how often an item that was never added gets a "yes".
///
/// Key idea: a Bloom filter never says "no" to an item it has seen (no false negatives), and says
/// "yes" to an unseen item with probability p = (1 - e^(-kn/m))^k. Choosing k = (m/n) ln 2
/// minimizes p, giving m/n = -ln p / (ln 2)^2 = 1.44 log2(1/p) bits per item: 9.6 bits for 1%,
/// 14.4 bits for 0.1%, whatever the size of the items.
///
/// bloom.cpp prints the sizing table and measured vs predicted FPR.

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <vector>

#include "probabilistic/hashing.hpp"

namespace probabilistic {

struct FilterSize {
    u64 m;  ///< bits
    int k;  ///< hash positions per item
};

/// (m bits, k hashes) for n items at a target false-positive rate.
inline FilterSize optimal_parameters(i64 n, double fpr) {
    const double ln2 = std::numbers::ln2, items = static_cast<double>(n);
    const double m = std::ceil(-items * std::log(fpr) / (ln2 * ln2));
    return {static_cast<u64>(m), std::max(1, static_cast<int>(round_even(m / items * ln2)))};
}

/// P(false positive) after n inserts: every one of the k probed bits is already set.
inline double expected_fpr(i64 n, FilterSize size) {
    return std::pow(1.0 - std::exp(-static_cast<double>(size.k) * static_cast<double>(n) / static_cast<double>(size.m)),
                    size.k);
}

class BloomFilter {
  public:
    explicit BloomFilter(FilterSize size, u64 seed = 0) : m(size.m), k(size.k), seed(seed), bits((m + 7) / 8) {}
    static BloomFilter for_capacity(i64 n, double fpr, u64 seed = 0) {
        return BloomFilter(optimal_parameters(n, fpr), seed);
    }

    std::vector<u64> positions(Key item) const { return kirsch_mitzenmacher(hash_pair(item, seed), k, m); }

    void add(Key item) {
        const HashPair h = hash_pair(item, seed);
        for (int i = 0; i < k; ++i) set_bit(nth_position(h, i, m));
        ++count;
    }

    /// Membership query: true if all k bits (h1 + i*h2) mod m for i in 0..k-1 are set. Must use
    /// exactly the positions add() sets (same seed, Kirsch-Mitzenmacher double hashing) and never
    /// return false for an added item; read-only, no side effects.
    /// README section 3. Graded by probabilistic_check.cpp section 2: "no false negatives over
    /// 15,000 inserted keys", "measured FPR within 4 sigma ...", "scalable Bloom: ...".
    bool might_contain(Key item) const {
        const HashPair h = hash_pair(item, seed);
        for (int i = 0; i < k; ++i)
            if (!bit(nth_position(h, i, m))) return false;  // one clear bit is proof of absence
        return true;
    }

    i64 bits_set() const {
        i64 n = 0;
        for (const u8 byte : bits) n += std::popcount(byte);
        return n;
    }
    /// Invert the fill ratio: E[bits set] = X = m (1 - e^(-kn/m))  =>  n ~ -(m/k) ln(1 - X/m).
    double estimated_count() const {
        if (fill_ratio() >= 1) return std::numeric_limits<double>::infinity();
        return -static_cast<double>(m) / k * std::log(1.0 - fill_ratio());
    }
    /// FPR implied by the actual fill ratio (what a monitoring endpoint should report).
    double current_fpr() const { return std::pow(fill_ratio(), k); }

    /// The filter of both sets together: OR the bits.
    BloomFilter union_with(const BloomFilter& other) const {
        if (m != other.m || k != other.k || seed != other.seed)
            throw std::invalid_argument("can only OR filters with identical m, k and seed");
        BloomFilter out = *this;
        for (std::size_t i = 0; i < bits.size(); ++i) out.bits[i] |= other.bits[i];
        out.count += other.count;
        return out;
    }
    i64 size_bytes() const { return static_cast<i64>(bits.size()); }

    u64 m;
    int k;
    u64 seed;
    std::vector<u8> bits;  ///< 8 bits per byte
    i64 count = 0;         ///< calls of add()

  protected:
    bool bit(u64 p) const { return bits[p / 8] >> (p % 8) & 1; }
    void set_bit(u64 p) { bits[p / 8] |= static_cast<u8>(1 << (p % 8)); }
    double fill_ratio() const { return static_cast<double>(bits_set()) / static_cast<double>(m); }
};

/// Negative control: the loop forgets to vary the hash, so all k positions coincide.
///
/// The filter still has no false negatives, looks fine in a unit test with a few items, and has
/// the FPR of a k = 1 filter: 1 - e^(-n/m) instead of (1 - e^(-kn/m))^k.
class BrokenBloomFilter : public BloomFilter {
  public:
    using BloomFilter::BloomFilter;

    std::vector<u64> positions(Key item) const { return std::vector<u64>(k, hash64(item, seed) % m); }
    void add(Key item) {
        for (const u64 p : positions(item)) set_bit(p);
        ++count;
    }
    bool might_contain(Key item) const {
        const std::vector<u64> ps = positions(item);
        return std::all_of(ps.begin(), ps.end(), [&](u64 p) { return bit(p); });
    }
};

/// Bloom filter with a small counter per cell, so remove() is possible.
///
/// Counters are 4 bits (max 15) as in Fan et al. (2000); a counter that reaches 15 sticks there
/// forever (decrementing it could create a false negative later). Costs 4x the memory of a plain
/// Bloom filter for the same FPR.
class CountingBloomFilter {
  public:
    static constexpr u8 MAX = 15;

    explicit CountingBloomFilter(FilterSize size, u64 seed = 0) : m(size.m), k(size.k), seed(seed), counters(m) {}

    std::vector<u64> positions(Key item) const { return kirsch_mitzenmacher(hash_pair(item, seed), k, m); }

    void add(Key item) {
        for (const u64 p : positions(item))
            if (counters[p] < MAX && ++counters[p] == MAX) ++saturated;
    }
    /// Remove an item that WAS added. Removing a never-added item corrupts the filter (it can
    /// create false negatives), so we refuse when the filter says "absent".
    bool remove(Key item) {
        if (!might_contain(item)) return false;
        for (const u64 p : positions(item))
            if (counters[p] < MAX) --counters[p];
        return true;
    }
    bool might_contain(Key item) const {
        const std::vector<u64> ps = positions(item);
        return std::all_of(ps.begin(), ps.end(), [&](u64 p) { return counters[p] > 0; });
    }
    i64 size_bytes() const { return static_cast<i64>((m + 1) / 2); }  ///< what 4-bit packing would take

    u64 m;
    int k;
    u64 seed;
    std::vector<u8> counters;  ///< one byte per counter for clarity; real ones pack 2 per byte
    i64 saturated = 0;         ///< counters stuck at MAX
};

/// (m, k) whose at-capacity expected FPR, after rounding k to an integer, is <= fpr.
///
/// optimal_parameters assumes the real-valued k* = (m/n) ln 2; rounding k (6.64 -> 7) moves the
/// filter off the optimum and its FPR slightly above the target. Grow m until the formula,
/// evaluated with the integer k, meets the target.
inline FilterSize parameters_meeting(i64 n, double fpr) {
    FilterSize size = optimal_parameters(n, fpr);
    while (expected_fpr(n, size) > fpr) size.m += std::max<u64>(1, size.m / 1000);
    return size;
}

/// A chain of Bloom filters: filter i has capacity c * growth^i and FPR p0 * r^i.
///
/// Each sub-filter is sized so that its expected FPR when full (with the integer k it really uses)
/// is at most p0 r^i. A query checks every filter, so the chain's EXPECTED FPR is at most
/// 1 - prod(1 - p_i) <= sum_i p0 r^i = p0 / (1 - r) = the target. It is a bound on the
/// expectation, not on every measurement: a finite set of queries (or one unlucky set of hashes)
/// can measure above it by sampling noise, about sqrt(bound / n_queries).
class ScalableBloomFilter {
  public:
    struct Options {
        i64 initial_capacity = 1000;
        double fpr = 0.01;
        i64 growth = 2;
        double tightening = 0.5;  ///< r
        u64 seed = 0;
    };
    explicit ScalableBloomFilter(Options options)
        : o(options), p0(o.fpr * (1 - o.tightening)) {  // so that the whole chain's expected FPR stays <= fpr
        grow();
    }

    void add(Key item) {
        if (might_contain(item)) return;
        if (filters.back().count >= capacities.back()) grow();
        filters.back().add(item);
    }
    bool might_contain(Key item) const {
        return std::any_of(filters.begin(), filters.end(), [&](const BloomFilter& f) { return f.might_contain(item); });
    }
    /// Upper bound on the EXPECTED FPR: every sub-filter treated as full.
    double fpr_bound() const {
        double all_say_no = 1.0;
        for (const double p : full_fprs) all_say_no *= 1.0 - p;
        return 1.0 - all_say_no;
    }
    i64 size_bytes() const {
        i64 n = 0;
        for (const BloomFilter& f : filters) n += f.size_bytes();
        return n;
    }

    Options o;
    double p0;
    std::vector<BloomFilter> filters;
    std::vector<i64> capacities;
    std::vector<double> full_fprs;  ///< expected FPR of each sub-filter at capacity, from its real (m, k)

  private:
    void grow() {
        const auto i = filters.size();
        const i64 capacity = i == 0 ? o.initial_capacity : capacities.back() * o.growth;
        const FilterSize size = parameters_meeting(capacity, p0 * std::pow(o.tightening, i));
        filters.emplace_back(size, o.seed + i);
        capacities.push_back(capacity);
        full_fprs.push_back(expected_fpr(capacity, size));
    }
};

/// Fraction of never-inserted integer keys the filter claims to contain.
template <class Filter>
double measure_fpr(const Filter& filter, i64 n_queries, i64 offset = 1'000'000'000) {
    i64 hits = 0;
    for (i64 q = offset; q < offset + n_queries; ++q) hits += filter.might_contain(q);
    return static_cast<double>(hits) / static_cast<double>(n_queries);
}

}  // namespace probabilistic
