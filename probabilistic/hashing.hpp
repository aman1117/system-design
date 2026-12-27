#pragma once
/// @file
/// Hashing: the raw material of every sketch in this folder.
///
/// Every probabilistic data structure assumes a hash function that behaves like a random function:
/// each key maps to a uniform, independent-looking 64-bit number. This file builds the two hashes
/// the rest of the folder uses and the trick that turns one 128-bit hash into k "independent"
/// positions:
///
///   splitmix64(x)        a fast, well-mixed 64-bit integer hash (the finalizer of SplitMix64);
///                        used for integer keys, where speed matters (HLL over 10^6 items)
///   hash64(key, seed)    a 64-bit hash of any key: splitmix64 for integers, BLAKE2b for text;
///                        the same on every run and every machine, unlike std::hash
///   hash_pair(key)       two 64-bit hashes (h1, h2) from ONE hash call
///   kirsch_mitzenmacher  positions g_i = h1 + i*h2 mod m: k positions from two hashes
///                        (Kirsch & Mitzenmacher 2006) with no asymptotic loss in Bloom FPR
///
/// Key idea: never use std::hash for a sketch. The C++ standard only promises that its values stay
/// the same during one run of one program, and every library computes them differently, so a
/// sketch built by one program can be garbage in another. For integers it is usually the identity
/// (GCC, Clang), which is the opposite of "random-looking" on structured keys.
///
/// hashing.cpp measures how uniform each hash is.

#include <cmath>
#include <concepts>
#include <string>
#include <string_view>
#include <vector>

#include "common/fmt.hpp"
#include "common/hash.hpp"

namespace probabilistic {

using namespace lab;

/// What a sketch is asked about: an integer id or a piece of text (which is not copied, so it must
/// outlive the Key). Both convert silently: filter.add(42), filter.add("crawl.example/a").
struct Key {
    u64 id = 0;
    std::string_view text;
    bool is_text = false;

    template <std::integral I>
    Key(I v) : id(static_cast<u64>(v)) {}
    Key(std::string_view t) : text(t), is_text(true) {}
    Key(const std::string& t) : text(t), is_text(true) {}
    Key(const char* t) : text(t), is_text(true) {}
};

inline constexpr u64 GOLDEN64 = 0x9E3779B97F4A7C15;  ///< 2^64 divided by the golden ratio

/// Finalizer of SplitMix64 (Steele, Lea, Flood 2014): a bijection on 64-bit integers whose output
/// bits each depend on every input bit. Unsigned arithmetic wraps around at 2^64, as it should.
constexpr u64 splitmix64(u64 x) {
    x += GOLDEN64;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EB;
    return x ^ (x >> 31);
}

/// The per-seed constant XORed into integer keys.
constexpr u64 seed_mix(u64 seed) { return splitmix64(seed); }

/// The first `size` bytes of BLAKE2b, with the seed as its salt.
inline std::string seeded_digest(std::string_view text, std::size_t size, u64 seed) {
    return blake2b(text, size, /*key=*/"", /*salt=*/le_bytes(seed, 8));
}

/// A 64-bit hash of an integer or a text, the same in every process.
inline u64 hash64(Key key, u64 seed = 0) {
    if (key.is_text) return from_le(seeded_digest(key.text, 8, seed));
    return splitmix64(key.id ^ seed_mix(seed));
}

struct HashPair {
    u64 h1, h2;
};
/// Two 64-bit hashes from one call. h2 is forced odd so that, modulo a power of two, h1 + i*h2
/// visits distinct positions.
///
/// Note: h2 must be independent of h1 modulo m. An earlier version derived h2 by rotating h1 by 32
/// bits (one mix instead of two); the measured FPR of an 11,028-bit filter rose from the 0.46% its
/// fill ratio predicts to 0.62%, because h1 mod m and h2 mod m become linear functions of the same
/// two 32-bit halves.
inline HashPair hash_pair(Key key, u64 seed = 0) {
    u64 h1, h2;
    if (key.is_text) {
        const std::string digest = seeded_digest(key.text, 16, seed);
        h1 = from_le(digest.substr(0, 8));
        h2 = from_le(digest.substr(8));
    } else {
        h1 = splitmix64(key.id ^ seed_mix(seed));
        h2 = splitmix64(h1 ^ GOLDEN64);  // a second, independent mix (see the note above)
    }
    return {h1, h2 | 1};
}

/// Position number i of a key in [0, m): (h1 + i*h2) mod m. Both hashes are reduced first, because
/// h1 + i*h2 does not fit in 64 bits: the sum would wrap around at 2^64 and leave another remainder
/// than the formula, and than a reader written with big integers. (Exact while i*m < 2^64.)
constexpr u64 nth_position(HashPair h, int i, u64 m) { return (h.h1 % m + static_cast<u64>(i) * (h.h2 % m)) % m; }

/// k bit positions in [0, m) from two hashes: g_i = (h1 + i*h2) mod m.
inline std::vector<u64> kirsch_mitzenmacher(HashPair h, int k, u64 m) {
    std::vector<u64> positions;
    for (int i = 0; i < k; ++i) positions.push_back(nth_position(h, i, m));
    return positions;
}

/// P(at least one collision among n random `bits`-bit hashes) ~ 1 - exp(-n^2 / 2^(bits+1)):
/// there are n(n-1)/2 pairs and each collides with probability 2^-bits. expm1(x) is e^x - 1
/// without losing the digits of a tiny result.
inline double birthday_collision_probability(double n, int bits) {
    return -std::expm1(-n * (n - 1) / 2 / std::ldexp(1.0, bits));
}

/// Pearson's chi-square statistic of observed counts against a uniform expectation: the sum of
/// (count - expected)^2 / expected. About counts.size() - 1 for a fair hash, large for an unfair one.
inline double chi_square_uniform(const std::vector<i64>& counts) {
    double total = 0, chi = 0;
    for (const i64 c : counts) total += static_cast<double>(c);
    const double expected = total / static_cast<double>(counts.size());
    for (const i64 c : counts)
        chi += (static_cast<double>(c) - expected) * (static_cast<double>(c) - expected) / expected;
    return chi;
}

/// Upper critical value of chi-square with df degrees of freedom (Wilson-Hilferty); z = 3.09 is the
/// 0.1% tail, so a correct implementation fails 1 time in 1,000.
inline double chi_square_critical(int df, double z = 3.09) {
    const double a = 2.0 / (9.0 * df);
    return df * std::pow(1.0 - a + z * std::sqrt(a), 3);
}

/// How many hashes land in each of `buckets` buckets.
inline std::vector<i64> bucket_counts(const std::vector<u64>& hashes, u64 buckets) {
    std::vector<i64> counts(buckets);
    for (const u64 h : hashes) ++counts[h % buckets];
    return counts;
}

}  // namespace probabilistic
