"""
Correctness checks for everything in replication/: every clock, CRDT, Merkle diff, replication
mode and quorum rule is tested against its definition (brute-force happens-before, a sequential
specification, a closed-form probability, or an invariant such as "no acknowledged write is
lost") over many seeded random trials. Negative controls show that deliberately broken variants
FAIL the same tests, so the tests have teeth.

  1. clocks: vector clocks == brute-force happens-before; Lamport and HLC respect it; HLC
     stays within the clock skew of physical time
  2. state-based CRDTs: merge is commutative, associative, idempotent; replicas converge under
     random delivery with duplicates; a naive counter merge overcounts (negative control)
  3. RGA and OT: RGA replicas converge under random order + duplicates; OT satisfies TP1 but
     not TP2; index-based edits without transformation diverge (negative control)
  4. Merkle anti-entropy finds exactly the differing keys with O(d log n) hashes
  5. single leader: no acked write lost with semi-sync/sync failover; async loses them
     (negative control); read-your-writes, monotonic reads and consistent prefix fixes;
     row-based vs statement-based logs; follower bootstrap from snapshot + log
  6. leaderless: R + W > N sees the latest write; PBS model == cluster == closed form;
     siblings; sloppy quorum + hinted handoff; read repair; Merkle anti-entropy; availability
  7. last-writer-wins with skewed clocks loses writes (negative control); vector clocks don't
  8. failure detection: phi == its integral definition and is calibrated (10^-phi mistakes) when
     arrivals are normal; one phi threshold adapts per link where a fixed timeout tuned on a quiet
     link floods false positives under GC pauses (negative control); SWIM's preference rules
     are order-independent (last-arrival-wins is not); first detection ~ e/(e-1) periods;
     round-robin bounds probe gaps by 2n - 1 (random does not); per-probe false-suspicion
     probability == closed form; suspicion stops false removals (basic SWIM does not);
     dissemination grows like ln n at a constant ~2 messages per member per period

Run:
    python replication/replication_check.py
"""
from __future__ import annotations

import math
import random
import time

from clocks import (happens_before_matrix, lww_lost_writes, random_history, vc_compare)
from crdt import (RGA, GCounter, LWWRegister, MVRegister, ORSet, PNCounter, gossip_rounds,
                  naive_index_apply, ot_apply, ot_transform)
from leader_follower import (bootstrap_follower, consistent_prefix, failover, leader_execute,
                             monotonic_reads, read_your_writes, row_replica, simulate,
                             statement_replica)
from leaderless import (Cluster, cluster_consistency, context_of, pbs_consistency,
                        pbs_no_propagation_closed_form, strict_availability_closed_form,
                        write_availability)
from membership import (ALIVE, BUSY, DEAD, QUIET, SUSPECT, FixedTimeout, PhiAccrual,
                        detection_run, detector_run, false_positive_run, false_probe_formula,
                        first_detection_formula, heartbeat_link, overrides,
                        probe_gaps)
from merkle import MerkleTree, diff, make_replicas

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


# ---------------------------------------------------------------- 1. clocks

def check_clocks():
    print("\n1. Clocks: Lamport, vector, hybrid logical")
    pairs = vc_ok = lam_ok = hlc_ok = lam_false_order = concurrent = 0
    hlc_bound_ok, mono_ok, max_c, max_gap, max_skew = True, True, 0, 0, 0
    for seed in range(150):
        events, clocks = random_history(4, 40, seed, max_skew_ms=20.0, step_ms=0.5)
        hb = happens_before_matrix(events)
        for i, a in enumerate(events):
            for j, b in enumerate(events):
                if i >= j:
                    continue
                pairs += 1
                a_b, b_a = bool(hb[j] >> i & 1), bool(hb[i] >> j & 1)
                truth = "before" if a_b else "after" if b_a else "concurrent"
                vc_ok += vc_compare(a.vc, b.vc) == truth
                if a_b:
                    lam_ok += a.lamport < b.lamport
                    hlc_ok += a.hlc < b.hlc
                else:
                    lam_ok += 1
                    hlc_ok += 1
                if truth == "concurrent":
                    concurrent += 1
                    lam_false_order += a.lamport != b.lamport
        last = {}
        skew = max(c.read(e.true_ms) for c in clocks for e in events[-1:]) - \
            min(c.read(e.true_ms) for c in clocks for e in events[-1:])
        max_skew = max(max_skew, skew)
        for e in events:
            if e.proc in last and not e.hlc > last[e.proc]:
                mono_ok = False
            last[e.proc] = e.hlc
            gap = e.hlc[0] - e.pt
            max_gap, max_c = max(max_gap, gap), max(max_c, e.hlc[1])
            if gap > 21:
                hlc_bound_ok = False
    report("vector-clock comparison == brute-force happens-before", vc_ok == pairs,
           f"{pairs:,} event pairs in 150 random executions")
    report("Lamport and HLC: a -> b implies ts(a) < ts(b)", lam_ok == pairs and hlc_ok == pairs,
           f"Lamport also orders {lam_false_order:,} of {concurrent:,} concurrent pairs: "
           f"it cannot detect concurrency")
    report("HLC is monotone per process and l - pt stays within the clock skew",
           mono_ok and hlc_bound_ok,
           f"max l - pt = {max_gap} ms with skew up to 20 ms; max counter c = {max_c}")


# ---------------------------------------------------------------- 2. state-based CRDTs

def _random_op(kind, st, r, step, rng, expected):
    name = f"R{r}"
    if kind == "G":
        n = rng.randint(1, 5)
        expected[0] += n
        return st.increment(name, n)
    if kind == "PN":
        n = rng.randint(1, 5)
        if rng.random() < 0.4:
            expected[0] -= n
            return st.decrement(name, n)
        expected[0] += n
        return st.increment(name, n)
    if kind == "LWW":
        return st.assign(f"v{step}", step, name)
    if kind == "MV":
        return st.assign(name, f"v{step}")
    elem = rng.choice("abcd")
    if rng.random() < 0.6:
        return st.add(elem, (name, step))
    return st.remove(elem)


FACTORIES = {"G": GCounter, "PN": PNCounter, "LWW": LWWRegister, "MV": MVRegister, "OR": ORSet}


def run_crdt(kind, seed, n_rep=3, steps=40):
    """Replicas do random ops and receive random (possibly duplicated, reordered, stale)
    state snapshots. Returns (pool of states seen, final replicas, expected counter value)."""
    rng = random.Random(seed)
    reps = [FACTORIES[kind]() for _ in range(n_rep)]
    in_flight, pool, expected = [], [], [0]
    for step in range(1, steps + 1):
        r = rng.randrange(n_rep)
        if in_flight and rng.random() < 0.4:
            dst, state = in_flight.pop(rng.randrange(len(in_flight)))
            reps[dst] = reps[dst].merge(state)
            if rng.random() < 0.3:
                in_flight.append((dst, state))          # duplicate delivery
        else:
            reps[r] = _random_op(kind, reps[r], r, step, rng, expected)
            in_flight.append((rng.randrange(n_rep), reps[r]))
        pool.append(reps[r])
    finals = [(dst, src) for src in reps for dst in range(n_rep)] * 2
    rng.shuffle(finals)
    for dst, src in finals + in_flight:
        reps[dst] = reps[dst].merge(src)
    return pool, reps, expected[0]


def check_crdts():
    print("\n2. State-based CRDTs: semilattice laws and convergence")
    for kind in ("G", "PN", "LWW", "MV", "OR"):
        laws = trials = 0
        for seed in range(60):
            pool, _, _ = run_crdt(kind, seed)
            rng = random.Random(seed)
            for _ in range(20):
                a, b, c = (rng.choice(pool) for _ in range(3))
                trials += 1
                laws += (a.merge(b).state() == b.merge(a).state()
                         and a.merge(b).merge(c).state() == a.merge(b.merge(c)).state()
                         and a.merge(a).state() == a.state())
        conv = value_ok = 0
        for seed in range(200):
            _, reps, expected = run_crdt(kind, 1000 + seed)
            conv += len({r.state() for r in reps}) == 1
            if kind in ("G", "PN"):
                value_ok += reps[0].value() == expected
            else:
                value_ok += 1
        names = {"G": "G-Counter", "PN": "PN-Counter", "LWW": "LWW-Register",
                 "MV": "MV-Register", "OR": "OR-Set"}
        report(f"{names[kind]}: commutative, associative, idempotent; replicas converge",
               laws == trials and conv == 200 and value_ok == 200,
               f"{trials:,} law triples, {conv}/200 runs converged"
               + (f", value == true count in {value_ok}/200" if kind in ("G", "PN") else ""))

    a = ORSet().add("x", ("A", 1))
    b = a.merge(ORSet())
    a, b = a.remove("x"), b.add("x", ("B", 2))
    report("OR-Set: an add concurrent with a remove wins", "x" in a.merge(b).value()
           and "x" in b.merge(a).value(), f"merged value {sorted(a.merge(b).value())}")

    class NaiveCounter(GCounter):
        """Broken: merge ADDS the other replica's counts (treats a state as a delta)."""

        def merge(self, other):
            out = dict(self.counts)
            for k, v in other.counts.items():
                out[k] = out.get(k, 0) + v
            return NaiveCounter(out)

        def increment(self, replica, n=1):
            out = dict(self.counts)
            out[replica] = out.get(replica, 0) + n
            return NaiveCounter(out)

    wrong = 0
    worst = 1.0
    for seed in range(200):
        rng = random.Random(seed)
        reps = [NaiveCounter() for _ in range(3)]
        total = 0
        for _ in range(10):
            r = rng.randrange(3)
            reps[r] = reps[r].increment(f"R{r}", 1)
            total += 1
        for _ in range(6):
            src, dst = rng.randrange(3), rng.randrange(3)
            reps[dst] = reps[dst].merge(reps[src])
        wrong += reps[0].value() != total
        worst = max(worst, reps[0].value() / total)
    report("negative control: merge = sum (not idempotent) overcounts under re-delivery",
           wrong > 150, f"{wrong}/200 runs wrong, worst {worst:.1f}x the true count")

    rounds = {f: gossip_rounds(500, f, seed=1) for f in (1, 2, 4)}
    report("gossip of a G-Set reaches all 500 replicas, faster with more fanout",
           rounds[1] > rounds[2] > rounds[4] and rounds[1] < 40,
           ", ".join(f"fanout {f}: {r} rounds" for f, r in rounds.items()))


# ---------------------------------------------------------------- 3. RGA and OT

def _rga_trial(seed, n_rep=3, n_ops=30):
    rng = random.Random(seed)
    reps = [RGA(f"R{i}") for i in range(n_rep)]
    base = [reps[0].insert(i, ch) for i, ch in enumerate("hello")]
    for r in reps[1:]:
        for op in base:
            r.apply(op)
    log = []
    for _ in range(n_ops):
        r = reps[rng.randrange(n_rep)]
        if log and rng.random() < 0.3:
            r.apply(rng.choice(log))                      # partial, out-of-order delivery
            continue
        n = len(r.text())
        if n and rng.random() < 0.35:
            log.append(r.delete(rng.randrange(n)))
        else:
            log.append(r.insert(rng.randrange(n + 1), rng.choice("abcxyz")))
    for r in reps:
        msgs = log + rng.sample(log, len(log) // 2)       # every op, some twice
        rng.shuffle(msgs)
        for op in msgs:
            r.apply(op)
    return reps


def check_rga_ot():
    print("\n3. Collaborative text: RGA (CRDT) and OT")
    conv = 0
    lengths = []
    for seed in range(300):
        reps = _rga_trial(seed)
        conv += len({r.text() for r in reps}) == 1 and not any(r.pending for r in reps)
        lengths.append(len(reps[0].text()))
    report("RGA: replicas converge under random order and duplicate delivery", conv == 300,
           f"{conv}/300 runs, 3 replicas x 30 concurrent edits, final text "
           f"{min(lengths)}-{max(lengths)} chars")

    rng = random.Random(5)
    spec_ok = 0
    for _ in range(200):
        r, s = RGA("solo"), ""
        for _ in range(25):
            if s and rng.random() < 0.3:
                p = rng.randrange(len(s))
                r.delete(p)
                s = s[:p] + s[p + 1:]
            else:
                p, ch = rng.randrange(len(s) + 1), rng.choice("abc")
                r.insert(p, ch)
                s = s[:p] + ch + s[p:]
        spec_ok += r.text() == s
    report("RGA with one writer == plain string editing (sequential spec)", spec_ok == 200,
           f"{spec_ok}/200 random edit scripts")

    def rand_op(s, site):
        if s and rng.random() < 0.5:
            return ("del", rng.randrange(len(s)))
        return ("ins", rng.randrange(len(s) + 1), rng.choice("xyz"), site)

    tp1 = tp2_div = naive_div = 0
    n = 3000
    for _ in range(n):
        s = "".join(rng.choice("abc") for _ in range(rng.randint(1, 5)))
        a, b, c = rand_op(s, 1), rand_op(s, 2), rand_op(s, 3)
        left = ot_apply(ot_apply(s, a), ot_transform(b, a))
        right = ot_apply(ot_apply(s, b), ot_transform(a, b))
        tp1 += left == right
        naive_div += (naive_index_apply(naive_index_apply(s, a), b)
                      != naive_index_apply(naive_index_apply(s, b), a))
        c1 = ot_transform(ot_transform(c, a), ot_transform(b, a))
        c2 = ot_transform(ot_transform(c, b), ot_transform(a, b))
        tp2_div += ot_apply(left, c1) != ot_apply(right, c2)
    report("OT: TP1 holds (two sites, one concurrent op each, same document)", tp1 == n,
           f"{tp1}/{n} random op pairs")
    report("OT: TP2 fails for 3 concurrent ops without a central order (why Jupiter/Docs "
           "serialize through a server)", tp2_div > 0, f"{tp2_div}/{n} triples diverge")
    report("negative control: index-based edits applied without transformation diverge",
           naive_div > n // 4, f"{naive_div}/{n} pairs end with different documents")


# ---------------------------------------------------------------- 4. Merkle

def check_merkle():
    print("\n4. Merkle-tree anti-entropy")
    exact = bound_ok = 0
    worst_ratio, trials = 0.0, 0
    for seed in range(40):
        d = [0, 1, 3, 10, 30, 100][seed % 6]
        a, b = make_replicas(3000, d, seed)
        ta, tb = MerkleTree(a, 10), MerkleTree(b, 10)
        keys, st = diff(ta, tb)
        truth = {k for k in set(a) | set(b) if a.get(k) != b.get(k)}
        exact += keys == truth
        bound = 1 + 2 * d * 10
        bound_ok += st["hashes"] <= bound and st["rounds"] <= 11
        if d:
            worst_ratio = max(worst_ratio, st["hashes"] / bound)
        trials += 1
    report("diff() finds exactly the keys that differ (brute-force set comparison)",
           exact == trials, f"{trials} replica pairs of ~3,000 keys, 0-100 differences")
    report("hashes exchanged <= 1 + 2 * d * depth, in depth + 1 round trips", bound_ok == trials,
           f"worst case used {worst_ratio:.0%} of the bound; naive exchange = 3,000 hashes")
    rng = random.Random(3)
    a, _ = make_replicas(2000, 0, 3)
    t = MerkleTree(a, 9)
    for _ in range(200):
        k = rng.choice(sorted(a))
        if rng.random() < 0.2:
            a.pop(k)
            t.update(k, None)
        else:
            a[k] = rng.randrange(10 ** 6)
            t.update(k, a[k])
    report("incremental update (rehash one path) == rebuild from scratch",
           t.root() == MerkleTree(a, 9).root(), "200 random updates and deletes, depth 9")


# ---------------------------------------------------------------- 5. single leader

def check_single_leader():
    print("\n5. Single-leader replication")
    safe = trials = 0
    for seed in range(6):
        for mode, tmo in (("semisync", float("inf")), ("sync", float("inf"))):
            run = simulate(4000, mode=mode, seed=seed, stall=(2000.0, 2600.0),
                           semisync_timeout_ms=tmo, slow_follower=2.0)
            for crash in (1000.0, 2300.0, 2600.0, 3500.0):
                trials += 1
                safe += failover(run, crash)[0] == 0
    report("semi-sync / sync + promote most up-to-date: no acknowledged write lost",
           safe == trials, f"{trials} failovers, incl. during a 600 ms replication stall")
    run = simulate(4000, mode="async", seed=1, stall=(2000.0, 2600.0))
    lost, acked = failover(run, 2600.0)
    run_t = simulate(4000, mode="semisync", seed=1, stall=(2000.0, 2600.0),
                     semisync_timeout_ms=100.0)
    lost_t, _ = failover(run_t, 2600.0)
    report("negative control: async (or semi-sync after its timeout) failover loses acked "
           "writes", lost > 0 and lost_t > 0,
           f"async lost {lost} of {acked:,}; semi-sync with 100 ms timeout lost {lost_t}")
    run_r = simulate(4000, mode="semisync", seed=2, stall=(2000.0, 2600.0), stalled={1, 2})
    worst = max(failover(run_r, 2600.0, promote="random", seed=s)[0] for s in range(10))
    report("negative control: semi-sync but promoting a lagging follower loses acked writes",
           worst > 0 and failover(run_r, 2600.0)[0] == 0,
           f"up to {worst} lost vs 0 when promoting the most up-to-date one")

    run = simulate(6000, mode="async", seed=3, slow_follower=2.5)
    stale, _ = read_your_writes(run, 2.0)
    stale_t, leader = read_your_writes(run, 2.0, lsn_token=True)
    report("read-your-writes: LSN token removes stale reads", stale > 0.1 and stale_t == 0,
           f"read 2 ms after ack: {stale:.1%} stale from a random follower, 0 with the token "
           f"({leader:.1%} routed to the leader)")
    mono = monotonic_reads(run, 0.5)
    mono_s = monotonic_reads(run, 0.5, sticky=True)
    cp = consistent_prefix(1.0)
    cp_s = consistent_prefix(1.0, same_partition=True)
    report("monotonic reads (sticky replica) and consistent prefix (same partition)",
           mono > 0 and mono_s == 0 and cp > 0 and cp_s == 0,
           f"time-travel reads {mono:.1%} -> 0; answer-before-question {cp:.1%} -> 0")

    rng = random.Random(4)
    diverged = bootstrap_ok = 0
    for seed in range(50):
        stmts = [rng.choice([("set", f"k{rng.randrange(20)}", rng.randrange(100)),
                             ("set_random", f"k{rng.randrange(20)}"),
                             ("set_now", f"k{rng.randrange(20)}")]) for _ in range(40)]
        leader, row_log = leader_execute(stmts, seed)
        diverged += statement_replica(stmts, seed + 1000) != leader
        same_row = row_replica(row_log) == leader
        bootstrap_ok += same_row and bootstrap_follower(row_log, rng.randrange(41)) == leader
    report("row-based log replicas == leader; new follower from snapshot + log == leader",
           bootstrap_ok == 50, f"50 random workloads, snapshot at a random LSN")
    report("negative control: statement-based replay of RAND()/NOW() diverges", diverged == 50,
           f"{diverged}/50 replicas differ from the leader")


# ---------------------------------------------------------------- 6. leaderless

def check_leaderless():
    print("\n6. Leaderless (Dynamo-style) replication")
    stale = {}
    for R, W in ((2, 2), (1, 3), (1, 1)):
        c = Cluster(n_nodes=5, N=3, R=R, W=W, seed=7, read_repair=False)
        rng = random.Random(7)
        bad = 0
        for i in range(300):
            key = f"k{rng.randrange(20)}"
            _, got = c.get(key)
            c.put(key, i, context_of(got))
            _, got = c.get(key)
            bad += not any(v.value == i for v in got)
        stale[(R, W)] = bad
    report("R + W > N: every read sees the latest acknowledged write (no failures)",
           stale[(2, 2)] == 0 and stale[(1, 3)] == 0 and stale[(1, 1)] > 0,
           f"R2W2 {stale[(2, 2)]}, R1W3 {stale[(1, 3)]} stale of 300; R1W1 {stale[(1, 1)]} "
           f"stale (R + W <= N)")

    mc = pbs_consistency(3, 1, 1, 0.5, 3000, seed=11)
    cl = cluster_consistency(3, 1, 1, 0.5, 1500, seed=12)
    closed = pbs_no_propagation_closed_form(5, 2, 2)
    mc_np = pbs_consistency(5, 2, 2, 0.0, 20000, seed=13, propagate=False)
    report("PBS: Monte Carlo == the real cluster; no-propagation case == C(N-W,R)/C(N,R)",
           abs(mc - cl) < 0.04 and abs(closed - mc_np) < 0.01,
           f"N3 R1 W1 t=0.5 ms: model {mc:.3f} vs cluster {cl:.3f}; "
           f"N5 R2 W2: closed form {closed:.3f} vs {mc_np:.3f}")

    c = Cluster(seed=3)
    key = "cart:bob"
    _, v0 = c.put(key, "base")
    h = c.home(key)
    h[0].up = False
    c.put(key, "from-B-side", context_of([v0]))
    h[0].up, h[1].up = True, False
    c.put(key, "from-A-side", context_of([v0]))
    h[1].up = True
    c.sim.run_for(300.0)
    _, sib = c.get(key, R=3)
    c.put(key, "merged", context_of(sib))
    c.sim.run_for(300.0)
    _, after = c.get(key, R=3)
    report("concurrent writes become siblings; a write with their merged context resolves them",
           len(sib) == 2 and [v.value for v in after] == ["merged"],
           f"{[v.value for v in sib]} -> {[v.value for v in after]}")

    c = Cluster(seed=4)
    key = "user:42"
    home = c.home(key)
    home[2].up = False
    ok_strict, _ = c.put(key, "v1", W=3, sloppy=False, timeout=50.0)
    ok_sloppy, _ = c.put(key, "v1", W=3, sloppy=True)
    holders = [n for n in c.nodes if n not in home and n.data.get(key)]
    hinted = sum(len(n.hints) for n in c.nodes)
    home[2].up = True
    c.sim.run_for(500.0)
    all_home = all(any(v.value == "v1" for v in n.data.get(key, [])) for n in home)
    cleaned = not any(n.hints for n in c.nodes) and not any(
        n.data.get(key) for n in c.nodes if n not in home)
    report("sloppy quorum + hinted handoff: write succeeds with a home node down, then converges",
           (not ok_strict) and ok_sloppy and hinted == 1 and all_home and cleaned,
           f"strict W=3 failed, sloppy W=3 ok via {holders}; after recovery all 3 home nodes "
           f"hold v1, hints cleared")

    c = Cluster(seed=5, sloppy=False)
    key = "page:7"
    home = c.home(key)
    c.put(key, "old")
    c.sim.run_for(100.0)
    home[1].up = False
    c.put(key, "new", context_of(c.get(key)[1]))
    home[1].up = True
    stale_before = [v.value for v in home[1].data[key]]
    c.get(key, R=3)
    c.sim.run_for(100.0)
    report("read repair: a read pushes the newest version to the stale replica",
           stale_before == ["old"] and [v.value for v in home[1].data[key]] == ["new"],
           f"{home[1].name} had {stale_before}, now {[v.value for v in home[1].data[key]]}")

    c = Cluster(n_nodes=6, seed=6, sloppy=False, read_repair=False)
    rng = random.Random(6)
    for i in range(400):
        for n in c.nodes:
            n.up = rng.random() > 0.15
        c.put(f"k{i % 150}", i, W=1, timeout=20.0)
    for n in c.nodes:
        n.up = True
    c.sim.run_for(200.0)

    def disagreements():
        bad = 0
        for i in range(150):
            states = {repr(sorted(v.key() for v in n.data.get(f"k{i}", [])))
                      for n in c.home(f"k{i}")}
            bad += len(states) > 1
        return bad
    before = disagreements()
    repaired = hashes = 0
    for a in c.nodes:
        for b in c.nodes:
            if a.name < b.name:
                keys, st = c.anti_entropy(a, b)
                repaired += len(keys)
                hashes += st["hashes"]
    report("Merkle anti-entropy over every replica pair makes all home replicas agree",
           before > 0 and disagreements() == 0,
           f"{before} of 150 keys disagreed; {repaired} key repairs, {hashes:,} hashes compared")

    p = 0.2
    strict = write_availability(8, 3, 2, p, 4000, seed=8, sloppy=False)
    sloppy = write_availability(8, 3, 2, p, 4000, seed=8, sloppy=True)
    closed = strict_availability_closed_form(3, 2, p)
    report("write availability: strict quorum == binomial formula; sloppy is higher",
           abs(strict - closed) < 0.02 and sloppy > strict,
           f"p_down 0.2, N3 W2: strict {strict:.3f} (formula {closed:.3f}), sloppy {sloppy:.3f}")


# ---------------------------------------------------------------- 7. LWW

def check_lww():
    print("\n7. Last-writer-wins and clock skew")
    lost0 = lww_lost_writes(0.0, 10.0, 20000, seed=2)
    lost20 = lww_lost_writes(20.0, 10.0, 20000, seed=2)
    report("negative control: LWW silently drops causally later writes once skew ~ gap",
           lost0 == 0 and lost20 > 0.05,
           f"10 ms between writes: skew 0 -> {lost0:.1%} lost, skew 20 ms -> {lost20:.1%} lost")
    a = MVRegister().assign("A", "x")
    b = MVRegister().assign("B", "y")
    later = a.merge(b).assign("A", "z")
    lww = LWWRegister().assign("x", 105, "A").merge(LWWRegister().assign("y", 100, "B"))
    report("version vectors keep concurrent writes (siblings) and order causal ones",
           a.merge(b).values() == ["x", "y"] and later.values() == ["z"]
           and lww.value() == "x",
           "MV-register: ['x', 'y'] then ['z']; LWW keeps only 'x' and drops 'y'")


# ---------------------------------------------------------------- 8. failure detection

def _simpson_tail(x: float, mean: float, std: float, steps: int = 4000) -> float:
    """P(X > x) for X ~ N(mean, std) by integrating the density numerically (brute force)."""
    hi = mean + 40 * std
    if x >= hi:
        return 0.0
    h = (hi - x) / steps
    f = lambda u: math.exp(-0.5 * ((u - mean) / std) ** 2) / (std * math.sqrt(2 * math.pi))  # noqa: E731
    total = f(x) + f(hi) + sum((4 if i % 2 else 2) * f(x + i * h) for i in range(1, steps))
    return total * h / 3


def check_failure_detection():
    print("\n8. Failure detection: phi accrual and SWIM")
    det = PhiAccrual(window=200)
    rng = random.Random(5)
    t = 0.0
    for _ in range(300):
        t += rng.gauss(1000.0, 40.0)
        det.heartbeat(t)
    mean, std = det.mean_std()
    worst = 0.0
    for dt in (900.0, 1000.0, 1080.0, 1150.0, 1200.0):
        brute = -math.log10(_simpson_tail(dt, mean, std))
        worst = max(worst, abs(det.phi(t + dt) - brute))
    tmo = det.timeout(8.0)
    report("phi == -log10 of the numerically integrated normal tail; timeout inverts it",
           worst < 1e-6 and abs(det.phi(t + tmo) - 8.0) < 1e-6,
           f"max |diff| {worst:.1e} over 5 points; phi(timeout(8)) = {det.phi(t + tmo):.6f}")

    a = [0.0]
    for _ in range(100000):
        a.append(a[-1] + rng.gauss(1000.0, 50.0))
    rows, ok = [], True
    for th in (1, 2, 3):
        r = detector_run(a, a, PhiAccrual(), float(th))
        p = 10.0 ** -th
        ok &= abs(r["fraction"] - p) <= 4 * math.sqrt(p / r["gaps"]) + 0.05 * p
        rows.append(f"phi {th}: {r['fraction']:.4%} vs {p:.1%}")
    report("normal arrivals: a phi threshold of k is wrong 10^-k of the time, as promised", ok,
           ", ".join(rows) + f", {r['gaps']:,} gaps each")

    quiet = heartbeat_link(30000, seed=7, **QUIET)
    busy = heartbeat_link(30000, seed=7, **BUSY)
    pq = detector_run(*quiet, PhiAccrual(), 8.0)
    pb = detector_run(*busy, PhiAccrual(), 8.0)
    fixed = detector_run(*busy, FixedTimeout(1100.0))
    report("negative control: a fixed timeout tuned on a quiet link floods false positives "
           "under GC pauses", fixed["per_hour"] > 10 * pb["per_hour"] and pq["mistakes"] == 0,
           f"busy link, fixed 1,100 ms: {fixed['per_hour']:.0f} mistakes/h; phi 8 (same setting "
           f"everywhere): quiet {pq['per_hour']:.0f}/h at {pq['detect_ms']:,.0f} ms, busy "
           f"{pb['per_hour']:.1f}/h at {pb['detect_ms']:,.0f} ms")

    share = 0.2
    phi_detect = (1 - share) * pq["detect_ms"] + share * pb["detect_ms"]
    phi_mist = share * pb["per_hour"]
    for tmo in range(1100, 4001, 100):
        fb = detector_run(*busy, FixedTimeout(float(tmo)))
        if share * fb["per_hour"] <= phi_mist:
            break
    report("fleet of 80% quiet + 20% busy links: at equal mistakes phi detects crashes sooner",
           phi_detect < tmo - 200,
           f"<= {phi_mist:.1f} mistakes/h per link: phi 8 detects in {phi_detect:,.0f} ms on "
           f"average, the best single fixed timeout needs {tmo:,} ms")
    report("phi's normal model underestimates GC tails: busy-link mistakes >> 10^-8",
           pb["fraction"] > 1e-4,
           f"{pb['fraction']:.2%} of heartbeat gaps at phi 8; Akka-style margins exist for this")

    rank = lambda u: (math.inf, 0) if u[0] == DEAD else (u[1], u[0] == SUSPECT)  # noqa: E731
    ups = [(k, i) for k in (ALIVE, SUSPECT, DEAD) for i in range(4)]
    same = all(overrides(x, y) == (rank(x) > rank(y)) for x in ups for y in ups
               if y[0] != DEAD)
    diverged_swim = diverged_lww = 0
    for trial in range(300):
        updates = [rng.choice(ups) for _ in range(rng.randint(2, 6))]
        finals_swim, finals_lww = set(), set()
        for _ in range(6):
            rng.shuffle(updates)
            state = (ALIVE, 0)
            for u in updates:
                if overrides(u, state):
                    state = u
            dead = lambda u: (DEAD, None) if u[0] == DEAD else u  # noqa: E731
            finals_swim.add(dead(state))
            finals_lww.add(dead(updates[-1]))
        diverged_swim += len(finals_swim) > 1
        diverged_lww += len(finals_lww) > 1
    report("SWIM preference rules == a total order on (incarnation, Suspect > Alive), Confirm "
           "on top; delivery order never matters", same and diverged_swim == 0,
           f"all {len(ups) * 8} rule pairs match; {diverged_swim}/300 random update sets diverge "
           f"over 6 delivery orders")
    report("negative control: without incarnation rules (last arrival wins) members disagree",
           diverged_lww > 200, f"{diverged_lww}/300 update sets end in different states")

    n = 16
    firsts = [detection_run(n, seed, stop="first")["first"] for seed in range(300)]
    mean_first = sum(firsts) / len(firsts)
    sd = math.sqrt(sum((x - mean_first) ** 2 for x in firsts) / len(firsts))
    want = first_detection_formula(n)
    report("first detection of a crash ~ 1 / (1 - (1 - 1/(n-1))^(n-1)) periods, any n",
           abs(mean_first - want) < 4 * sd / math.sqrt(len(firsts)),
           f"n = {n}: {mean_first:.2f} measured vs {want:.2f} (e/(e-1) = 1.58 as n grows), "
           f"300 crashes")
    rr, rnd = probe_gaps(32, 300, 1, True), probe_gaps(32, 300, 1, False)
    report("round-robin probing: <= 2n - 1 periods between probes of a target; random has no "
           "bound (negative control)", rr <= 2 * 31 - 1 < rnd,
           f"32 members, n = 31 targets each: round-robin max gap {rr}, random max gap {rnd}")

    fp = false_positive_run(32, seed=3, loss=0.1, k=3, periods=300)
    want = false_probe_formula(0.1, 3)
    tol = 4 * math.sqrt(want * (1 - want) / fp["probes"])
    report("P(probe of a live member fails) == (1 - q^2)(1 - q^4)^k at 10% loss, k = 3",
           abs(fp["fail_rate"] - want) <= tol,
           f"{fp['failed']}/{fp['probes']:,} = {fp['fail_rate']:.2%} vs {want:.2%} (k = 1: "
           f"{false_probe_formula(0.1, 1):.1%}, k = 0: {false_probe_formula(0.1, 0):.0%})")
    basic = false_positive_run(32, seed=3, loss=0.1, k=3, periods=150, suspicion=False)
    susp = false_positive_run(32, seed=3, loss=0.1, k=3, periods=150)
    report("negative control: basic SWIM (no suspicion) removes live members under loss; "
           "suspicion + incarnations removes none", basic["removed"] >= 5 and susp["removed"] == 0,
           f"32 live members, 10% loss, 150 periods: basic leaves {basic['live']}, "
           f"with suspicion {susp['live']}")

    spread, removed_all = {}, True
    for n in (16, 32, 64, 128):
        runs = [detection_run(n, seed, stop="removed") for seed in range(6)]
        removed_all &= all(r["removed"] is not None for r in runs)
        spread[n] = sum(r["spread"] for r in runs) / len(runs)
    steps = [spread[2 * n] - spread[n] for n in (16, 32, 64)]
    report("infection-style dissemination: time to reach every member grows like ln n",
           spread[128] < 2.5 * spread[16] and all(0.3 < d < 1.2 for d in steps)
           and removed_all,
           ", ".join(f"n={n}: {v:.2f}" for n, v in spread.items())
           + " periods (ln n: 2.77 ... 4.85); every crash removed everywhere")
    loads = {n: false_positive_run(n, seed=1, loss=0.0, periods=20)["msgs_per_member_period"]
             for n in (16, 128)}
    report("message load per member is constant (~2 per period), not n - 1 like all-to-all "
           "heartbeats", all(abs(v - 2.0) < 0.05 for v in loads.values()),
           f"n=16: {loads[16]:.2f}, n=128: {loads[128]:.2f} messages per member per period "
           f"(all-to-all: 15 and 127)")


def main():
    t0 = time.time()
    check_clocks()
    check_crdts()
    check_rga_ot()
    check_merkle()
    check_single_leader()
    check_leaderless()
    check_lww()
    check_failure_detection()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Replication check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
