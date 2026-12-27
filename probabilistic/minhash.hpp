#pragma once
/// @file
/// Similarity sketches: MinHash, LSH banding and SimHash for near-duplicate detection.
///
/// A web crawler fetches billions of pages and a large fraction are near-copies (mirrors,
/// boilerplate, the same article with a different ad). Comparing every pair is impossible (10^9
/// pages = 5 x 10^17 pairs). These sketches make "find everything similar to X" cost about the same
/// as a hash-table lookup.
///
/// Builds, from scratch:
///
///   shingles(text, w)           the set of w-word windows of a document, hashed to 64 bits
///   jaccard(A, B)               |A n B| / |A u B|, the exact similarity (the reference)
///   MinHash(num_perm)           for each of k random hash functions h_i (a_i x + b_i mod 2^61 - 1)
///                               keep min h_i over the set. P[min_i(A) == min_i(B)] = J(A, B)
///                               (Broder 1997), so the fraction of equal slots estimates J with
///                               standard error sqrt(J (1 - J) / k)
///   LSHIndex(bands b, rows r)   cut the k = b r signature into b bands of r rows; two docs become
///                               candidates if ANY band is identical. P(candidate) =
///                               1 - (1 - s^r)^b: an S-curve with threshold ~ (1/b)^(1/r)
///   simhash(features)           Charikar 2002: each feature votes +-w on each of 64 bits; the
///                               fingerprint is the sign vector. P(bit differs) = angle / pi, so
///                               near-duplicates differ in few bits (Google used 64-bit simhashes
///                               with Hamming distance <= 3)
///
/// Key idea: design a hash where SIMILAR inputs COLLIDE (locality-sensitive hashing), the opposite
/// of a cryptographic hash.
///
/// minhash.cpp prints MinHash accuracy, the LSH S-curve and SimHash distances.

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/random.hpp"
#include "common/text.hpp"
#include "probabilistic/hashing.hpp"

namespace probabilistic {

/// Every window of w consecutive words, as a 64-bit hash.
inline std::set<u64> shingles(const std::string& text, std::size_t w = 4) {
    const std::vector<std::string> words = split(lower(text));
    if (words.size() < w) return {hash64(join(words, " "))};
    std::set<u64> out;
    for (auto first = words.begin(); first + static_cast<std::ptrdiff_t>(w) <= words.end(); ++first)
        out.insert(hash64(join({first, first + static_cast<std::ptrdiff_t>(w)}, " ")));
    return out;
}

/// Shared items over all items; two empty sets count as identical.
inline double jaccard(const std::set<u64>& a, const std::set<u64>& b) {
    const auto shared = std::count_if(a.begin(), a.end(), [&](u64 x) { return b.contains(x); });
    const auto all = static_cast<std::ptrdiff_t>(a.size() + b.size()) - shared;
    return all == 0 ? 1.0 : static_cast<double>(shared) / static_cast<double>(all);
}

inline constexpr u64 MERSENNE61 = (1ULL << 61) - 1;  ///< a prime

/// a * b mod 2^61 - 1, for a, b < 2^61. The product needs 122 bits, so it is built from 32-bit
/// halves. Then 2^61 = 1 (mod p) does the division: whatever stands above bit 61 is simply added
/// to what stands below it.
constexpr u64 multiply_mod61(u64 a, u64 b) {
    const u64 a1 = a >> 32, a0 = a & 0xFFFFFFFF, b1 = b >> 32, b0 = b & 0xFFFFFFFF;
    const u64 middle = a1 * b0 + a0 * b1, low = a0 * b0;  // a b = a1 b1 2^64 + middle 2^32 + low
    const u64 sum = (a1 * b1 << 3) + (middle >> 29) + ((middle & 0x1FFFFFFF) << 32) + (low >> 61) + (low & MERSENNE61);
    return sum % MERSENNE61;
}
static_assert(multiply_mod61(MERSENNE61 - 1, MERSENNE61 - 1) == 1);  // (-1) (-1) = 1
static_assert(multiply_mod61(1ULL << 60, 2) == 1);                   // 2^61 = 1

using Signature = std::vector<u64>;

class MinHash {
  public:
    explicit MinHash(int num_perm = 128, u64 seed = 0) : k(num_perm) {
        Random rng(seed);
        for (int i = 0; i < k; ++i) {
            const i64 a = rng.randrange(1, MERSENNE61);
            coefficients.push_back({static_cast<u64>(a), static_cast<u64>(rng.randrange(MERSENNE61))});
        }
    }
    /// The smallest hash of the set under each of the k hash functions x -> (a x + b) mod p.
    Signature signature(const std::set<u64>& items) const {
        Signature sig;
        for (const auto& [a, b] : coefficients) {
            u64 smallest = MERSENNE61;
            for (const u64 x : items)
                smallest = std::min(smallest, (multiply_mod61(a, x & MERSENNE61) + b) % MERSENNE61);
            sig.push_back(smallest);
        }
        return sig;
    }
    /// The share of equal slots: an unbiased estimate of the Jaccard similarity.
    static double estimate(const Signature& a, const Signature& b) {
        int equal = 0;
        for (std::size_t i = 0; i < a.size(); ++i) equal += a[i] == b[i];
        return static_cast<double>(equal) / static_cast<double>(a.size());
    }

    int k;

  private:
    struct Coefficients {
        u64 a, b;
    };
    std::vector<Coefficients> coefficients;
};

inline double candidate_probability(double s, int bands, int rows) {
    return 1.0 - std::pow(1.0 - std::pow(s, rows), bands);
}

/// Similarity near which the S-curve is steepest, approximately (1/b)^(1/r).
inline double lsh_threshold(int bands, int rows) { return std::pow(1.0 / bands, 1.0 / rows); }

/// Do two signatures agree on all rows of at least one band?
inline bool any_band_equal(const Signature& a, const Signature& b, int bands, int rows) {
    for (int i = 0; i < bands; ++i)
        if (std::equal(a.begin() + i * rows, a.begin() + (i + 1) * rows, b.begin() + i * rows)) return true;
    return false;
}

class LSHIndex {
  public:
    LSHIndex(int bands, int rows) : b(bands), r(rows), tables(bands) {}

    void insert(const std::string& name, const Signature& sig) {
        if (static_cast<int>(sig.size()) < b * r) throw std::invalid_argument("signature shorter than bands * rows");
        for (int i = 0; i < b; ++i) tables[i][band_key(sig, i)].push_back(name);
    }
    /// Everything that shares a bucket with this signature in at least one band.
    std::set<std::string> query(const Signature& sig) const {
        std::set<std::string> out;
        for (int i = 0; i < b; ++i)
            if (const auto it = tables[i].find(band_key(sig, i)); it != tables[i].end())
                out.insert(it->second.begin(), it->second.end());
        return out;
    }

    int b, r;

  private:
    /// One hash for the r values of a band.
    u64 band_key(const Signature& sig, int band) const {
        std::string bytes;
        for (int i = band * r; i < (band + 1) * r; ++i) bytes += le_bytes(sig[i], 8);
        return hash64(bytes);
    }
    std::vector<std::unordered_map<u64, std::vector<std::string>>> tables;  ///< per band: band key -> documents
};

/// Features with their weights: here, the words of a text and how often each occurs.
using Features = Dict<std::string, i64>;
inline Features features(const std::string& text) { return tally(split(lower(text))); }

/// Charikar's SimHash of a {feature: weight} map: returns a `bits`-bit fingerprint. Each feature
/// adds +weight to position i if bit i of hash64(feature) is 1, else -weight; bit i of the output
/// is 1 iff that total is > 0. Pure function, so P(bit differs) = angle/pi. README section 10.
/// Graded by probabilistic_check.cpp section 8: "SimHash: fraction of differing bits ~ angle / pi".
inline u64 simhash(const Features& feats, int bits = 64) {
    std::vector<i64> votes(bits);
    for (const auto& [feature, weight] : feats) {
        const u64 h = hash64(feature);
        for (int i = 0; i < bits; ++i) votes[i] += h >> i & 1 ? weight : -weight;
    }
    u64 out = 0;
    for (int i = 0; i < bits; ++i)
        if (votes[i] > 0) out |= 1ULL << i;
    return out;
}

/// How many bits differ.
inline int hamming(u64 a, u64 b) { return std::popcount(a ^ b); }

/// Cosine of the angle between two feature vectors: 1 = same direction, 0 = nothing in common.
inline double cosine(const Features& a, const Features& b) {
    double dot = 0, aa = 0, bb = 0;
    for (const auto& [word, w] : a) {
        dot += static_cast<double>(w * b.get(word));
        aa += static_cast<double>(w * w);
    }
    for (const auto& [word, w] : b) bb += static_cast<double>(w * w);
    return dot / (std::sqrt(aa) * std::sqrt(bb));
}
/// The share of SimHash bits that should differ: angle / pi. (Rounding can push a cosine just above 1.)
inline double expected_bit_difference(const Features& a, const Features& b) {
    return std::acos(std::min(1.0, cosine(a, b))) / std::numbers::pi;
}

/// Synthetic text: words drawn from a Zipf-like vocabulary, so documents share common words (like
/// real text) but rarely share 4-word windows unless copied.
inline std::string random_document(Random& rng, int n_words = 200, int vocab = 5000) {
    std::vector<std::string> words;
    for (int i = 0; i < n_words; ++i)
        words.push_back("w" + std::to_string(static_cast<int>(std::pow(vocab, rng.random()))));
    return join(words, " ");
}

/// A near-duplicate: replace `edits` random words.
inline std::string mutate(const std::string& text, int edits, Random& rng) {
    std::vector<std::string> words = split(text);
    for (int i = 0; i < edits; ++i) {
        const std::string word = "x" + std::to_string(rng.randrange(1'000'000));
        words[rng.randrange(static_cast<i64>(words.size()))] = word;
    }
    return join(words, " ");
}

/// Two sets of random 64-bit integers with Jaccard exactly round(s * size) / size, where `size` is
/// the size of their union.
inline std::pair<std::set<u64>, std::set<u64>> set_pair_with_jaccard(double s, int size, Random& rng) {
    std::vector<u64> pool;
    for (int i = 0; i < size; ++i) pool.push_back(rng.getrandbits(64));
    const auto shared_end = pool.begin() + round_even(s * size);
    const auto half = shared_end + (pool.end() - shared_end) / 2;
    std::set<u64> a(pool.begin(), half), b(pool.begin(), shared_end);
    b.insert(half, pool.end());
    return {a, b};
}

}  // namespace probabilistic
