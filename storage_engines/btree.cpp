/// The B+tree of btree.hpp in numbers: fill factor and height after random inserts and after a bulk
/// load, page reads per get with and without a buffer pool, pages written per insert, and the height
/// formula for a billion keys.
///
///     ./run storage_engines/btree
#include "storage_engines/btree.hpp"

#include "common/random.hpp"
#include "common/text.hpp"

using namespace storage_engines;

using Tree = BPlusTree<i64, i64>;

int main() {
    Random rng(0);
    const std::vector<i64> keys = rng.sample_indices(1'000'000'000, 200000);
    Tree t({.order = 64});
    for (const i64 k : keys) t.put(k, k);
    const TreeStats s = t.stats();
    print(
        "200,000 random inserts, order 64: height {}, {:,} pages, leaf fill {:.1%} (theory for random inserts: ln 2 = "
        "69.3%), avg fan-out {:.1f}",
        s.height, s.pages, s.leaf_fill, s.avg_fanout);

    std::vector<Tree::Item> items;
    for (const i64 k : keys) items.emplace_back(k, k);
    std::sort(items.begin(), items.end());
    const TreeStats sb = Tree::bulk_load(items, 64).stats();
    print("bulk load of the same keys: height {}, {:,} pages, leaf fill {:.1%}", sb.height, sb.pages, sb.leaf_fill);

    t.page_reads = 0;
    for (int i = 0; i < 1000; ++i) t.get(keys[i]);
    print("1,000 gets, no buffer pool: {:.2f} page reads per get (= height)", static_cast<double>(t.page_reads) / 1000);

    Tree c({.order = 64, .cache_pages = 200});
    for (const i64 k : keys) c.put(k, k);
    c.page_reads = 0;
    for (const i64 k : rng.sample(keys, 5000)) c.get(k);
    print("with a 200-page LRU buffer pool ({:.1%} of the tree): {:.2f} page reads per get",
          200.0 / static_cast<double>(c.stats().pages), static_cast<double>(c.page_reads) / 5000);

    Tree w({.order = 64});
    for (int i = 0; i < 50000; ++i) w.put(keys[i], keys[i]);
    w.pages_written_inplace = w.pages_written_cow = 0;
    for (int i = 50000; i < 60000; ++i) w.put(keys[i], keys[i]);
    print("pages written per insert at height {}: in-place {:.2f}, copy-on-write {:.2f}", w.height(),
          static_cast<double>(w.pages_written_inplace) / 10000, static_cast<double>(w.pages_written_cow) / 10000);

    print("\nheight for 1 billion keys (100 keys per leaf):");
    for (const int fanout : {16, 100, 500, 1000})
        print("  fan-out {:>4}: {} levels", fanout, height_formula(1e9, fanout, 100));
    const std::vector<std::string> errors = t.check_invariants();
    print("invariants after all of this: {}", errors.empty() ? "all hold" : join(errors, "; "));
}
