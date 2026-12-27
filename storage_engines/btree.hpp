#pragma once
/// @file
/// A B+tree from scratch: the index structure inside InnoDB, PostgreSQL, SQLite, SQL Server, LMDB
/// and almost every file system.
///
/// Key idea: a balanced tree of fixed-size *pages*. Internal pages hold up to `order - 1` separator
/// keys and `order` child pointers; leaves hold the keys and values and are linked left to right for
/// range scans. Because a page is wide (a 16 KB InnoDB page holds hundreds of separators), the tree
/// is very shallow:
///
///     height ~= ceil(log_fanout(N / keys_per_leaf)) + 1      1 billion keys, fan-out 500: 4 levels
///
/// so a point lookup is `height` page reads, and with the internal pages cached in RAM (they are a
/// tiny fraction of the tree) it is ONE disk read. Updates are in place: find the leaf, change it,
/// and split a full page into two half-full ones (pushing a separator up), or merge/borrow when a
/// page drops below half full on delete. In-place updates are what make B-trees need a WAL (redo)
/// and torn-page protection, and what make each small update rewrite a whole page (write
/// amplification = page size / record size, before the WAL).
///
/// Two write models are counted per operation:
///     in-place       the pages actually modified (leaf, plus split/merge pages and their parent)
///     copy-on-write  never overwrite: every modified page AND all its ancestors up to the root get
///                    new copies (LMDB, btrfs). Costs `height` page writes per update but needs no
///                    WAL: the new root pointer is the atomic commit, old roots are free snapshots.
///
///     ./run storage_engines/btree

#include <algorithm>
#include <cmath>
#include <deque>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"

namespace storage_engines {

using namespace lab;

struct BTreeOptions {
    int order = 64;       ///< most children of an internal page (its fan-out)
    int cache_pages = 0;  ///< size of the buffer pool; 0 = no pool, every visit is a disk read
    i64 page_bytes = 4096;
    bool pin_internal = false;  ///< internal pages always in RAM (they are ~1-2% of the pages)
};

struct TreeStats {
    i64 keys = 0;
    int height = 0;
    i64 pages = 0, leaves = 0, internal = 0;
    double leaf_fill = 0;   ///< average share of a leaf that is used
    double avg_fanout = 0;  ///< average number of children of an internal page
};

/// Pages refer to each other by page id, as on disk. Names that start with an underscore are
/// internal steps, not part of the tree's interface.
template <class K, class V>
class BPlusTree {
  public:
    using Item = std::pair<K, V>;
    struct Page {
        int id = 0;
        bool leaf = true;
        std::vector<K> keys;
        std::vector<int> children;  ///< internal: page ids, one more than there are keys
        std::vector<V> values;      ///< leaf: aligned with keys
        int next = -1;              ///< leaf: its right sibling
    };

    explicit BPlusTree(BTreeOptions options = {})
        : opt(options), max_keys(opt.order - 1), min_keys((opt.order - 1) / 2) {
        if (opt.order < 3) throw std::invalid_argument("order must be >= 3");
        root = _new(true).id;
    }
    virtual ~BPlusTree() = default;
    BPlusTree(const BPlusTree&) = default;
    BPlusTree& operator=(const BPlusTree&) = default;

    // ---- reads
    std::optional<V> get(const K& key) {
        const Page& leaf = _find_leaf(key);
        const std::size_t i = _position(leaf, key);
        if (i < leaf.keys.size() && leaf.keys[i] == key) return leaf.values[i];
        return std::nullopt;
    }

    /// All (key, value) with lo <= key <= hi: one descent, then follow the leaf links.
    std::vector<Item> range(const K& lo, const K& hi) {
        std::vector<Item> out;
        const Page* leaf = &_find_leaf(lo);
        for (std::size_t i = _position(*leaf, lo);; i = 0) {
            for (; i < leaf->keys.size(); ++i) {
                if (leaf->keys[i] > hi) return out;
                out.emplace_back(leaf->keys[i], leaf->values[i]);
            }
            if (leaf->next < 0) return out;
            leaf = &_visit(leaf->next);
        }
    }

    // ---- writes
    void put(const K& key, const V& value) {
        _begin();
        if (const std::optional<Split> split = _insert(root, key, value)) {  // the root was split: one more level
            Page& top = _new(false);
            top.keys = {split->separator}, top.children = {root, split->right};
            root = top.id;
            _touch(top);
        }
        _end();
    }
    /// False if the key is not there.
    bool erase(const K& key) {
        _begin();
        const bool found = _erase(root, key);
        if (!page(root).leaf && page(root).keys.empty())
            root = page(root).children[0];  // the tree shrinks from the top
        _end();
        return found;
    }

    /// End a copy-on-write transaction: each page it touched is copied once, however many updates in
    /// the transaction touched it. Returns the pages written.
    i64 cow_commit() { return std::ssize(std::exchange(cow_transaction_, {})); }
    /// Write back every dirty page once (what a buffer pool does periodically). Returns how many.
    i64 checkpoint() { return std::ssize(std::exchange(dirty, {})); }

    /// Build bottom-up from sorted items: leaves packed to `fill`, no splits at all. This is how
    /// CREATE INDEX on existing data works, and why it beats N inserts.
    static BPlusTree bulk_load(const std::vector<Item>& items, int order = 64, double fill = 1.0) {
        BPlusTree t(BTreeOptions{.order = order});
        const auto filled = [&](int most, int least) { return std::clamp(static_cast<int>(most * fill), least, most); };
        std::vector<int> level;
        std::size_t at = 0;
        for (const std::size_t n : _group_sizes(items.size(), filled(t.max_keys, t.min_keys), t.min_keys)) {
            Page& leaf = level.empty() ? t.page(t.root) : t._new(true);  // an empty tree already has one leaf
            for (const std::size_t end = at + n; at < end; ++at)
                leaf.keys.push_back(items[at].first), leaf.values.push_back(items[at].second);
            if (!level.empty()) t.page(level.back()).next = leaf.id;
            level.push_back(leaf.id);
        }
        t.size = std::ssize(items);
        while (level.size() > 1) {  // one internal level on top of the last
            std::vector<int> parents;
            at = 0;
            for (const std::size_t n : _group_sizes(level.size(), filled(order, t.min_keys + 1), t.min_keys + 1)) {
                Page& parent = t._new(false);
                parent.children.assign(level.begin() + at, level.begin() + at + n);
                for (std::size_t c = 1; c < n; ++c) parent.keys.push_back(t._smallest_key(parent.children[c]));
                parents.push_back(parent.id);
                at += n;
            }
            level = parents;
        }
        t.root = level[0];
        return t;
    }

    // ---- shape and health
    int height() const {
        int h = 1;
        for (int p = root; !page(p).leaf; p = page(p).children[0]) ++h;
        return h;
    }
    TreeStats stats() const {
        TreeStats s{.keys = size, .height = height()};
        i64 leaf_keys = 0, children = 0;
        std::vector<int> todo = {root};
        while (!todo.empty()) {
            const Page& p = page(todo.back());
            todo.pop_back();
            if (p.leaf) {
                ++s.leaves;
                leaf_keys += std::ssize(p.keys);
            } else {
                ++s.internal;
                children += std::ssize(p.children);
                todo.insert(todo.end(), p.children.begin(), p.children.end());
            }
        }
        s.pages = s.leaves + s.internal;
        s.leaf_fill = static_cast<double>(leaf_keys) / static_cast<double>(s.leaves * max_keys);
        if (s.internal) s.avg_fanout = static_cast<double>(children) / static_cast<double>(s.internal);
        return s;
    }

    /// The violated invariants (none = healthy tree): keys sorted and inside the range their parent
    /// promises, pages between half full and full, all leaves at one depth and linked in key order.
    std::vector<std::string> check_invariants() const {
        std::vector<std::string> errors;
        std::set<int> leaf_depths;
        std::vector<K> in_order, chain;
        _check_page(root, nullptr, nullptr, 1, errors, leaf_depths, in_order);
        if (leaf_depths.size() > 1) errors.push_back(f("leaves at different depths {}", leaf_depths));
        int p = root;
        while (!page(p).leaf) p = page(p).children[0];
        for (; p >= 0; p = page(p).next) chain.insert(chain.end(), page(p).keys.begin(), page(p).keys.end());
        if (chain != in_order) errors.push_back("leaf chain != in-order traversal");
        if (std::ssize(in_order) != size) errors.push_back(f("size {} != {} keys in leaves", size, in_order.size()));
        return errors;
    }

    const Page& page(int id) const { return pages_[id]; }
    Page& page(int id) { return pages_[id]; }

    BTreeOptions opt;
    int max_keys, min_keys;  ///< of every page except the root
    int root = 0;
    i64 size = 0;         ///< number of keys
    i64 page_reads = 0;   ///< physical reads (buffer-pool misses)
    i64 page_visits = 0;  ///< logical page accesses
    i64 splits = 0, merges = 0;
    std::unordered_set<int> dirty;  ///< pages modified since the last checkpoint
    i64 pages_written_inplace = 0, pages_written_cow = 0;

  protected:
    struct Split {
        K separator;
        int right;  ///< the new page: everything >= separator
    };

    // ---- page "I/O"
    Page& _new(bool leaf) {
        Page& p = pages_.emplace_back();
        p.id = static_cast<int>(pages_.size()) - 1, p.leaf = leaf;
        return p;
    }
    /// Access a page through the buffer pool; count a disk read if it is not there.
    Page& _visit(int id) {
        Page& p = page(id);
        ++page_visits;
        if (opt.pin_internal && !p.leaf) return p;
        if (opt.cache_pages > 0) {
            const bool hit = pool_.contains(id);
            pool_[id] = true;
            pool_.move_to_end(id);  // most recently used
            if (hit) return p;
            if (std::ssize(pool_) > opt.cache_pages) pool_.pop_front();  // evict the least recently used
        }
        ++page_reads;
        return p;
    }
    void _touch(const Page& p) {
        touched_.insert(p.id);
        dirty.insert(p.id);
    }
    void _begin() { touched_.clear(), path_.clear(); }
    void _end() {
        pages_written_inplace += std::ssize(touched_);
        if (touched_.empty()) return;
        // Copy-on-write: every modified page and every ancestor on the path gets a new copy.
        std::unordered_set<int> copied = touched_;
        copied.insert(path_.begin(), path_.end());
        pages_written_cow += std::ssize(copied);
        cow_transaction_.insert(copied.begin(), copied.end());
    }

    /// Position of the first key >= `key` in a page.
    static std::size_t _position(const Page& p, const K& key) {
        return std::lower_bound(p.keys.begin(), p.keys.end(), key) - p.keys.begin();
    }
    /// The child that covers `key`: a key equal to a separator is on its right.
    static std::size_t _child(const Page& p, const K& key) {
        return std::upper_bound(p.keys.begin(), p.keys.end(), key) - p.keys.begin();
    }

    Page& _find_leaf(const K& key) {
        Page* p = &_visit(root);
        while (!p->leaf) p = &_visit(p->children[_child(*p, key)]);
        return *p;
    }

    // ---- insert
    /// Returns the separator and the new page for the parent if the page had to be split.
    std::optional<Split> _insert(int id, const K& key, const V& value) {
        Page& p = _visit(id);
        path_.push_back(id);
        if (p.leaf) {
            const std::size_t i = _position(p, key);
            _touch(p);
            if (i < p.keys.size() && p.keys[i] == key) {
                p.values[i] = value;
                return std::nullopt;
            }
            p.keys.insert(p.keys.begin() + i, key);
            p.values.insert(p.values.begin() + i, value);
            ++size;
            return std::ssize(p.keys) > max_keys ? std::optional(_split_leaf(p)) : std::nullopt;
        }
        const std::size_t i = _child(p, key);
        const std::optional<Split> split = _insert(p.children[i], key, value);
        if (!split) return std::nullopt;
        p.keys.insert(p.keys.begin() + i, split->separator);
        p.children.insert(p.children.begin() + i + 1, split->right);
        _touch(p);
        return std::ssize(p.keys) > max_keys ? std::optional(_split_internal(p)) : std::nullopt;
    }

    /// Split an overfull leaf (max_keys + 1 keys) at mid = size / 2 into `left` | a new right leaf.
    /// Returns {separator, right page id} with separator = the right leaf's first key, COPIED up (it
    /// stays in the leaf); keeps the leaf chain linked (right.next = old next), counts `splits` and
    /// calls _touch(right).
    /// README section 9; graded by storage_check section 5 (B+tree == dict + check_invariants at
    /// orders 3/4/5/32, the ~69% fill and height-bound lines).
    Split _split_leaf(Page& left) {
        const std::size_t mid = left.keys.size() / 2;
        Page& right = _new(true);
        right.keys.assign(left.keys.begin() + mid, left.keys.end());
        right.values.assign(left.values.begin() + mid, left.values.end());
        left.keys.resize(mid), left.values.resize(mid);
        right.next = std::exchange(left.next, right.id);  // left -> right -> left's old neighbour
        ++splits;
        _touch(right);
        return {right.keys[0], right.id};  // the separator is COPIED up (it stays in the leaf)
    }

    Split _split_internal(Page& left) {
        const std::size_t mid = left.keys.size() / 2;
        Page& right = _new(false);
        const K separator = left.keys[mid];  // the separator MOVES up (not kept in either half)
        right.keys.assign(left.keys.begin() + mid + 1, left.keys.end());
        right.children.assign(left.children.begin() + mid + 1, left.children.end());
        left.keys.resize(mid), left.children.resize(mid + 1);
        ++splits;
        _touch(right);
        return {separator, right.id};
    }

    // ---- delete
    bool _erase(int id, const K& key) {
        Page& p = _visit(id);
        path_.push_back(id);
        if (p.leaf) {
            const std::size_t i = _position(p, key);
            if (i == p.keys.size() || p.keys[i] != key) return false;
            p.keys.erase(p.keys.begin() + i);
            p.values.erase(p.values.begin() + i);
            --size;
            _touch(p);
            return true;
        }
        const std::size_t i = _child(p, key);
        const bool found = _erase(p.children[i], key);
        if (found && std::ssize(page(p.children[i]).keys) < min_keys) _rebalance(p, i);
        return found;
    }

    /// Child i has too few keys: borrow one from a sibling with keys to spare, else merge.
    virtual void _rebalance(Page& parent, std::size_t i) {
        Page& child = page(parent.children[i]);
        Page* left = i > 0 ? &_visit(parent.children[i - 1]) : nullptr;
        Page* right = i + 1 < parent.children.size() ? &_visit(parent.children[i + 1]) : nullptr;
        _touch(parent);
        _touch(child);
        if (left && std::ssize(left->keys) > min_keys) {
            _touch(*left);
            if (child.leaf) {
                _move_last_to_front(left->keys, child.keys);
                _move_last_to_front(left->values, child.values);
                parent.keys[i - 1] = child.keys[0];
            } else {  // rotate through the parent: separator down, the sibling's last key up
                child.keys.insert(child.keys.begin(), parent.keys[i - 1]);
                parent.keys[i - 1] = left->keys.back();
                left->keys.pop_back();
                _move_last_to_front(left->children, child.children);
            }
        } else if (right && std::ssize(right->keys) > min_keys) {
            _touch(*right);
            if (child.leaf) {
                _move_first_to_back(right->keys, child.keys);
                _move_first_to_back(right->values, child.values);
                parent.keys[i] = right->keys[0];
            } else {
                child.keys.push_back(parent.keys[i]);
                parent.keys[i] = right->keys.front();
                right->keys.erase(right->keys.begin());
                _move_first_to_back(right->children, child.children);
            }
        } else {
            _merge(parent, left ? i - 1 : i);
        }
    }
    template <class T>
    static void _move_last_to_front(std::vector<T>& from, std::vector<T>& to) {
        to.insert(to.begin(), from.back());
        from.pop_back();
    }
    template <class T>
    static void _move_first_to_back(std::vector<T>& from, std::vector<T>& to) {
        to.push_back(from.front());
        from.erase(from.begin());
    }

    /// Merge children i and i+1 of `parent` into child i.
    void _merge(Page& parent, std::size_t i) {
        Page &a = page(parent.children[i]), &b = page(parent.children[i + 1]);
        if (!a.leaf) a.keys.push_back(parent.keys[i]);  // the separator comes back down
        a.keys.insert(a.keys.end(), b.keys.begin(), b.keys.end());
        a.values.insert(a.values.end(), b.values.begin(), b.values.end());
        a.children.insert(a.children.end(), b.children.begin(), b.children.end());
        a.next = b.next;
        parent.keys.erase(parent.keys.begin() + i);
        parent.children.erase(parent.children.begin() + i + 1);
        ++merges;
        _touch(a);
    }

    // ---- bulk load and checks
    /// Cut n things into groups of `per_group`; if the last group is smaller than `least`, it shares
    /// evenly with the one before it.
    static std::vector<std::size_t> _group_sizes(std::size_t n, std::size_t per_group, std::size_t least) {
        std::vector<std::size_t> sizes(std::max<std::size_t>(1, (n + per_group - 1) / per_group), per_group);
        sizes.back() = n - per_group * (sizes.size() - 1);
        if (sizes.size() > 1 && sizes.back() < least) {
            const std::size_t both = per_group + sizes.back();
            sizes[sizes.size() - 2] = both / 2, sizes.back() = both - both / 2;
        }
        return sizes;
    }
    K _smallest_key(int id) const {
        while (!page(id).leaf) id = page(id).children[0];
        return page(id).keys[0];
    }
    /// Check one page and everything below it; its keys must lie in [*lo, *hi) (null = no bound).
    void _check_page(int id, const K* lo, const K* hi, int depth, std::vector<std::string>& errors,
                     std::set<int>& leaf_depths, std::vector<K>& in_order) const {
        const Page& p = page(id);
        const auto say = [&](const std::string& what) { errors.push_back(f("page {}: {}", id, what)); };
        for (std::size_t i = 1; i < p.keys.size(); ++i)
            if (!(p.keys[i - 1] < p.keys[i])) {
                say("keys not strictly sorted");
                break;
            }
        if (id != root && std::ssize(p.keys) < min_keys) say(f("underfull ({} < {})", p.keys.size(), min_keys));
        if (std::ssize(p.keys) > max_keys) say(f("overfull ({} > {})", p.keys.size(), max_keys));
        for (const K& k : p.keys)
            if ((lo && k < *lo) || (hi && !(k < *hi))) {
                say("key " + repr(k) + " outside separator range");
                break;
            }
        if (p.leaf) {
            leaf_depths.insert(depth);
            in_order.insert(in_order.end(), p.keys.begin(), p.keys.end());
            return;
        }
        if (p.children.size() != p.keys.size() + 1) {
            say(f("{} children, {} keys", p.children.size(), p.keys.size()));
            return;
        }
        for (std::size_t i = 0; i < p.children.size(); ++i)
            _check_page(p.children[i], i > 0 ? &p.keys[i - 1] : lo, i < p.keys.size() ? &p.keys[i] : hi, depth + 1,
                        errors, leaf_depths, in_order);
    }

  private:
    std::deque<Page> pages_;                   // page id -> page; a deque, so that a new page never moves the others
    Dict<int, bool> pool_;                     // the buffer pool: page ids, least recently used first
    std::unordered_set<int> touched_;          // pages modified by the current operation
    std::vector<int> path_;                    // pages from the root to the leaf of the current operation
    std::unordered_set<int> cow_transaction_;  // pages the current copy-on-write transaction has copied
};

/// Levels needed: ceil(log_fanout(leaves)) internal levels + the leaf level.
inline int height_formula(double n_keys, double fanout, double leaf_keys) {
    const double leaves = std::max(1.0, std::ceil(n_keys / leaf_keys));
    return 1 + static_cast<int>(std::ceil(std::log(leaves) / std::log(fanout) - 1e-9));
}

}  // namespace storage_engines
