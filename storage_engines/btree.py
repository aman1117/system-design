"""
A B+tree from scratch: the index structure inside InnoDB, PostgreSQL, SQLite, SQL Server, LMDB
and almost every file system.

Key idea: a balanced tree of fixed-size *pages*. Internal pages hold up to `order - 1`
separator keys and `order` child pointers; leaves hold the keys and values and are linked left
to right for range scans. Because a page is wide (a 16 KB InnoDB page holds hundreds of
separators), the tree is very shallow:

    height ~= ceil(log_fanout(N / keys_per_leaf)) + 1      1 billion keys, fan-out 500: 4 levels

so a point lookup is `height` page reads, and with the internal pages cached in RAM (they are a
tiny fraction of the tree) it is ONE disk read. Updates are in place: find the leaf, change it,
and split a full page into two half-full ones (pushing a separator up), or merge/borrow when a
page drops below half full on delete. In-place updates are what make B-trees need a WAL (redo)
and torn-page protection, and what make each small update rewrite a whole page (write
amplification = page size / record size, before the WAL).

Two write models are counted per operation:
    in-place      the pages actually modified (leaf, plus split/merge pages and their parent)
    copy-on-write never overwrite: every modified page AND all its ancestors up to the root get
                  new copies (LMDB, btrfs). Costs `height` page writes per update but needs no
                  WAL: the new root pointer is the atomic commit, old roots are free snapshots.

Run:
    python storage_engines/btree.py
"""
from __future__ import annotations

import bisect
import math
import random
from collections import OrderedDict


class Node:
    __slots__ = ("pid", "leaf", "keys", "children", "values", "next")

    def __init__(self, pid: int, leaf: bool):
        self.pid, self.leaf = pid, leaf
        self.keys = []
        self.children = []   # internal: child Nodes (len = len(keys) + 1)
        self.values = []     # leaf: values aligned with keys
        self.next = None     # leaf: right sibling


class BPlusTree:
    def __init__(self, order: int = 64, cache_pages: int = 0, page_bytes: int = 4096,
                 pin_internal: bool = False):
        if order < 3:
            raise ValueError("order must be >= 3")
        self.order = order
        self.max_keys = order - 1
        self.min_keys = (order - 1) // 2
        self.page_bytes = page_bytes
        self.next_pid = 0
        self.root = self._new(leaf=True)
        self.size = 0
        self.cache = OrderedDict()   # an LRU buffer pool of page ids
        self.cache_pages = cache_pages
        self.pin_internal = pin_internal  # internal pages always in RAM (they are ~1-2% of pages)
        self.page_reads = 0          # physical reads (buffer-pool misses)
        self.page_visits = 0         # logical page accesses
        self.splits = 0
        self.merges = 0
        self.dirty = set()           # pages modified since the last checkpoint
        self.pages_written_inplace = 0
        self.pages_written_cow = 0
        self._touched = set()
        self._path = []
        self._cow_txn = set()        # pages a CoW transaction has copied so far

    # ----------------------------------------------------------- page "I/O"
    def _new(self, leaf: bool) -> Node:
        n = Node(self.next_pid, leaf)
        self.next_pid += 1
        return n

    def _visit(self, node: Node) -> Node:
        self.page_visits += 1
        if self.pin_internal and not node.leaf:
            return node
        if self.cache_pages:
            if node.pid in self.cache:
                self.cache.move_to_end(node.pid)
                return node
            self.cache[node.pid] = True
            if len(self.cache) > self.cache_pages:
                self.cache.popitem(last=False)
        self.page_reads += 1
        return node

    def _touch(self, node: Node) -> None:
        self._touched.add(node.pid)
        self.dirty.add(node.pid)

    def _begin(self) -> None:
        self._touched, self._path = set(), []

    def _end(self) -> None:
        self.pages_written_inplace += len(self._touched)
        if self._touched:
            # CoW: every modified page and every ancestor on the path gets a new copy
            copied = self._touched | {n.pid for n in self._path}
            self.pages_written_cow += len(copied)
            self._cow_txn |= copied

    def cow_commit(self) -> int:
        """End a copy-on-write transaction: each page it touched is copied once, however many
        updates in the transaction touched it. Returns the pages written."""
        n = len(self._cow_txn)
        self._cow_txn = set()
        return n

    def checkpoint(self) -> int:
        """Write back every dirty page once (what a buffer pool does periodically)."""
        n = len(self.dirty)
        self.dirty = set()
        return n

    # ---------------------------------------------------------------- reads
    def _find_leaf(self, key) -> Node:
        node = self._visit(self.root)
        self._path.append(node)
        while not node.leaf:
            node = self._visit(node.children[bisect.bisect_right(node.keys, key)])
            self._path.append(node)
        return node

    def get(self, key):
        self._path = []
        leaf = self._find_leaf(key)
        i = bisect.bisect_left(leaf.keys, key)
        if i < len(leaf.keys) and leaf.keys[i] == key:
            return leaf.values[i]
        return None

    def range(self, lo, hi) -> list:
        """All (key, value) with lo <= key <= hi: one descent, then follow leaf links."""
        self._path = []
        leaf = self._find_leaf(lo)
        out = []
        i = bisect.bisect_left(leaf.keys, lo)
        while leaf is not None:
            while i < len(leaf.keys):
                if leaf.keys[i] > hi:
                    return out
                out.append((leaf.keys[i], leaf.values[i]))
                i += 1
            leaf = leaf.next
            if leaf is not None:
                self._visit(leaf)
            i = 0
        return out

    # --------------------------------------------------------------- insert
    def put(self, key, value) -> None:
        self._begin()
        split = self._insert(self.root, key, value)
        if split is not None:
            sep, right = split
            root = self._new(leaf=False)
            root.keys, root.children = [sep], [self.root, right]
            self.root = root
            self._touch(root)
        self._end()

    def _insert(self, node: Node, key, value):
        self._visit(node)
        self._path.append(node)
        if node.leaf:
            i = bisect.bisect_left(node.keys, key)
            if i < len(node.keys) and node.keys[i] == key:
                node.values[i] = value
                self._touch(node)
                return None
            node.keys.insert(i, key)
            node.values.insert(i, value)
            self.size += 1
            self._touch(node)
            return self._split_leaf(node) if len(node.keys) > self.max_keys else None
        i = bisect.bisect_right(node.keys, key)
        split = self._insert(node.children[i], key, value)
        if split is None:
            return None
        sep, right = split
        node.keys.insert(i, sep)
        node.children.insert(i + 1, right)
        self._touch(node)
        return self._split_internal(node) if len(node.keys) > self.max_keys else None

    def _split_leaf(self, node: Node):
        """Split an overfull leaf (max_keys + 1 keys) at mid = len // 2 into node | new right leaf.
        Returns (separator, right) with separator = right.keys[0] COPIED up (it stays in the leaf);
        keeps the leaf chain linked (right.next = old next), counts self.splits, _touch(right).
        README section 9; graded by storage_check section 5 (B+tree == dict + check_invariants
        at orders 3/4/5/32, the ~69% fill and height-bound lines)."""
        mid = len(node.keys) // 2
        right = self._new(leaf=True)
        right.keys, right.values = node.keys[mid:], node.values[mid:]
        node.keys, node.values = node.keys[:mid], node.values[:mid]
        right.next, node.next = node.next, right
        self.splits += 1
        self._touch(right)
        return right.keys[0], right     # the separator is COPIED up (it stays in the leaf)

    def _split_internal(self, node: Node):
        mid = len(node.keys) // 2
        right = self._new(leaf=False)
        sep = node.keys[mid]            # the separator MOVES up (not kept in either half)
        right.keys, right.children = node.keys[mid + 1:], node.children[mid + 1:]
        node.keys, node.children = node.keys[:mid], node.children[:mid + 1]
        self.splits += 1
        self._touch(right)
        return sep, right

    # --------------------------------------------------------------- delete
    def delete(self, key) -> bool:
        self._begin()
        found = self._delete(self.root, key)
        if not self.root.leaf and len(self.root.keys) == 0:
            self.root = self.root.children[0]   # the tree shrinks from the top
        self._end()
        return found

    def _delete(self, node: Node, key) -> bool:
        self._visit(node)
        self._path.append(node)
        if node.leaf:
            i = bisect.bisect_left(node.keys, key)
            if i < len(node.keys) and node.keys[i] == key:
                del node.keys[i]
                del node.values[i]
                self.size -= 1
                self._touch(node)
                return True
            return False
        i = bisect.bisect_right(node.keys, key)
        child = node.children[i]
        found = self._delete(child, key)
        if found and len(child.keys) < self.min_keys:
            self._rebalance(node, i)
        return found

    def _rebalance(self, parent: Node, i: int) -> None:
        """Child i underflowed: borrow from a sibling with spare keys, else merge."""
        child = parent.children[i]
        left = parent.children[i - 1] if i > 0 else None
        right = parent.children[i + 1] if i + 1 < len(parent.children) else None
        for n in (left, right):
            if n is not None:
                self._visit(n)
        self._touch(parent)
        self._touch(child)
        if left is not None and len(left.keys) > self.min_keys:
            self._touch(left)
            if child.leaf:
                child.keys.insert(0, left.keys.pop())
                child.values.insert(0, left.values.pop())
                parent.keys[i - 1] = child.keys[0]
            else:
                child.keys.insert(0, parent.keys[i - 1])
                parent.keys[i - 1] = left.keys.pop()
                child.children.insert(0, left.children.pop())
            return
        if right is not None and len(right.keys) > self.min_keys:
            self._touch(right)
            if child.leaf:
                child.keys.append(right.keys.pop(0))
                child.values.append(right.values.pop(0))
                parent.keys[i] = right.keys[0]
            else:
                child.keys.append(parent.keys[i])
                parent.keys[i] = right.keys.pop(0)
                child.children.append(right.children.pop(0))
            return
        if left is not None:
            self._merge(parent, i - 1)
        else:
            self._merge(parent, i)

    def _merge(self, parent: Node, i: int) -> None:
        """Merge children i and i+1 of parent into child i."""
        a, b = parent.children[i], parent.children[i + 1]
        if a.leaf:
            a.keys += b.keys
            a.values += b.values
            a.next = b.next
        else:
            a.keys += [parent.keys[i]] + b.keys
            a.children += b.children
        del parent.keys[i]
        del parent.children[i + 1]
        self.merges += 1
        self._touch(a)

    # ------------------------------------------------------------ bulk load
    @classmethod
    def bulk_load(cls, items: list, order: int = 64, fill: float = 1.0) -> "BPlusTree":
        """Build bottom-up from sorted items: leaves packed to `fill`, no splits at all.
        This is how CREATE INDEX on existing data works, and why it beats N inserts."""
        t = cls(order)
        per_leaf = max(t.min_keys, min(t.max_keys, int(t.max_keys * fill)))
        leaves = [items[i:i + per_leaf] for i in range(0, len(items), per_leaf)] or [[]]
        if len(leaves) > 1 and len(leaves[-1]) < t.min_keys:   # even out the last two
            both = leaves[-2] + leaves[-1]
            leaves[-2:] = [both[:len(both) // 2], both[len(both) // 2:]]
        level = []
        for chunk in leaves:
            n = t._new(leaf=True)
            n.keys, n.values = [k for k, _ in chunk], [v for _, v in chunk]
            if level:
                level[-1].next = n
            level.append(n)
        t.size = len(items)
        per_node = max(t.min_keys + 1, min(t.order, int(t.order * fill)))
        while len(level) > 1:
            groups = [level[i:i + per_node] for i in range(0, len(level), per_node)]
            if len(groups) > 1 and len(groups[-1]) < t.min_keys + 1:
                both = groups[-2] + groups[-1]
                groups[-2:] = [both[:len(both) // 2], both[len(both) // 2:]]
            parents = []
            for g in groups:
                p = t._new(leaf=False)
                p.children = g
                p.keys = [cls._min_key(c) for c in g[1:]]
                parents.append(p)
            level = parents
        t.root = level[0]
        return t

    @staticmethod
    def _min_key(node: Node):
        while not node.leaf:
            node = node.children[0]
        return node.keys[0]

    # -------------------------------------------------------- stats & checks
    def height(self) -> int:
        h, n = 1, self.root
        while not n.leaf:
            n, h = n.children[0], h + 1
        return h

    def nodes(self) -> list:
        out, stack = [], [self.root]
        while stack:
            n = stack.pop()
            out.append(n)
            if not n.leaf:
                stack.extend(n.children)
        return out

    def stats(self) -> dict:
        ns = self.nodes()
        leaves = [n for n in ns if n.leaf]
        inner = [n for n in ns if not n.leaf]
        return {"keys": self.size, "height": self.height(), "pages": len(ns),
                "leaves": len(leaves), "internal": len(inner),
                "leaf_fill": sum(len(n.keys) for n in leaves) / (len(leaves) * self.max_keys),
                "avg_fanout": (sum(len(n.children) for n in inner) / len(inner)) if inner else 0}

    def check_invariants(self) -> list:
        """Returns a list of violated invariants (empty = healthy tree)."""
        errors, leaf_depths, inorder = [], set(), []

        def walk(n: Node, lo, hi, depth: int):
            if n.keys != sorted(n.keys) or len(set(n.keys)) != len(n.keys):
                errors.append(f"page {n.pid}: keys not strictly sorted")
            if n is not self.root and len(n.keys) < self.min_keys:
                errors.append(f"page {n.pid}: underfull ({len(n.keys)} < {self.min_keys})")
            if len(n.keys) > self.max_keys:
                errors.append(f"page {n.pid}: overfull ({len(n.keys)} > {self.max_keys})")
            for k in n.keys:
                if (lo is not None and k < lo) or (hi is not None and k >= hi):
                    errors.append(f"page {n.pid}: key {k!r} outside separator range")
                    break
            if n.leaf:
                leaf_depths.add(depth)
                inorder.extend(n.keys)
                return
            if len(n.children) != len(n.keys) + 1:
                errors.append(f"page {n.pid}: {len(n.children)} children, {len(n.keys)} keys")
                return
            bounds = [lo] + n.keys + [hi]
            for j, c in enumerate(n.children):
                walk(c, bounds[j], bounds[j + 1], depth + 1)

        walk(self.root, None, None, 1)
        if len(leaf_depths) > 1:
            errors.append(f"leaves at different depths {sorted(leaf_depths)}")
        chain, n = [], self.root
        while not n.leaf:
            n = n.children[0]
        while n is not None:
            chain.extend(n.keys)
            n = n.next
        if chain != inorder:
            errors.append("leaf chain != in-order traversal")
        if len(inorder) != self.size:
            errors.append(f"size {self.size} != {len(inorder)} keys in leaves")
        return errors


def height_formula(n_keys: int, fanout: int, leaf_keys: int) -> int:
    """Levels needed: ceil(log_fanout(leaves)) internal levels + the leaf level."""
    leaves = max(1, math.ceil(n_keys / leaf_keys))
    return 1 + (math.ceil(math.log(leaves, fanout) - 1e-9) if leaves > 1 else 0)


def main() -> None:
    rng = random.Random(0)
    keys = rng.sample(range(10 ** 9), 200000)
    t = BPlusTree(order=64)
    for k in keys:
        t.put(k, k)
    s = t.stats()
    print(f"200,000 random inserts, order 64: height {s['height']}, {s['pages']:,} pages, "
          f"leaf fill {s['leaf_fill']:.1%} (theory for random inserts: ln 2 = 69.3%), "
          f"avg fan-out {s['avg_fanout']:.1f}")
    b = BPlusTree.bulk_load(sorted((k, k) for k in keys), order=64)
    sb = b.stats()
    print(f"bulk load of the same keys: height {sb['height']}, {sb['pages']:,} pages, "
          f"leaf fill {sb['leaf_fill']:.1%}")
    t.page_reads = 0
    for k in keys[:1000]:
        t.get(k)
    print(f"1,000 gets, no buffer pool: {t.page_reads / 1000:.2f} page reads per get (= height)")
    c = BPlusTree(order=64, cache_pages=200)
    for k in keys:
        c.put(k, k)
    c.page_reads = 0
    for k in rng.sample(keys, 5000):
        c.get(k)
    print(f"with a 200-page LRU buffer pool ({200 / c.stats()['pages']:.1%} of the tree): "
          f"{c.page_reads / 5000:.2f} page reads per get")
    w = BPlusTree(order=64)
    for k in keys[:50000]:
        w.put(k, k)
    w.pages_written_inplace = w.pages_written_cow = 0
    for k in keys[50000:60000]:
        w.put(k, k)
    print(f"pages written per insert at height {w.height()}: in-place "
          f"{w.pages_written_inplace / 10000:.2f}, copy-on-write {w.pages_written_cow / 10000:.2f}")
    print("\nheight for 1 billion keys (100 keys per leaf):")
    for f in (16, 100, 500, 1000):
        print(f"  fan-out {f:>4}: {height_formula(10 ** 9, f, 100)} levels")
    print(f"invariants after all of this: {t.check_invariants() or 'all hold'}")


if __name__ == "__main__":
    main()
