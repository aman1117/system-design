"""
Correctness checks for everything in consensus/: each mechanism against an invariant, a
brute-force oracle or a closed form, over many seeded random trials, plus negative controls
that break one rule on purpose and show the same test catching it.

  1. Raft safety under fire: 300 random runs (3 or 5 servers, partitions, isolated leaders,
     crashes/restarts, 0-10% message loss, duplicates, stragglers that reorder, snapshots on
     half the runs, three read paths): Election Safety, Log Matching, Leader Completeness,
     State Machine Safety, converged replicas
  2. Raft liveness: once the network heals, a leader commits within a bounded time
  3. Client histories through Raft are linearizable (per the checker of section 4)
  4. Negative controls for Raft: no election restriction, the Figure 8 commit rule broken,
     votedFor not persisted, reads served locally by the leader
  5. The linearizability checker == brute force on random histories; it rejects the classic
     anomalies
  6. Locks: lease + fencing tokens are safe under GC pauses; no fencing (or fencing writes
     only) loses acknowledged updates
  7. Two-phase commit: atomic under random coordinator/participant crashes; blocking when the
     coordinator dies; two classic bugs break atomicity
  8. Commit latency: the closed form (RTT to the majority-th closest replica) == simulation

Run:
    python consensus/consensus_check.py
"""
from __future__ import annotations

import random
import time
from collections import Counter

from linearizability import (brute_force, check_history, known_bad_histories,
                             known_good_histories, random_history)
from lock import gc_pause_story, simulate
from quorum_latency import PLACEMENTS, commit_latency, simulate_commit_latency
from raft import RaftConfig, figure8_scenario, forgotten_vote_scenario, fuzz_run
from two_pc import blocking_demo, run_transaction

RESULTS = []
N_SEEDS = 300


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def fuzz_config(seed: int):
    n = 3 if seed % 2 else 5
    mode = ("log", "readindex", "lease")[seed % 3]
    cfg = RaftConfig(read_mode=mode, snapshot_every=20 if seed % 4 < 2 else 0)
    return n, cfg


def kind(violation: str) -> str:
    for k in ("Election Safety", "Leader Completeness", "Log Matching"):
        if violation.startswith(k):
            return k
    return "State Machine Safety"   # two entries committed/applied at one index, or overwritten


def check_raft_fuzz():
    print(f"\n1-3. Raft under partitions, crashes, loss and reordering ({N_SEEDS} seeds)")
    kinds, runs = Counter(), []
    totals = Counter()
    nonlinear, ops, open_ops, states = 0, 0, 0, 0
    for seed in range(N_SEEDS):
        n, cfg = fuzz_config(seed)
        r = fuzz_run(seed, n=n, cfg=cfg, fault_ms=1500.0)
        runs.append(r)
        for v in r["violations"]:
            kinds[kind(v)] += 1
        totals.update(r["net"])
        totals["terms"] += r["terms"]
        totals["crashes"] += r["crashes"]
        totals["partitions"] += r["partitions"]
        totals["snapshots"] += r["snapshots"]
        totals["committed"] += r["committed"]
        v = check_history(r["history"])
        nonlinear += not v.ok
        ops += len(r["history"])
        open_ops += sum(o.response is None for o in r["history"])
        states = max(states, v.states_explored)
    print(f"     faults injected: {totals['partitions']} partitions, {totals['crashes']} crashes, "
          f"{totals['dropped']:,} of {totals['sent']:,} messages lost, "
          f"{totals['duplicated']:,} duplicated; {totals['snapshots']} snapshots installed")
    report("Election Safety: at most one leader per term", kinds["Election Safety"] == 0,
           f"{kinds['Election Safety']} violations over {totals['terms']:,} terms")
    report("Log Matching: same index+term => identical prefixes", kinds["Log Matching"] == 0,
           f"{kinds['Log Matching']} violations, all server pairs, end of every run")
    report("Leader Completeness: new leaders hold every committed entry",
           kinds["Leader Completeness"] == 0,
           f"{kinds['Leader Completeness']} violations at every election")
    report("State Machine Safety: one command per index, committed entries never overwritten",
           kinds["State Machine Safety"] == 0,
           f"{kinds['State Machine Safety']} violations, {totals['committed']:,} entries committed")
    converged = sum(r["converged"] for r in runs)
    report("replicas converge to identical state machines after healing",
           converged == N_SEEDS, f"{converged}/{N_SEEDS} runs")

    live = sorted(r["liveness_ms"] for r in runs if r["liveness_ms"] is not None)
    report("liveness: a leader commits within 1,500 ms of the network healing",
           len(live) == N_SEEDS and live[-1] <= 1500.0,
           f"{len(live)}/{N_SEEDS} runs; median {live[len(live) // 2]:.0f} ms, "
           f"max {live[-1]:.0f} ms")
    report("client histories through Raft are linearizable (log, ReadIndex, lease reads)",
           nonlinear == 0, f"{nonlinear} violations; {ops:,} ops, {open_ops} never answered; "
           f"max {states:,} search states")


def check_raft_negative():
    print("\n4. Negative controls: remove one rule, watch safety break")
    hit, first = 0, ""
    for seed in range(100):
        n, _ = fuzz_config(seed)
        r = fuzz_run(seed, n=n, cfg=RaftConfig(election_restriction=False), fault_ms=1500.0)
        if r["violations"]:
            hit += 1
            first = first or r["violations"][0]
    report("without the election restriction, safety is violated", hit > 0,
           f"{hit}/100 runs, e.g. '{first}'")
    good, bad = figure8_scenario(True), figure8_scenario(False)
    report("Figure 8: committing an old-term entry by counting replicas loses it",
           not good and any(v.startswith("State Machine") for v in bad),
           f"correct rule: {len(good)} violations; broken rule: {len(bad)}, incl. "
           f"'{[v for v in bad if v.startswith('State Machine')][0]}'")
    good, bad = forgotten_vote_scenario(True), forgotten_vote_scenario(False)
    report("votedFor must survive a restart", not good and bool(bad),
           f"persisted: {len(good)} violations; forgotten: '{bad[0] if bad else ''}'")
    hit, example = 0, ""
    for seed in range(100):
        n, _ = fuzz_config(seed)
        r = fuzz_run(seed, n=n, cfg=RaftConfig(read_mode="local"), fault_ms=1500.0)
        v = check_history(r["history"])
        if not v.ok:
            hit += 1
            example = example or v.explanation
    report("a leader answering reads from local state is NOT linearizable", hit > 0,
           f"{hit}/100 runs; {example[:90]}")


def check_linearizability_checker():
    print("\n5. The linearizability checker")
    rng = random.Random(42)
    agree, lin, total = 0, 0, 1500
    for _ in range(total):
        h = random_history(rng, n_ops=rng.randint(3, 7))
        a, b = check_history(h).ok, brute_force(h)
        agree += a == b
        lin += b
    report("checker == brute-force definition on random histories", agree == total,
           f"{agree}/{total} agree; {lin} linearizable, {total - lin} not")
    bad = known_bad_histories()
    rejected = sum(not check_history(h).ok for h in bad.values())
    report("rejects the classic anomalies (stale read, time travel, double CAS, ...)",
           rejected == len(bad), f"{rejected}/{len(bad)} rejected")
    good = known_good_histories()
    accepted = sum(check_history(h).ok for h in good.values())
    report("accepts concurrent and unanswered operations correctly", accepted == len(good),
           f"{accepted}/{len(good)} accepted")


def check_locks():
    print("\n6. Leases and fencing tokens (4 workers, lease 1,000 ms, 10% of steps pause "
          "up to 1,500 ms)")
    lost = {}
    for fencing in ("none", "writes", "all"):
        stats = [simulate(fencing, 1500.0, seed=s, duration=40_000.0, pause_prob=0.1)
                 for s in range(6)]
        lost[fencing] = (sum(s["lost"] for s in stats), sum(s["acked"] for s in stats),
                         sum(s["fenced"] for s in stats))
    story = gc_pause_story("none")[-1]
    report("lease without fencing: a paused holder overwrites the new holder",
           lost["none"][0] > 0 and "LOST" in story,
           f"{lost['none'][0]} of {lost['none'][1]} acknowledged increments lost")
    story = gc_pause_story("writes", new_holder_pauses=True)[-1]
    report("fencing only the writes is not enough (read, pause, write before the new holder)",
           lost["writes"][0] > 0 and "LOST" in story,
           f"{lost['writes'][0]} of {lost['writes'][1]} lost, {lost['writes'][2]} rejected")
    safe = all("correct" in gc_pause_story("all", p)[-1] for p in (False, True))
    report("fencing tokens on every access: no lost update", lost["all"][0] == 0 and safe,
           f"0 of {lost['all'][1]} lost; {lost['all'][2]} stale operations rejected")


def check_two_pc():
    print("\n7. Two-phase commit (3 participants, random crashes, 10% NO votes)")
    runs = [run_transaction(s) for s in range(1500)]
    mixed = sum(not r["atomic"] for r in runs)
    invalid = sum(not r["valid"] for r in runs)
    undecided = sum(r["undecided"] for r in runs)
    commits = sum(r["states"].count("commit") == 3 for r in runs)
    report("atomicity: never some commit and some abort", mixed == 0 and invalid == 0,
           f"1,500 transactions, {commits} committed, {mixed} mixed, {invalid} commits "
           f"despite a NO vote")
    report("every participant eventually decides (the coordinator recovers from its log)",
           undecided == 0, f"{undecided} undecided at the end")
    b = blocking_demo("before_decision", 1000.0, cooperative=True)
    c = blocking_demo("after_first_send", 1000.0, cooperative=False)
    d = blocking_demo("after_first_send", 1000.0, cooperative=True)
    report("blocking: prepared participants hold locks for the coordinator's whole downtime",
           b["lock_hold_ms"] >= 1000.0 and c["lock_hold_ms"] >= 1000.0,
           f"down 1,000 ms -> locks held {b['lock_hold_ms']:.0f} ms even with cooperative "
           f"termination")
    report("cooperative termination helps only if a peer knows the outcome",
           d["lock_hold_ms"] < 200.0,
           f"one peer got COMMIT: {c['lock_hold_ms']:.0f} ms -> {d['lock_hold_ms']:.0f} ms")
    imp = sum(not run_transaction(s, impatient=True)["atomic"] for s in range(1500))
    early = sum(not run_transaction(s, log_before_send=False)["atomic"] for s in range(1500))
    report("BUG: a prepared participant that times out and aborts breaks atomicity", imp > 0,
           f"{imp}/1,500 transactions mixed")
    report("BUG: sending COMMIT before forcing it to the log breaks atomicity", early > 0,
           f"{early}/1,500 transactions mixed")


def check_quorum_latency():
    print("\n8. Commit latency = RTT to the majority-th closest replica (+ fsync)")
    worst = 0.0
    cases = 0
    for name, reps in PLACEMENTS.items():
        for i in range(len(reps)):
            order = [reps[i]] + reps[:i] + reps[i + 1:]
            for fsync in (0.0, 2.0):
                worst = max(worst, abs(commit_latency(order[0], order, fsync)
                                       - simulate_commit_latency(order, fsync)))
                cases += 1
    report("closed form == raft.py simulation for every placement and leader", worst < 1e-6,
           f"{cases} cases, max difference {worst:.1e} ms")


def main():
    t0 = time.time()
    check_raft_fuzz()
    check_raft_negative()
    check_linearizability_checker()
    check_locks()
    check_two_pc()
    check_quorum_latency()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Consensus check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
