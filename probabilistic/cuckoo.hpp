#pragma once
/// @file
/// Cuckoo filter: a Bloom-filter alternative that supports deletion (Fan et al., CoNEXT 2014).
///
/// Builds a cuckoo filter from scratch:
///
///   - a table of 2^q buckets, each holding up to b = 4 small fingerprints (f bits each)
///   - partial-key cuckoo hashing: an item with fingerprint fp lives in bucket i1 = h(x) or
///     i2 = i1 XOR h(fp). Because i1 = i2 XOR h(fp), you can find the OTHER bucket of a stored
///     fingerprint without knowing the original item, which is what lets you kick it out
///   - insert: put fp in i1 or i2 if either has room; otherwise evict a random resident, move it
///     to its alternate bucket, repeat (up to 500 kicks); one homeless fingerprint is kept in a
///     "victim" slot so a failed insert never creates a false negative
///   - lookup: fp in bucket i1 or i2 (2 cache lines, whatever the FPR; Bloom needs k)
///   - remove: take one copy of fp out of i1 or i2
///
/// Key idea: a false positive needs one of the 2b fingerprints in the two candidate buckets to
/// equal yours, so FPR <= 2b / 2^f. With b = 4 and f = 12 that is 0.2%, at f / load =
/// 12 / 0.955 = 12.6 bits per item (a Bloom filter needs 12.9 bits for 0.2%).
///
/// The catch: deleting an item that was never inserted can remove someone else's fingerprint (a
/// false negative). Only delete what you know you added.
///
/// cuckoo.cpp measures load factor, FPR and deletes.

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <vector>

#include "common/random.hpp"
#include "probabilistic/hashing.hpp"

namespace probabilistic {

class CuckooFilter {
  public:
    struct Options {
        i64 capacity;  ///< items to make room for; the table is rounded up to 2^q buckets
        int bucket_size = 4;
        int fingerprint_bits = 12;
        int max_kicks = 500;
        u64 seed = 0;
    };
    struct Victim {
        u64 bucket;
        u32 fingerprint;
    };

    explicit CuckooFilter(Options o)
        : num_buckets(1), b(o.bucket_size), f(o.fingerprint_bits), max_kicks(o.max_kicks), seed(o.seed), rng(o.seed) {
        while (static_cast<i64>(num_buckets) * b < o.capacity)
            num_buckets *= 2;  // a power of two, so XOR stays in range
        buckets.resize(num_buckets);
    }

    /// False when the item could not be placed properly: the filter is full. (The fingerprint that
    /// lost its place waits in `victim`; every later insert is refused.)
    bool insert(Key item) {
        if (victim) return false;  // full: a real system would now resize (rebuild into 2x buckets)
        ++count;                   // from here on the item is stored: in a bucket, or as the victim
        auto [fp, i1, i2] = locate(item);
        if (put(i1, fp) || put(i2, fp)) return true;

        u64 i = rng.choice(std::array{i1, i2});
        for (int kick = 0; kick < max_kicks; ++kick) {
            std::swap(fp, buckets[i][rng.randrange(b)]);  // evict a resident
            i = other_bucket(i, fp);                      // it moves to its other bucket
            if (put(i, fp)) return true;
        }
        victim = Victim{i, fp};  // still findable by lookups, so no false negative
        return false;
    }

    bool might_contain(Key item) const {
        const auto [fp, i1, i2] = locate(item);
        return holds(buckets[i1], fp) || holds(buckets[i2], fp) || is_victim(fp, i1, i2);
    }

    /// Remove one copy of the item's fingerprint; false if there is none.
    bool remove(Key item) {
        const auto [fp, i1, i2] = locate(item);
        for (const u64 i : {i1, i2})
            if (const auto at = std::find(buckets[i].begin(), buckets[i].end(), fp); at != buckets[i].end()) {
                buckets[i].erase(at);
                --count;
                rehouse_victim();
                return true;
            }
        if (!is_victim(fp, i1, i2)) return false;
        victim.reset();
        --count;
        return true;
    }

    double slots() const { return static_cast<double>(num_buckets) * b; }
    double load_factor() const { return static_cast<double>(count) / slots(); }
    /// Upper bound on FPR: 2b fingerprints are compared, each matches with probability 2^-f.
    double fpr_bound() const { return 1.0 - std::pow(1.0 - std::ldexp(1.0, -f), 2 * b); }
    i64 size_bytes() const { return static_cast<i64>(num_buckets) * b * f / 8; }
    double bits_per_item() const { return slots() * f / static_cast<double>(std::max<i64>(1, count)); }

    u64 num_buckets;
    int b;  ///< slots per bucket
    int f;  ///< bits per fingerprint
    int max_kicks;
    u64 seed;
    std::vector<std::vector<u32>> buckets;
    i64 count = 0;
    std::optional<Victim> victim;  ///< the one fingerprint that could not be placed

  private:
    struct Home {
        u32 fp;
        u64 i1, i2;
    };
    Home locate(Key item) const {
        const u64 h = hash64(item, seed);
        // 0 would be indistinguishable from an empty slot in a packed table, so it becomes 1.
        const u32 fp = std::max<u32>(1, static_cast<u32>(h >> 32) & static_cast<u32>((1ULL << f) - 1));
        const u64 i1 = h & (num_buckets - 1);
        return {fp, i1, other_bucket(i1, fp)};
    }
    u64 other_bucket(u64 i, u32 fp) const { return (i ^ splitmix64(fp)) & (num_buckets - 1); }

    /// Use a free slot of bucket i, if there is one.
    bool put(u64 i, u32 fp) {
        if (static_cast<int>(buckets[i].size()) >= b) return false;
        buckets[i].push_back(fp);
        return true;
    }
    static bool holds(const std::vector<u32>& bucket, u32 fp) {
        return std::find(bucket.begin(), bucket.end(), fp) != bucket.end();
    }
    bool is_victim(u32 fp, u64 i1, u64 i2) const {
        return victim && victim->fingerprint == fp && (victim->bucket == i1 || victim->bucket == i2);
    }
    /// A slot has just become free: try to give the homeless fingerprint a place.
    void rehouse_victim() {
        if (!victim) return;
        const auto [i, fp] = *victim;
        if (put(i, fp) || put(other_bucket(i, fp), fp)) victim.reset();
    }

    Random rng;
};

/// Insert distinct integer keys until the first failed insert; return how many fit.
inline i64 fill_until_failure(CuckooFilter& filter, i64 start = 0) {
    i64 key = start;
    while (filter.insert(key)) ++key;
    return key - start;
}

}  // namespace probabilistic
