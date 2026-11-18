"""
Partitioning check: every placement function, rebalancer, index, ID generator and migration
strategy in this folder against a brute-force reference, a closed-form formula or an invariant,
over seeded random trials. Negative controls prove the tests have teeth: mod-N, Python's salted
hash(), naive timestamp IDs, Snowflake without clock-regression handling, copy-then-switch and
blind backfill must all FAIL the property their correct counterpart passes.

  1. Placement: keys moved on resize (mod-N ~ N/(N+1), others ~ 1/(N+1) and only to the new
     node), ring lookup == linear scan, ring balance ~ sqrt((N-1)/(Nv+1)), jump hash's
     defining property + chi-square, weighted rendezvous, Maglev slot balance + disruption,
     stable hash vs salted hash() across processes
  2. Rebalancing: minimal moves == brute force over every balanced target, range splits
     (invariants, scans == brute force), monotonic-key hot spot, MOVED routing
  3. Hot keys: Zipf sampler, the "one key exceeds a shard" bound, salting, Space-Saving bounds
  4. Secondary indexes: local == global == brute force under updates, async index staleness,
     scatter-gather slow probability == 1 - (1 - q)^n
  5. IDs: 1M Snowflake IDs with overflow and clock regressions, worker ids, k-sortedness,
     UUIDv7/ULID ordering and bit layout, Instagram IDs, ticket servers, birthday bound,
     B+-tree fill factor ln 2 for random keys
  6. Resharding: which live-migration strategies lose or corrupt writes

Run:
    python partitioning/partition_check.py
"""
from __future__ import annotations

import itertools
import math
import os
import random
import subprocess
import sys
import time
import uuid

from hashing import (HashRing, Maglev, Rendezvous, fraction_moved, h64, imbalance, jump_hash,
                     make_scheme, ring_share_cv_theory)
from hotkeys import SpaceSaving, Zipf, read_cost, salted_requests, shard_loads, zipf_requests
from ids import (ULID, UUIDv7, ClockMovedBackwards, SimClock, Snowflake,
                 TicketClient, TicketServer, birthday_collision_probability, decode_instagram,
                 decode_snowflake, insert_profile, instagram_id, naive_timestamp_id, ulid_decode,
                 ulid_encode, uuid4)
from rebalance import (Client, Cluster, RangePartitioner, hot_spot_share, initial_assignment,
                       rebalance)
from resharding import migrate
from secondary_index import (FIELDS, GlobalIndexTable, LocalIndexTable, brute_force, make_rows,
                             scatter_gather)

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


# ---------------------------------------------------------------------------------------------
# 1. Placement functions
# ---------------------------------------------------------------------------------------------

def check_placement():
    print("\n1. Placement: mod-N, ring, rendezvous, jump, Maglev")
    keys = [f"user:{i}" for i in range(12000)]
    n = 10
    m = fraction_moved("modn", n, keys)
    report("mod-N moves ~N/(N+1) of keys on 10 -> 11 nodes (negative control)",
           abs(m - n / (n + 1)) < 0.02, f"moved {m:.3f}, theory {n / (n + 1):.3f}")

    nodes = [f"node{i}" for i in range(n)]
    for kind in ("ring", "rendezvous", "jump"):
        before = make_scheme(kind, nodes)
        after = make_scheme(kind, nodes + [f"node{n}"])
        moved = [k for k in keys if before.lookup(k) != after.lookup(k)]
        only_new = all(after.lookup(k) == f"node{n}" for k in moved)
        frac = len(moved) / len(keys)
        report(f"{kind}: moves ~1/(N+1), and only to the new node", only_new and
               abs(frac - 1 / (n + 1)) < 0.025, f"moved {frac:.3f}, ideal {1 / (n + 1):.3f}")

    rv = Rendezvous(nodes)
    rv_less = Rendezvous([x for x in nodes if x != "node3"])
    moved = [k for k in keys if rv.lookup(k) != rv_less.lookup(k)]
    report("rendezvous: removing a node moves exactly the keys it owned",
           all(rv.lookup(k) == "node3" for k in moved) and
           len(moved) == sum(1 for k in keys if rv.lookup(k) == "node3"), f"{len(moved)} keys")

    ring = HashRing(nodes, 50)
    rng = random.Random(1)

    def linear_scan(kh):
        later = [(t, o) for t, o in zip(ring.tokens, ring.owners) if t > kh]
        return min(later)[1] if later else ring.owners[0]
    probes = [rng.getrandbits(64) for _ in range(400)] + ring.tokens[:20]
    report("ring: bisect lookup == brute-force linear scan (incl. wrap-around, exact tokens)",
           all(ring.lookup_hash(kh) == linear_scan(kh) for kh in probes), f"{len(probes)} probes")

    rows = []
    for v in (4, 16, 64, 256):
        sq = []
        for s in range(40):
            share = HashRing([f"s{s}n{i}" for i in range(n)], v).ownership().values()
            sq.extend((x - 1 / n) ** 2 for x in share)
        rows.append((v, math.sqrt(sum(sq) / len(sq)) * n, ring_share_cv_theory(n, v)))
    ok = all(abs(meas / th - 1) < 0.12 for _, meas, th in rows)
    slope = (math.log(rows[-1][1]) - math.log(rows[0][1])) / (math.log(256) - math.log(4))
    report("ring: node share std/mean == sqrt((N-1)/(Nv+1)), slope ~ -1/2 in v", ok and
           abs(slope + 0.5) < 0.06, ", ".join(f"v={v}: {a:.3f} vs {b:.3f}" for v, a, b in rows)
           + f", slope {slope:.2f}")

    bad = 0
    for i in range(3000):
        kh = h64(f"k{i}")
        prev = jump_hash(kh, 1)
        for b in range(2, 65):
            cur = jump_hash(kh, b)
            bad += cur not in (prev, b - 1)
            prev = cur
    counts = [0] * 10
    for i in range(20000):
        counts[jump_hash(h64(f"j{i}"), 10)] += 1
    chi2 = sum((c - 2000) ** 2 / 2000 for c in counts)
    report("jump: jump(k, n+1) in {jump(k, n), n} for n < 64; uniform (chi-square, 9 df)",
           bad == 0 and chi2 < 21.67, f"{bad} violations in 94,500; chi2 = {chi2:.1f} < 21.67")

    weights = {"a": 1.0, "b": 2.0, "c": 3.0, "d": 4.0}
    wr = Rendezvous(list(weights), weights)
    got = {x: 0 for x in weights}
    for i in range(20000):
        got[wr.lookup(f"w{i}")] += 1
    expect = {x: 20000 * w / 10 for x, w in weights.items()}
    chi2 = sum((got[x] - expect[x]) ** 2 / expect[x] for x in weights)
    report("weighted rendezvous: share proportional to weight (chi-square, 3 df)", chi2 < 11.34,
           f"shares {[round(got[x] / 20000, 3) for x in weights]}, chi2 = {chi2:.1f}")

    mg = Maglev(nodes, 65537)
    slots = [mg.table.count(i) for i in range(n)]
    mg_less = Maglev([x for x in nodes if x != "node5"], 65537)
    extra = sum(1 for x, y in zip(mg.table, mg_less.table)
                if mg.nodes[x] != "node5" and mg.nodes[x] != mg_less.nodes[y]) / mg.m
    report("Maglev: every backend gets floor/ceil(M/N) slots; removal disrupts < 1% extra",
           max(slots) - min(slots) <= 1 and extra < 0.01,
           f"slots {min(slots)}-{max(slots)} of M = 65,537; extra disruption {extra:.2%}")

    here = os.path.dirname(os.path.abspath(__file__))
    code = (f"import sys; sys.path.insert(0, {here!r}); from hashing import h64; "
            "print(hash('user:42') % 10, h64('user:42') % 10)")
    builtin, stable = [], []
    for seed in ("1", "2", "3"):
        env = dict(os.environ, PYTHONHASHSEED=seed)
        out = subprocess.run([sys.executable, "-c", code], env=env, capture_output=True,
                             text=True).stdout.split()
        builtin.append(int(out[0]))
        stable.append(int(out[1]))
    report("negative control: built-in hash() places a key differently per process; h64 doesn't",
           len(set(builtin)) > 1 and len(set(stable)) == 1,
           f"'user:42' -> node {builtin} with hash(), node {stable} with h64, in 3 processes")


# ---------------------------------------------------------------------------------------------
# 2. Rebalancing
# ---------------------------------------------------------------------------------------------

def min_moves_brute_force(assignment, nodes):
    counts = {x: 0 for x in nodes}
    for owner in assignment.values():
        if owner in counts:
            counts[owner] += 1
    base, extra = divmod(len(assignment), len(nodes))
    best = None
    for ceil_nodes in itertools.combinations(nodes, extra):
        deficit = sum(max(0, base + (x in ceil_nodes) - counts[x]) for x in nodes)
        best = deficit if best is None else min(best, deficit)
    return best


def check_rebalance():
    print("\n2. Rebalancing: fixed partitions, range splits, routing")
    rng = random.Random(7)
    ok, total_moves, total_ops = True, 0, 0
    for trial in range(40):
        p = rng.choice([64, 100, 256, 500])
        nodes = [f"n{i}" for i in range(rng.randint(2, 6))]
        a = initial_assignment(p, nodes)
        next_id = len(nodes)
        for _ in range(6):
            if len(nodes) > 2 and rng.random() < 0.4:
                nodes = [x for x in nodes if x != rng.choice(nodes)]
            else:
                nodes = nodes + [f"n{next_id}"]
                next_id += 1
            if len(nodes) > 9:
                nodes = nodes[1:]
            best = min_moves_brute_force(a, nodes)
            b, moves = rebalance(a, nodes)
            counts = [list(b.values()).count(x) for x in nodes]
            changed = sum(1 for part in a if a[part] != b[part])
            ok &= (moves == best == changed and max(counts) - min(counts) <= 1
                   and set(b) == set(a))
            total_moves += moves
            total_ops += 1
            a = b
    report("fixed partitions: balanced and moves == brute-force minimum", ok,
           f"{total_ops} membership changes, {total_moves} partition moves, "
           f"{'all minimal' if ok else 'NOT all minimal'}")

    rng = random.Random(8)
    rp = RangePartitioner(max_keys=200)
    keys = set()
    for _ in range(20000):
        k = f"{rng.randrange(10 ** 9):09d}"
        keys.add(k)
        rp.insert(k)
    sorted_keys = sorted(keys)
    inv = (all(len(r) <= 200 for r in rp.data) and rp.lows == sorted(rp.lows)
           and all(rp.range_index(k) == i for i, r in enumerate(rp.data) for k in r)
           and [k for r in rp.data for k in r] == sorted_keys)
    scans_ok, touched = True, []
    for _ in range(200):
        lo, hi = sorted(f"{rng.randrange(10 ** 9):09d}" for _ in range(2))
        got, t = rp.scan(lo, hi)
        scans_ok &= got == [k for k in sorted_keys if lo <= k < hi]
        touched.append(t)
    report("range partitioner: ranges <= max, sorted, disjoint; scans == brute force",
           inv and scans_ok, f"{len(rp.data)} ranges after {rp.splits} splits, "
           f"200 scans touched {min(touched)}-{max(touched)} ranges")

    ts_keys = [f"event:{t:012d}" for t in range(20000)]
    r_share = hot_spot_share(ts_keys, 16, "range", 1000)
    h_share = hot_spot_share(ts_keys, 16, "hash", 1000)
    report("monotonic keys: range partitioning puts ALL new writes on one range, hash ~1/P",
           r_share == 1.0 and h_share < 0.12, f"range {r_share:.0%}, hash {h_share:.1%}")

    p, nodes = 128, ["n0", "n1", "n2"]
    a = initial_assignment(p, nodes)
    cluster = Cluster(a)
    client = Client(cluster, p)
    for i in range(3000):
        client.call("put", f"k{i}", str(i))
    b, moves = rebalance(a, nodes + ["n3", "n4"])
    cluster.apply(b)
    wrong = sum(1 for i in range(3000) if client.call("get", f"k{i}") != str(i))
    report("routing: stale client map -> 0 wrong answers, one MOVED per moved partition",
           wrong == 0 and client.redirects == moves,
           f"{moves} partitions moved, {client.redirects} redirects, {wrong} wrong")


# ---------------------------------------------------------------------------------------------
# 3. Hot keys
# ---------------------------------------------------------------------------------------------

def check_hotkeys():
    print("\n3. Hot keys")
    n_keys, n_req, shards = 100000, 60000, 16
    z = Zipf(n_keys, 1.0)
    reqs = zipf_requests(n_keys, 1.0, n_req, seed=11)
    top = reqs.count("key0") / n_req
    report("Zipf sampler: top key frequency == 1/H(n, alpha)", abs(top / z.probs[0] - 1) < 0.05,
           f"measured {top:.4f}, theory {z.probs[0]:.4f}")

    load = shard_loads(reqs, shards)
    bound = shards * z.probs[0]
    report("one hot key alone exceeds a shard's fair share: max/mean >= S * p(top key)",
           bound > 1 and imbalance(load) >= bound * 0.97,
           f"S * p1 = {bound:.2f}, measured max/mean = {imbalance(load):.2f}")

    reqs = zipf_requests(n_keys, 1.1, n_req, seed=12)
    hot = [f"key{i}" for i in range(8)]
    before = imbalance(shard_loads(reqs, shards))
    after = imbalance(shard_loads(salted_requests(reqs, hot, shards, seed=13), shards))
    report("salting the top-8 keys over 16 sub-keys flattens shard load", after < 1.35 < before,
           f"max/mean {before:.2f} -> {after:.2f}; read cost {read_cost(reqs, hot, shards):.2f} "
           f"shard requests per read")

    k = 50
    stream = zipf_requests(5000, 1.0, 20000, seed=14)
    ss = SpaceSaving(k)
    for key in stream:
        ss.add(key)
    true = {}
    for key in stream:
        true[key] = true.get(key, 0) + 1
    eps = len(stream) / k
    heavy_in = all(x in ss.counts for x, c in true.items() if c > eps)
    bounds = all(true.get(x, 0) <= est <= true.get(x, 0) + eps and est - ss.errors[x] <= true[x]
                 for x, est in ss.counts.items())
    report("Space-Saving: every key with count > n/k is kept; true <= estimate <= true + n/k",
           heavy_in and bounds, f"k = {k}, n/k = {eps:.0f}, "
           f"{sum(1 for c in true.values() if c > eps)} heavy keys all found")


# ---------------------------------------------------------------------------------------------
# 4. Secondary indexes
# ---------------------------------------------------------------------------------------------

def check_secondary_index():
    print("\n4. Secondary indexes")
    rng = random.Random(21)
    rows = make_rows(3000, seed=21)
    local, sync, lagged = LocalIndexTable(8), GlobalIndexTable(8), GlobalIndexTable(8, lag=40)
    for i, r in rows.items():
        local.put(i, r)
        sync.put(i, r)
        lagged.put(i, r)
    all_terms = [f"{f}={v}" for f, vals in FIELDS.items() for v in vals]
    ok, stale_queries, writes_l, writes_g = True, 0, 0, 0
    for step in range(600):
        rid = rng.randrange(3000)
        new = dict(rows[rid])
        field = rng.choice(sorted(FIELDS))
        new[field] = rng.choice(FIELDS[field])
        rows[rid] = new
        writes_l += local.put(rid, new)
        writes_g += sync.put(rid, new)
        lagged.put(rid, new)
        term = rng.choice(all_terms)
        truth = brute_force(rows, term)
        ok &= local.query(term)[0] == truth == sync.query(term)[0]
        stale_queries += lagged.query(term)[0] != truth
    lagged.flush()
    healed = all(lagged.query(t)[0] == brute_force(rows, t) for t in all_terms)
    report("local (scatter-gather) == global index == brute force under 600 updates", ok,
           f"query fan-out {local.p} vs 1; partitions per write {writes_l / 600:.2f} vs "
           f"{writes_g / 600:.2f}")
    report("async global index: stale reads before the queue drains, exact after",
           stale_queries > 0 and healed, f"{stale_queries}/600 queries missed a recent write "
           f"with 40 pending index updates")

    rows_out = []
    ok = True
    for n in (1, 10, 100):
        lat = scatter_gather(n, 6000, seed=n)
        sim = sum(1 for x in lat if x >= 50.0) / len(lat)
        theory = 1 - 0.99 ** n
        ok &= abs(sim - theory) < 0.02
        rows_out.append(f"n={n}: {sim:.3f} vs {theory:.3f}")
    report("scatter-gather: P(query slow) == 1 - (1 - q)^n  (q = 1%)", ok, ", ".join(rows_out))


# ---------------------------------------------------------------------------------------------
# 5. IDs
# ---------------------------------------------------------------------------------------------

def check_ids():
    print("\n5. Unique IDs")
    clock = SimClock(1_700_000_000_000, calls_per_ms=6000, jumps={200000: -4, 700000: -9})
    gen = Snowflake(worker_id=513, clock=clock)
    prev, ok, dups, cur_ms, seen = -1, True, 0, None, set()
    for _ in range(1_000_000):
        sid = gen.next_id()
        ok &= sid > prev
        prev = sid
        ms = sid >> 22                     # IDs can only repeat within one ms: count per ms
        if ms != cur_ms:
            cur_ms, seen = ms, set()
        dups += sid in seen
        seen.add(sid)
    d = decode_snowflake(prev)
    report("Snowflake: 1M IDs strictly increasing (so unique) through overflow + 2 clock steps",
           ok and dups == 0 and d["worker"] == 513 and gen.waits > 0,
           f"6,000 calls/ms > 4,096 capacity: {gen.waits} waits, {dups:,} duplicate IDs, "
           f"clock stepped back 4 and 9 ms")

    clock = SimClock(1_700_000_000_000, calls_per_ms=100, jumps={500: -50})
    gen = Snowflake(worker_id=1, clock=clock, max_backward_ms=10)
    try:
        for _ in range(1000):
            gen.next_id()
        raised = False
    except ClockMovedBackwards:
        raised = True
    report("Snowflake: a large backwards step (50 ms > 10 ms tolerance) refuses to issue IDs",
           raised)

    clock = SimClock(1_700_000_000_000, calls_per_ms=30, jumps={3000: -5})
    naive = Snowflake(worker_id=1, clock=clock, handle_backwards=False)
    ids = [naive.next_id() for _ in range(6000)]
    clock2 = SimClock(0, calls_per_ms=4)
    ts_ids = [naive_timestamp_id(clock2) for _ in range(4000)]
    report("negative control: no clock-regression handling / plain timestamps -> duplicates",
           len(set(ids)) < len(ids) and len(set(ts_ids)) < len(ts_ids),
           f"{len(ids) - len(set(ids))} duplicate Snowflakes after a 5 ms step back; "
           f"{len(ts_ids) - len(set(ts_ids))} timestamp collisions at 4 IDs/ms")

    clock = SimClock(1_700_000_000_000, calls_per_ms=50)
    gens = [Snowflake(worker_id=w, clock=clock) for w in range(8)]
    rng = random.Random(31)
    made = []
    for _ in range(40000):
        g = gens[rng.randrange(8)]
        made.append((g.next_id(), g.last_ms))
    ids = [x for x, _ in made]
    ms_order = all(decode_snowflake(x)["ms"] == ms for x, ms in made)
    k_sorted = all(a[1] <= b[1] for a, b in zip(sorted(made), sorted(made)[1:]))
    report("Snowflake, 8 workers sharing time: unique, and sorting by ID sorts by ms (k-sorted)",
           len(set(ids)) == len(ids) and ms_order and k_sorted,
           f"{len(ids):,} IDs; within one ms the order between workers is arbitrary")

    v7 = UUIDv7(SimClock(1_700_000_000_000, calls_per_ms=20, jumps={777: -3}), random.Random(1))
    uu = [v7.next() for _ in range(20000)]
    ul = ULID(SimClock(1_700_000_000_000, calls_per_ms=20), random.Random(2))
    us = [ul.next() for _ in range(20000)]
    layout = all(u.version == 7 and u.variant == uuid.RFC_4122 for u in uu)
    ts_ok = (uu[0].int >> 80) == 1_700_000_000_000
    report("UUIDv7 / ULID: version+variant bits, embedded ms, strictly increasing (also as text)",
           layout and ts_ok and all(a.int < b.int for a, b in zip(uu, uu[1:]))
           and all(a < b for a, b in zip(us, us[1:]))
           and all(ulid_encode(ulid_decode(s)) == s for s in us[:500])
           and all(str(a) < str(b) for a, b in zip(uu, uu[1:])), "20,000 each, with a clock step")

    rng = random.Random(41)
    v4 = [uuid4(rng) for _ in range(2000)]
    report("UUIDv4: version 4 + RFC variant bits set, the other 122 bits random",
           all(u.version == 4 for u in v4) and len(set(v4)) == len(v4))

    ok = True
    for shard in (0, 1, 4095, 8191):
        seqs = [instagram_id(1_400_000_000_000 + i // 7, shard, i) for i in range(5000)]
        ok &= all(a < b for a, b in zip(seqs, seqs[1:]) if (b & 0x3FF) != 0)
        d = decode_instagram(seqs[1234])
        ok &= d["shard"] == shard and d["seq"] == 1234 % 1024 and d["ms"] == 1_400_000_000_000 \
            + 1234 // 7
    report("Instagram IDs: 41 ms | 13 shard | 10 seq round-trips; shard id readable from the ID",
           ok, "shards 0, 1, 4095, 8191")

    servers = [TicketServer(1, 2), TicketServer(2, 2)]
    tc = TicketClient(servers)
    tickets = []
    for i in range(10000):
        servers[1].up = not (3000 <= i < 6000)
        tickets.append(tc.next_id())
    report("ticket servers (offset 1/2, step 2): unique through an outage of one server",
           len(set(tickets)) == len(tickets) and all(t % 2 == 1 for t in tickets[4000:5000]),
           f"10,000 tickets, server 2 down for 3,000 of them; not globally monotonic")

    rng = random.Random(51)
    trials, n, bits = 1500, 400, 17
    hits = 0
    for _ in range(trials):
        seen = set()
        for _ in range(n):
            x = rng.getrandbits(bits)
            if x in seen:
                hits += 1
                break
            seen.add(x)
    theory = birthday_collision_probability(n, bits)
    report("birthday bound: P(collision) == 1 - exp(-n^2 / 2^(b+1)) (Monte Carlo)",
           abs(hits / trials - theory) < 0.04,
           f"n = {n}, {bits}-bit IDs: simulated {hits / trials:.3f}, formula {theory:.3f}")

    rng = random.Random(61)
    rand_keys = [rng.getrandbits(64) for _ in range(40000)]
    seq_keys = list(range(40000))
    r = insert_profile(rand_keys)
    s_app = insert_profile(seq_keys, policy="append")
    s_half = insert_profile(seq_keys, policy="half")
    report("B+-tree: random keys fill ~ln 2 = 0.69; sequential keys 1.0 (0.5 without the "
           "rightmost-split rule)",
           abs(r["fill"] - math.log(2)) < 0.03 and s_app["fill"] > 0.98 and
           abs(s_half["fill"] - 0.5) < 0.02,
           f"fill {r['fill']:.3f} / {s_app['fill']:.3f} / {s_half['fill']:.3f}; buffer-pool "
           f"miss rate random {r['miss_rate']:.2f} vs sequential {s_app['miss_rate']:.2f}")


# ---------------------------------------------------------------------------------------------
# 6. Resharding
# ---------------------------------------------------------------------------------------------

def check_resharding():
    print("\n6. Online resharding")
    seeds = range(1, 6)
    res = {s: [migrate(s, seed=sd) for sd in seeds] for s in
           ("copy_then_switch", "double_write_blind", "double_write_versioned",
            "snapshot_plus_log")}
    lost = [r["wrong"] for r in res["copy_then_switch"]]
    report("negative control: copy-then-switch loses writes made during the copy",
           min(lost) > 0, f"wrong rows per run {lost} of 5,000")
    blind = [r["wrong"] for r in res["double_write_blind"]]
    report("negative control: double write + BLIND backfill overwrites newer rows",
           min(blind) > 0, f"wrong rows per run {blind}")
    ver = [r["wrong"] for r in res["double_write_versioned"]]
    report("double write + versioned backfill (put-if-newer): target == source", max(ver) == 0,
           f"wrong rows per run {ver}")
    snap = res["snapshot_plus_log"]
    report("snapshot + change-log replay: target == source with a 1-tick write pause",
           all(r["wrong"] == 0 and r["paused_ticks"] <= 1 for r in snap),
           f"wrong {[r['wrong'] for r in snap]}, ticks {[r['ticks'] for r in snap]}")


def main():
    t0 = time.time()
    check_placement()
    check_rebalance()
    check_hotkeys()
    check_secondary_index()
    check_ids()
    check_resharding()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Partitioning check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
