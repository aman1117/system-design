/// Load factor, false-positive rate and deletes of a cuckoo filter.
///
///     ./run probabilistic/cuckoo
#include "probabilistic/cuckoo.hpp"

using namespace probabilistic;

int main() {
    CuckooFilter filter({.capacity = 1 << 16, .bucket_size = 4, .fingerprint_bits = 12, .seed = 1});
    const i64 n = fill_until_failure(filter);
    print("Cuckoo filter: {:,} buckets x {} slots x {}-bit fingerprints = {:.0f} KiB", filter.num_buckets, filter.b,
          filter.f, static_cast<double>(filter.size_bytes()) / 1024);
    print("  first failed insert after {:,} items: load factor {:.1%}", n, static_cast<double>(n) / filter.slots());

    // How many of the keys first, first + step, ... (below `last`) does the filter claim to hold?
    const auto claimed = [&](i64 first, i64 last, i64 step) {
        i64 hits = 0;
        for (i64 key = first; key < last; key += step) hits += filter.might_contain(key);
        return hits;
    };
    const i64 unseen = 1'000'000'000, queries = 200'000;
    print("  FPR measured {:.4%} (bound 2b/2^f = {:.4%}); {:.2f} bits/item",
          static_cast<double>(claimed(unseen, unseen + queries, 1)) / static_cast<double>(queries), filter.fpr_bound(),
          filter.bits_per_item());
    print("  false negatives over the {:,} inserted keys: {}", n, n - claimed(0, n, 1));

    for (i64 key = 0; key < n; key += 2) filter.remove(key);
    const i64 even = (n + 1) / 2, odd = n / 2;
    print("  after deleting every even key: {:.3%} of deleted keys still 'present' (false positives), {} odd keys lost",
          static_cast<double>(claimed(0, n, 2)) / static_cast<double>(even), odd - claimed(1, n, 2));

    for (const int b : {1, 2, 4, 8}) {
        CuckooFilter c({.capacity = 1 << 14, .bucket_size = b, .fingerprint_bits = 12, .seed = 2});
        const i64 fitted = fill_until_failure(c);
        print("  bucket size {}: max load factor {:.1%}", b, static_cast<double>(fitted) / c.slots());
    }
}
