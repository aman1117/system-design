#pragma once
/// @file
/// A Bloom filter from scratch: the per-SSTable filter that lets an LSM-tree skip files that cannot
/// contain a key (local copy; ../probabilistic/ has the full treatment of sketches).
///
/// Key idea: m bits, k hash functions. add(x) sets k bits; might_contain(x) answers "maybe" only if
/// all k bits are set. No false negatives, ever. False positives happen with probability
///
///     FPR ~= (1 - e^(-k n / m))^k,     smallest at k = (m / n) ln 2,   giving ~0.6185^(m/n)
///
/// so 10 bits per key buys ~0.8% false positives, whatever the key size. The k bit positions come
/// from one 128-bit blake2b digest split into two 64-bit halves h1, h2 and combined as h1 + i * h2
/// (Kirsch-Mitzenmacher double hashing): one hash call per key. The filter is stored on disk, so the
/// hash must give the same bits on every machine and in every run; std::hash does not promise that.
///
///     ./run storage_engines/bloom

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <string_view>
#include <vector>

#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"

namespace storage_engines {

using namespace lab;

struct TwoHashes {
    u64 h1, h2;
};
inline TwoHashes two_hashes(std::string_view key) {
    const std::string digest = blake2b(key, 16);
    const std::string_view d = digest;
    // The step h2 is made odd: then the positions are distinct when m is a power of two.
    return {from_le(d.substr(0, 8)), from_le(d.substr(8)) | 1};
}

/// The k with the lowest false-positive rate: (bits per key) * ln 2, rounded.
inline int optimal_k(double bits_per_key) {
    return static_cast<int>(std::max<i64>(1, round_even(bits_per_key * std::numbers::ln2)));
}

/// (1 - e^(-kn/m))^k: the textbook approximation.
inline double expected_fpr(i64 n, i64 m, int k) {
    return std::pow(1.0 - std::exp(-static_cast<double>(k * n) / static_cast<double>(m)), k);
}

class BloomFilter {
  public:
    BloomFilter(i64 m_bits, int k) : m(std::max<i64>(8, m_bits)), k(k), bits((m + 7) / 8) {}

    /// A filter for n keys; k = 0 picks the best number of hash functions.
    static BloomFilter for_capacity(i64 n, double bits_per_key, int k = 0) {
        const double m_bits = std::ceil(static_cast<double>(std::max<i64>(1, n)) * bits_per_key);
        return {static_cast<i64>(m_bits), k ? k : optimal_k(bits_per_key)};
    }

    void add(std::string_view key) {
        const auto [h1, h2] = two_hashes(key);
        for (int i = 0; i < k; ++i) {
            const u64 p = (h1 % m + i * (h2 % m)) % m;  // (h1 + i * h2) mod m that fits in 64 bits
            bits[p >> 3] |= static_cast<u8>(1 << (p & 7));
        }
        ++n;
    }

    /// True if all k bits at (h1 + i*h2) mod m (the same positions add() set) are 1.
    /// Must never return false for an added key (no false negatives); FPR ~ (1-e^(-kn/m))^k.
    /// README section 8; graded by storage_check section 1 (no false negatives, FPR vs formula,
    /// round-trip) and the LSM == dict lines of section 3.
    bool might_contain(std::string_view key) const {
        const auto [h1, h2] = two_hashes(key);
        for (int i = 0; i < k; ++i) {
            const u64 p = (h1 % m + i * (h2 % m)) % m;
            if (!(bits[p >> 3] & (1 << (p & 7)))) return false;
        }
        return true;
    }

    /// m (4 bytes), k (4), n (4), then the bits.
    std::string to_bytes() const {
        return le_bytes(m, 4) + le_bytes(k, 4) + le_bytes(n, 4) + std::string(bits.begin(), bits.end());
    }
    static BloomFilter from_bytes(std::string_view data) {
        BloomFilter bf(from_le(data.substr(0, 4)), static_cast<int>(from_le(data.substr(4, 4))));
        bf.n = from_le(data.substr(8, 4));
        const std::string_view stored = data.substr(12, bf.bits.size());
        std::copy(stored.begin(), stored.end(), bf.bits.begin());
        return bf;
    }

    u64 m;  ///< number of bits
    int k;  ///< hash functions
    std::vector<u8> bits;
    i64 n = 0;  ///< keys added
};

struct FprTest {
    double measured, formula;
    int k;
};
/// Insert n random keys, then probe `probes` keys that were never inserted.
inline FprTest measure_fpr(double bits_per_key, i64 n = 5000, i64 probes = 20000, i64 seed = 0, int k = 0) {
    Random rng(seed);
    BloomFilter bf = BloomFilter::for_capacity(n, bits_per_key, k);
    for (i64 i = 0; i < n; ++i) bf.add(f("in-{}-{}", i, rng.getrandbits(32)));
    i64 false_positives = 0;
    for (i64 i = 0; i < probes; ++i) false_positives += bf.might_contain(f("out-{}-{}", i, rng.getrandbits(32)));
    return {static_cast<double>(false_positives) / static_cast<double>(probes), expected_fpr(n, bf.m, bf.k), bf.k};
}

}  // namespace storage_engines
