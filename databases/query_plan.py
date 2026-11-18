"""
Query execution from scratch: heap pages, B-tree-like indexes, a cost-based choice between a
sequential scan, an index scan, a bitmap scan and an index-only scan, composite-index column
order, and the three join algorithms.

What it builds:
  * `Table`: rows stored in heap pages of ROWS_PER_PAGE rows, in insertion order.
  * `Index`: a sorted list of (key columns..., rowid) entries with a B+tree's page geometry:
    ENTRIES_PER_LEAF entries per leaf page, FANOUT children per internal page, so a lookup
    costs `height - 1` internal pages plus the leaf pages it walks.
  * Executors that *count the pages they touch*: `seq_scan`, `index_scan(mode="index" |
    "bitmap" | "index_only")`. A page read in order costs SEQ_COST = 1, a random page read
    RANDOM_COST = 4 (PostgreSQL's default seq_page_cost and random_page_cost).
  * `estimate()` / `choose_plan()`: the planner's formulas (incl. Cardenas' formula for the
    number of distinct heap pages hit by m random rows), compared with the measured counts.
  * Joins: nested loop, hash, sort-merge and index nested loop, each counting its work.

Key idea: an index turns "read every page" into "read the few pages that matter", but every
match it finds costs a *random* page read in the table. Past a few percent of the rows, reading
the whole table sequentially is cheaper, and a composite index only helps if the query
constrains its leading columns: equality columns first, then at most one range column.

Run:
    python databases/query_plan.py
"""
from __future__ import annotations

import bisect
import math
import random

ROWS_PER_PAGE = 100
ENTRIES_PER_LEAF = 200
FANOUT = 200
SEQ_COST = 1.0
RANDOM_COST = 4.0
COLUMNS = ("id", "customer_id", "created_day", "status", "amount")


class IO:
    def __init__(self):
        self.seq_pages = 0
        self.random_pages = 0
        self.entries = 0
        self.rows = 0

    @property
    def cost(self):
        return self.seq_pages * SEQ_COST + self.random_pages * RANDOM_COST

    def __repr__(self):
        return (f"IO(seq={self.seq_pages}, random={self.random_pages}, entries={self.entries},"
                f" rows={self.rows}, cost={self.cost:.0f})")


class Table:
    def __init__(self, rows):
        self.rows = rows

    @property
    def pages(self):
        return math.ceil(len(self.rows) / ROWS_PER_PAGE)

    def page_of(self, rowid):
        return rowid // ROWS_PER_PAGE


def make_orders(n=100_000, customers=10_000, seed=1):
    """orders(id, customer_id, created_day, status, amount). created_day follows insertion
    order (correlated with the physical layout); amount and customer_id are random."""
    rng = random.Random(seed)
    rows = [(i, rng.randrange(customers), i * 1000 // n, rng.randrange(5), rng.randrange(100_000))
            for i in range(n)]
    return Table(rows)


def btree_height(n_entries):
    """Pages on the path from the root to a leaf."""
    pages = max(1, math.ceil(n_entries / ENTRIES_PER_LEAF))
    height = 1
    while pages > 1:
        pages = math.ceil(pages / FANOUT)
        height += 1
    return height


class Index:
    def __init__(self, table, columns, include=()):
        self.columns = tuple(columns)
        self.include = tuple(include)
        pos = [COLUMNS.index(c) for c in self.columns]
        inc = [COLUMNS.index(c) for c in self.include]
        entries = sorted(tuple(r[p] for p in pos) + (r[0],) + tuple(r[p] for p in inc)
                         for r in table.rows)
        self.entries = entries
        self.keys = [e[:len(self.columns) + 1] for e in entries]
        self.height = btree_height(len(entries))

    def covers(self, needed):
        return set(needed) <= set(self.columns) | set(self.include) | {"id"}

    def bounds(self, eq, rng=None):
        """Seek bounds (start, end) for equality values on a column prefix, then optionally a
        half-open range (lo, hi) on the next column."""
        prefix = tuple(eq)
        if rng is not None:
            lo, hi = rng
            return (bisect.bisect_left(self.keys, prefix + (lo,)),
                    bisect.bisect_left(self.keys, prefix + (hi,)))
        if not prefix:
            return 0, len(self.keys)
        return (bisect.bisect_left(self.keys, prefix + (-math.inf,)),
                bisect.bisect_left(self.keys, prefix + (math.inf,)))


def seq_scan(table, pred):
    io = IO()
    io.seq_pages = table.pages
    io.rows = len(table.rows)
    return [r for r in table.rows if pred(r)], io


def _seek_plan(index, where):
    """Split a query {column: value or (lo, hi)} into seek equality prefix, seek range and
    leftover predicates, following the leftmost-prefix rule."""
    eq, rng = [], None
    used = set()
    for col in index.columns:
        cond = where.get(col)
        if cond is None:
            break
        used.add(col)
        if isinstance(cond, tuple):
            rng = cond
            break
        eq.append(cond)
    return eq, rng, used


def _matches(value, cond):
    if isinstance(cond, tuple):
        return cond[0] <= value < cond[1]
    return value == cond


def index_scan(table, index, where, mode="index", needed=COLUMNS):
    """Execute `where` through `index`. mode: index (fetch each row from the heap in index
    order), bitmap (collect rowids, read each heap page once in page order), index_only."""
    io = IO()
    eq, rng, used = _seek_plan(index, where)
    start, end = index.bounds(eq, rng)
    io.random_pages += index.height - 1
    first_leaf, last_leaf = start // ENTRIES_PER_LEAF, max(start, end - 1) // ENTRIES_PER_LEAF
    io.random_pages += 1
    io.seq_pages += last_leaf - first_leaf
    io.entries = end - start
    in_index = [c for c in where if c not in used and c in index.columns]
    positions = {c: index.columns.index(c) for c in in_index}
    rowid_pos = len(index.columns)
    hits = [e for e in index.entries[start:end]
            if all(_matches(e[positions[c]], where[c]) for c in in_index)]
    rest = [c for c in where if c not in used and c not in index.columns]
    if mode == "index_only":
        assert index.covers(list(where) + list(needed)), "index does not cover the query"
        return hits, io
    rowids = [e[rowid_pos] for e in hits]
    if mode == "bitmap":
        pages = sorted({table.page_of(r) for r in rowids})
        io.random_pages += len(pages)
        rowids = sorted(rowids)
    else:
        last = None
        for r in rowids:
            page = table.page_of(r)
            if page == last:
                continue
            if last is not None and page == last + 1:
                io.seq_pages += 1  # the next page on disk: a sequential read
            else:
                io.random_pages += 1
            last = page
    io.rows = len(rowids)
    rows = [table.rows[r] for r in rowids]
    rows = [r for r in rows if all(_matches(r[COLUMNS.index(c)], where[c]) for c in rest)]
    return rows, io


def cardenas(m, pages):
    """Expected distinct pages touched by m rows placed uniformly at random on `pages` pages."""
    return pages * (1 - (1 - 1 / pages) ** m)


def estimate(table, index, matches, mode, correlated=False, entries=None):
    """The planner's cost formula for a plan that returns `matches` rows."""
    entries = matches if entries is None else entries
    if index is None:
        return table.pages * SEQ_COST
    leaves = max(1, math.ceil(entries / ENTRIES_PER_LEAF))
    cost = (index.height - 1 + 1) * RANDOM_COST + (leaves - 1) * SEQ_COST
    if mode == "index_only":
        return cost
    if mode == "bitmap":
        return cost + cardenas(matches, table.pages) * RANDOM_COST
    if correlated:
        heap = 1 + (matches - 1) / ROWS_PER_PAGE  # a run of m rows at a random page offset
        return cost + RANDOM_COST + max(0.0, heap - 1) * SEQ_COST
    return cost + matches * RANDOM_COST


def choose_plan(table, index, matches, correlated=False):
    """Cheapest of seq scan / index scan / bitmap scan for a query returning `matches` rows."""
    options = {"seq scan": estimate(table, None, matches, "seq"),
               "index scan": estimate(table, index, matches, "index", correlated),
               "bitmap scan": estimate(table, index, matches, "bitmap", correlated)}
    return min(options, key=options.get), options


# ---- joins -------------------------------------------------------------------------------
def nested_loop_join(left, right, lk, rk):
    out, comparisons = [], 0
    for a in left:
        for b in right:
            comparisons += 1
            if a[lk] == b[rk]:
                out.append((a, b))
    return out, comparisons


def hash_join(left, right, lk, rk):
    """Build a hash table on `right` (the smaller input), probe it with `left`."""
    table, work = {}, 0
    for b in right:
        table.setdefault(b[rk], []).append(b)
        work += 1
    out = []
    for a in left:
        work += 1
        for b in table.get(a[lk], ()):
            out.append((a, b))
    return out, work


def _merge_sort(rows, key, counter):
    if len(rows) <= 1:
        return list(rows)
    mid = len(rows) // 2
    a, b = _merge_sort(rows[:mid], key, counter), _merge_sort(rows[mid:], key, counter)
    out, i, j = [], 0, 0
    while i < len(a) and j < len(b):
        counter[0] += 1
        if a[i][key] <= b[j][key]:
            out.append(a[i])
            i += 1
        else:
            out.append(b[j])
            j += 1
    return out + a[i:] + b[j:]


def sort_merge_join(left, right, lk, rk):
    counter = [0]
    a, b = _merge_sort(left, lk, counter), _merge_sort(right, rk, counter)
    out, i, j = [], 0, 0
    while i < len(a) and j < len(b):
        counter[0] += 1
        if a[i][lk] < b[j][rk]:
            i += 1
        elif a[i][lk] > b[j][rk]:
            j += 1
        else:
            key, j0 = a[i][lk], j
            while i < len(a) and a[i][lk] == key:
                j = j0
                while j < len(b) and b[j][rk] == key:
                    out.append((a[i], b[j]))
                    j += 1
                i += 1
    return out, counter[0]


def index_nested_loop_join(left, right, lk, rk):
    """For each left row, seek the matching right rows in a B-tree on right[rk].
    Work = page reads: one root-to-leaf descent per left row."""
    keys = sorted((b[rk], n) for n, b in enumerate(right))
    height = btree_height(len(right))
    out, pages = [], 0
    for a in left:
        pages += height
        i = bisect.bisect_left(keys, (a[lk], -1))
        while i < len(keys) and keys[i][0] == a[lk]:
            out.append((a, right[keys[i][1]]))
            i += 1
    return out, pages


def main():
    t = make_orders()
    print(f"orders: {len(t.rows):,} rows, {t.pages:,} heap pages of {ROWS_PER_PAGE} rows")
    by_amount = Index(t, ["amount"])
    by_day = Index(t, ["created_day"])
    print(f"B-tree height for {len(t.rows):,} entries (leaf {ENTRIES_PER_LEAF}, fan-out "
          f"{FANOUT}): {by_amount.height}; for 1 billion entries: {btree_height(10**9)}")
    print(f"\n{'selectivity':>11s} {'rows':>7s} {'seq':>6s} {'index(rand)':>12s} "
          f"{'bitmap':>7s} {'index(corr)':>12s}  planner (uncorrelated column)")
    for frac in (0.0001, 0.001, 0.005, 0.01, 0.05, 0.2, 1.0):
        limit = int(100_000 * frac)
        rows, io_seq = seq_scan(t, lambda r: r[4] < limit)
        _, io_idx = index_scan(t, by_amount, {"amount": (0, limit)})
        _, io_bmp = index_scan(t, by_amount, {"amount": (0, limit)}, mode="bitmap")
        _, io_cor = index_scan(t, by_day, {"created_day": (0, int(1000 * frac))})
        best, _ = choose_plan(t, by_amount, len(rows))
        print(f"{frac:11.2%} {len(rows):7d} {io_seq.cost:6.0f} {io_idx.cost:12.0f} "
              f"{io_bmp.cost:7.0f} {io_cor.cost:12.0f}  {best}")
    cust_day = Index(t, ["customer_id", "created_day"])
    day_cust = Index(t, ["created_day", "customer_id"])
    q = {"customer_id": 4242, "created_day": (100, 400)}
    r1, io1 = index_scan(t, cust_day, q)
    r2, io2 = index_scan(t, day_cust, q)
    print(f"\ncustomer_id = 4242 AND created_day in [100, 400): {len(r1)} rows")
    print(f"  index (customer_id, created_day): {io1.entries:6d} index entries examined, "
          f"cost {io1.cost:.0f}")
    print(f"  index (created_day, customer_id): {io2.entries:6d} index entries examined, "
          f"cost {io2.cost:.0f}")
    covering = Index(t, ["customer_id"], include=["amount"])
    _, io_cov = index_scan(t, covering, {"customer_id": 4242}, mode="index_only",
                           needed=["amount"])
    _, io_nocov = index_scan(t, Index(t, ["customer_id"]), {"customer_id": 4242})
    print(f"  SELECT amount WHERE customer_id = 4242: index scan cost {io_nocov.cost:.0f}, "
          f"index-only scan (INCLUDE amount) cost {io_cov.cost:.0f}")
    rng = random.Random(3)
    left = [(i, rng.randrange(500)) for i in range(2000)]
    right = [(k, f"customer-{k}") for k in range(500)]
    print("\njoin 2,000 orders with 500 customers on customer id:")
    for name, fn in (("nested loop", nested_loop_join), ("hash", hash_join),
                     ("sort-merge", sort_merge_join), ("index nested loop",
                                                       index_nested_loop_join)):
        out, work = fn(left, right, 1, 0)
        print(f"  {name:18s} {len(out):5d} rows, work {work:9,d}")


if __name__ == "__main__":
    main()
