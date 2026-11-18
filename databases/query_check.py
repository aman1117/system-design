"""
Correctness checks for query execution and connection pooling in databases/.

  1. every index access path (index scan, bitmap scan, index-only scan, both column orders of a
     composite index) returns exactly the rows of a brute-force full scan
  2. measured page I/O == the planner's cost formulas (Cardenas for bitmap heap pages);
     a point lookup reads `height` index pages + 1 heap page
  3. the planner's choice is the measured-cheapest plan; the index/scan crossover sits where
     the formula says (seq_pages / random_page_cost rows)
  4. composite indexes: equality-then-range examines only matching entries; the reverse order
     examines the whole range; a non-leading column cannot be seeked at all
  5. joins: nested loop, hash, sort-merge and index nested loop == brute force; work counters
     match |L|*|R| and |L|+|R|
  6. pooling: Little's law, the simulated wait probability == Erlang C, transaction pooling needs
     a tiny fraction of the connections session pooling needs
  7. negative control: a rule-based planner ("use an index whenever one exists") is an order of
     magnitude slower than a seq scan at 20% selectivity

Run:
    python databases/query_check.py
"""
from __future__ import annotations

import random
import time

from pooling import erlang_c, session_vs_transaction, simulate_pool
from query_plan import (COLUMNS, RANDOM_COST, ROWS_PER_PAGE, SEQ_COST, Index, btree_height,
                        cardenas, choose_plan, estimate, hash_join, index_nested_loop_join,
                        index_scan, make_orders, nested_loop_join, seq_scan, sort_merge_join)

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


N = 20_000
TABLE = make_orders(n=N, customers=2_000, seed=5)
IDX = {
    "amount": Index(TABLE, ["amount"]),
    "day": Index(TABLE, ["created_day"]),
    "cust_day": Index(TABLE, ["customer_id", "created_day"]),
    "day_cust": Index(TABLE, ["created_day", "customer_id"]),
    "cust_inc": Index(TABLE, ["customer_id"], include=["amount"]),
}


def brute(where):
    """The reference answer: a full scan with the predicate evaluated row by row."""
    def pred(r):
        for col, cond in where.items():
            v = r[COLUMNS.index(col)]
            if isinstance(cond, tuple):
                if not cond[0] <= v < cond[1]:
                    return False
            elif v != cond:
                return False
        return True
    rows, _ = seq_scan(TABLE, pred)
    return sorted(r[0] for r in rows)


def random_where(rng):
    kind = rng.randrange(4)
    if kind == 0:
        lo = rng.randrange(100_000)
        return {"amount": (lo, lo + rng.choice((10, 500, 5_000)))}
    if kind == 1:
        return {"customer_id": rng.randrange(2_000)}
    d = rng.randrange(900)
    if kind == 2:
        return {"customer_id": rng.randrange(2_000), "created_day": (d, d + rng.randrange(1, 100))}
    return {"created_day": (d, d + rng.randrange(1, 50))}


def check_correctness():
    print("\n1. Every access path returns the brute-force answer")
    rng = random.Random(1)
    bad, n = 0, 0
    for _ in range(150):
        where = random_where(rng)
        want = brute(where)
        for name, idx in IDX.items():
            if idx.columns[0] not in where:
                continue
            for mode in ("index", "bitmap"):
                got, _ = index_scan(TABLE, idx, where, mode=mode)
                n += 1
                bad += sorted(r[0] for r in got) != want
            if idx.covers(list(where)):
                got, io = index_scan(TABLE, idx, where, mode="index_only", needed=list(where))
                n += 1
                bad += sorted(e[len(idx.columns)] for e in got) != want
    report("index / bitmap / index-only scans == full scan", bad == 0,
           f"150 random queries, {n} plans, {bad} mismatches")


def check_costs():
    print("\n2. Measured page I/O == the planner's formulas")
    h = IDX["amount"].height
    point_ok = btree_height(100_000) == 3 and btree_height(10 ** 9) == 4
    report("B-tree height: 3 levels for 100k entries, 4 for 1 billion (fan-out 200)", point_ok,
           f"this {N:,}-row index: height {h}")
    one = TABLE.rows[1234]
    got, io = index_scan(TABLE, IDX["amount"], {"amount": (one[4], one[4] + 1)})
    heap_pages = len({r[0] // ROWS_PER_PAGE for r in got})
    report("point lookup = height index pages + 1 heap page, all random",
           io.random_pages == h + heap_pages and io.seq_pages == 0,
           f"{len(got)} row(s), {io.random_pages} random pages, cost {io.cost:.0f}")
    rng = random.Random(2)
    err_unc, err_cor, ratios = [], [], []
    for _ in range(60):
        lo = rng.randrange(90_000)
        hi = lo + rng.choice((50, 500, 5_000))
        where = {"amount": (lo, hi)}
        got, io = index_scan(TABLE, IDX["amount"], where)
        est = estimate(TABLE, IDX["amount"], len(got), "index", entries=io.entries)
        err_unc.append(abs(io.cost - est) / est)
        got, io = index_scan(TABLE, IDX["amount"], where, mode="bitmap")
        est = estimate(TABLE, IDX["amount"], len(got), "bitmap", entries=io.entries)
        ratios.append(io.cost / est)
        d = rng.randrange(900)
        got, io = index_scan(TABLE, IDX["day"], {"created_day": (d, d + rng.randrange(1, 100))})
        est = estimate(TABLE, IDX["day"], len(got), "index", correlated=True, entries=io.entries)
        err_cor.append(abs(io.cost - est) / est)
    mean_unc, mean_cor = sum(err_unc) / len(err_unc), sum(err_cor) / len(err_cor)
    report("index scan on a random column: 1 random heap page per row", mean_unc < 0.03,
           f"mean error vs formula {mean_unc:.1%}, worst {max(err_unc):.1%} (pages shared "
           f"by chance)")
    report("index scan on a correlated column: heap pages read in order", mean_cor < 0.05,
           f"mean error vs formula {mean_cor:.1%}, worst {max(err_cor):.1%}")
    mean_ratio = sum(ratios) / len(ratios)
    report("bitmap heap pages == Cardenas' formula P(1 - (1 - 1/P)^m)",
           abs(mean_ratio - 1) < 0.03, f"measured/formula mean {mean_ratio:.3f}, "
           f"e.g. m=200 rows on P=200 pages -> {cardenas(200, 200):.0f} pages")


def check_planner():
    print("\n3. The planner picks the cheapest plan; the crossover is where the formula says")
    rng = random.Random(3)
    regrets = []
    for _ in range(60):
        frac = 10 ** rng.uniform(-4, -0.5)
        where = {"amount": (0, int(100_000 * frac))}
        rows, io_seq = seq_scan(TABLE, lambda r: r[4] < where["amount"][1])
        _, io_idx = index_scan(TABLE, IDX["amount"], where)
        _, io_bmp = index_scan(TABLE, IDX["amount"], where, mode="bitmap")
        measured = {"seq scan": io_seq.cost, "index scan": io_idx.cost,
                    "bitmap scan": io_bmp.cost}
        pick, _ = choose_plan(TABLE, IDX["amount"], len(rows))
        regrets.append(measured[pick] / min(measured.values()) - 1)
    report("planner's pick is within 10% of the measured-cheapest plan",
           max(regrets) < 0.10, f"60 random selectivities, worst regret {max(regrets):.1%}")
    crossover = None
    for limit in range(0, 2000, 5):
        rows, io_seq = seq_scan(TABLE, lambda r: r[4] < limit)
        _, io_idx = index_scan(TABLE, IDX["amount"], {"amount": (0, limit)})
        if io_idx.cost > io_seq.cost:
            crossover = len(rows)
            break
    formula = TABLE.pages * SEQ_COST / RANDOM_COST
    report("index scan loses to a seq scan past seq_pages/random_page_cost rows",
           crossover is not None and abs(crossover - formula) / formula < 0.25,
           f"measured crossover {crossover} rows ({crossover / N:.2%}), formula {formula:.0f}")


def check_composite():
    print("\n4. Composite index column order")
    rng = random.Random(4)
    ok_eq, ok_rev, examples = True, True, []
    for _ in range(30):
        c, d = rng.randrange(2_000), rng.randrange(800)
        w = rng.randrange(10, 200)
        where = {"customer_id": c, "created_day": (d, d + w)}
        want = brute(where)
        _, io1 = index_scan(TABLE, IDX["cust_day"], where)
        _, io2 = index_scan(TABLE, IDX["day_cust"], where)
        in_range = len(brute({"created_day": (d, d + w)}))
        ok_eq &= io1.entries == len(want)
        ok_rev &= io2.entries == in_range
        examples.append((io1.entries, io2.entries))
    report("(customer_id, created_day): examines only the matching entries", ok_eq,
           f"first query: {examples[0][0]} examined, {examples[0][0]} matching")
    report("(created_day, customer_id): examines every entry in the date range", ok_rev,
           f"{examples[0][1]:,} entries examined for the same query")
    _, io = index_scan(TABLE, IDX["cust_day"], {"created_day": (10, 20)})
    report("leftmost-prefix rule: created_day alone cannot seek (customer_id, created_day)",
           io.entries == N, f"examined all {io.entries:,} entries")
    _, io_cov = index_scan(TABLE, IDX["cust_inc"], {"customer_id": 42}, mode="index_only",
                           needed=["amount"])
    _, io_heap = index_scan(TABLE, IDX["cust_inc"], {"customer_id": 42})
    report("covering index (INCLUDE amount): index-only scan touches no heap page",
           io_cov.cost < io_heap.cost and io_cov.random_pages == IDX["cust_inc"].height,
           f"cost {io_cov.cost:.0f} vs {io_heap.cost:.0f}")


def check_joins():
    print("\n5. Join algorithms")
    rng = random.Random(5)
    ok, work_ok, trials = True, True, 0
    for _ in range(25):
        nl, nr = rng.randrange(1, 120), rng.randrange(1, 80)
        keys = rng.randrange(1, 40)
        left = [(i, rng.randrange(keys)) for i in range(nl)]
        right = [(rng.randrange(keys), j) for j in range(nr)]
        want = sorted((a, b) for a in left for b in right if a[1] == b[0])
        outs = {}
        for name, fn in (("nl", nested_loop_join), ("hash", hash_join),
                         ("merge", sort_merge_join), ("inl", index_nested_loop_join)):
            out, work = fn(left, right, 1, 0)
            outs[name] = work
            ok &= sorted(out) == want
        work_ok &= outs["nl"] == nl * nr and outs["hash"] == nl + nr
        trials += 1
    report("nested loop / hash / sort-merge / index NL == brute force (duplicate keys)", ok,
           f"{trials} random joins")
    report("work: nested loop = |L|*|R|, hash = |L| + |R|", work_ok,
           "e.g. 10,000 x 10,000: 100,000,000 vs 20,000")


def check_pooling():
    print("\n6. Connection pooling")
    worst_little, worst_c = 0.0, 0.0
    for rate, tx_ms, c in ((1000, 5.0, 8), (2000, 5.0, 14), (500, 20.0, 14), (3000, 2.0, 9)):
        m = simulate_pool(rate, tx_ms, c, n_tx=30_000, seed=rate)
        load = rate * tx_ms / 1000
        worst_little = max(worst_little, abs(m["mean_busy"] - load) / load)
        worst_c = max(worst_c, abs(m["p_wait"] - erlang_c(c, load)))
    report("Little's law: mean busy connections = arrival rate x hold time",
           worst_little < 0.03, f"worst error {worst_little:.1%} over 4 loads")
    report("simulated P(wait for a connection) == Erlang C", worst_c < 0.03,
           f"worst absolute error {worst_c:.3f}")
    s = session_vs_transaction()
    report("transaction pooling needs ~1% of the connections of session pooling",
           s["transaction"] * 50 < s["session"],
           f"{s['transaction']} vs {s['session']:,} for {s['clients']:,} client threads")


def check_negative_control():
    print("\n7. Negative control")
    where = {"amount": (0, 20_000)}
    rows, io_seq = seq_scan(TABLE, lambda r: r[4] < 20_000)
    _, io_idx = index_scan(TABLE, IDX["amount"], where)
    ratio = io_idx.cost / io_seq.cost
    report("rule-based 'always use the index' at 20% selectivity is >10x slower than a scan",
           ratio > 10, f"{len(rows):,} rows: index scan cost {io_idx.cost:,.0f} vs seq scan "
           f"{io_seq.cost:,.0f} ({ratio:.0f}x)")


def main():
    t0 = time.time()
    check_correctness()
    check_costs()
    check_planner()
    check_composite()
    check_joins()
    check_pooling()
    check_negative_control()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Query check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
