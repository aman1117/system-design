"""
Measurements on the from-scratch implementations, used for the README's numbers and by
make_figures.py: how long elections take and why timeouts are randomized, what a commit costs
as clusters grow and replicas move apart, how batching buys throughput, what a partition does
to clients on each side, and the anomaly an unsafe read produces.

Every number comes from simulated time in raft.py (deterministic seeds), not wall-clock.

Run:
    python consensus/experiments.py        (prints every table, ~25 s)
"""
from __future__ import annotations

import random
from typing import Dict, List, Optional, Tuple

from linearizability import check_history
from raft import Client, Cluster, Probe, RaftConfig, fuzz_run


def percentile(xs: List[float], p: float) -> float:
    s = sorted(xs)
    return s[min(len(s) - 1, int(p / 100.0 * len(s)))]


# --------------------------------------------------------------------------- elections


def election_trial(seed: int, timeout: Tuple[float, float], n=5, delay=(1.0, 5.0),
                   limit=10_000.0) -> Tuple[Optional[float], int]:
    """Crash a steady leader; return (ms until a new leader exists, terms it took), or
    (None, terms so far) if no leader emerged within `limit` ms."""
    hb = min(50.0, timeout[0] / 3)
    cfg = RaftConfig(election_timeout=(150.0, 300.0), heartbeat=hb)
    cl = Cluster(n=n, seed=seed, cfg=cfg, delay=delay).start()
    cl.run(30_000.0, stop=lambda: cl.stable_leader() is not None)
    cfg.election_timeout = timeout          # the timeouts under test, from now on
    cl.run(2 * max(hb, timeout[1]) + random.Random(seed).uniform(0, hb))
    old = cl.leader()
    old_term = old.current_term
    cl.crash(old.id)
    t0 = cl.sim.now

    def new_leader():
        lead = cl.leader()
        return lead is not None and lead.current_term > old_term

    if not cl.run(limit, stop=new_leader):
        return None, max(nd.current_term for nd in cl.nodes.values()) - old_term
    return cl.sim.now - t0, cl.leader().current_term - old_term


def election_times(timeout: Tuple[float, float], trials=200):
    """(times of the trials that elected a leader, terms used per trial, unresolved count)."""
    times, rounds, unresolved = [], [], 0
    for s in range(trials):
        t, r = election_trial(1000 + s, timeout)
        rounds.append(r)
        if t is None:
            unresolved += 1
        else:
            times.append(t)
    return times, rounds, unresolved


# --------------------------------------------------------------------------- commit latency


def _idle_cluster(n: int, delay_fn, fsync=0.0, max_batch=64, bandwidth=None):
    cfg = RaftConfig(election_timeout=(1e9, 1e9), heartbeat=1e8, fsync=fsync,
                     max_batch=max_batch)
    cl = Cluster(n=n, cfg=cfg, delay_fn=delay_fn, bandwidth=bandwidth).start()
    cl.nodes["S1"].start_election()
    cl.run(5_000.0)
    return cl


def commit_latencies(n: int, rtt: float, writes=300, sigma=0.5, seed=0) -> List[float]:
    """Sequential writes from a client next to the leader; one-way delays are lognormal with
    median rtt/2, so a round trip has a median of about rtt (a little more)."""
    servers = {f"S{i + 1}" for i in range(n)}

    def delay(src, dst, rng):
        if src not in servers or dst not in servers:
            return 0.0
        return rtt / 2 * rng.lognormvariate(0.0, sigma)

    cl = _idle_cluster(n, delay)
    cl.net.rng = random.Random(seed)
    probe = Probe(cl)
    out = []
    for i in range(writes):
        t0 = cl.sim.now
        probe.submit("S1", ("put", "k", i, None))
        cl.run(10_000.0, stop=lambda: len(probe.replies) > i)
        out.append(cl.sim.now - t0)
    return out


def wait_for_k_latencies(n: int, rtt: float, k: int, samples=4000, sigma=0.5,
                         seed=1) -> List[float]:
    """Monte Carlo of the same delay model: time until k of the n-1 followers answered."""
    rng = random.Random(seed)
    out = []
    for _ in range(samples):
        rtts = sorted(rtt / 2 * (rng.lognormvariate(0, sigma) + rng.lognormvariate(0, sigma))
                      for _ in range(n - 1))
        out.append(rtts[k - 1])
    return out


# --------------------------------------------------------------------------- throughput


def drain_throughput(n: int, batch: int, rtt=0.5, fsync=1.0, bandwidth=125_000.0,
                     backlog=None) -> float:
    """Commits per second while the leader drains a backlog, with at most `batch` entries per
    AppendEntries, one RPC in flight per follower, a disk fsync per append, and a 1 Gb/s
    leader uplink (125,000 bytes per ms) shared by all followers."""
    backlog = backlog or max(1500, 20 * batch)
    cl = _idle_cluster(n, lambda s, d, r: rtt / 2, fsync=fsync, max_batch=batch,
                       bandwidth=bandwidth)
    lead = cl.nodes["S1"]
    t0 = cl.sim.now
    last = 0
    for i in range(backlog):
        last = lead.propose(("bench", i + 1, "put", "k", i, None))
    cl.run(1e7, stop=lambda: lead.commit_index >= last)
    return backlog / (cl.sim.now - t0) * 1000.0


# --------------------------------------------------------------------------- partitions


def partition_timeline(seed=4, t_cut=1000.0, t_heal=3000.0, t_end=4500.0, bin_ms=100.0):
    """5 servers; at t_cut the leader and one follower are cut off together with two clients;
    three servers with two other clients form the majority. Clients only write, start on the
    servers of their side, follow redirects, and give up on an operation after 300 ms."""
    cl = Cluster(n=5, seed=seed, cfg=RaftConfig(), delay=(1.0, 5.0)).start()
    cl.run(t_cut, stop=lambda: cl.stable_leader() is not None)
    lead = cl.leader().id
    minority = [lead, next(i for i in cl.ids if i != lead)]
    majority = [i for i in cl.ids if i not in minority]
    kw = dict(retry=50.0, deadline=300.0, think=(0.0, 5.0), mix=(0.0, 1.0))
    clients = {
        "minority": [Client(f"m{i}", cl, random.Random(seed * 10 + i), servers=minority, **kw)
                     for i in range(2)],
        "majority": [Client(f"M{i}", cl, random.Random(seed * 20 + i), servers=majority, **kw)
                     for i in range(2)],
    }
    for group in clients.values():
        for c in group:
            c.start()
    cl.run(t_cut - cl.sim.now)
    cl.partition(minority + [c.id for c in clients["minority"]],
                 majority + [c.id for c in clients["majority"]])
    cl.run(t_heal - cl.sim.now)
    cl.heal()
    cl.run(t_end - cl.sim.now)
    bins = int(t_end // bin_ms)
    series: Dict[str, List[float]] = {}
    for side, group in clients.items():
        counts = [0] * bins
        for c in group:
            for op in c.done:
                counts[min(bins - 1, int(op.response // bin_ms))] += 1
        series[side] = [x * 1000.0 / bin_ms for x in counts]
    return {"series": series, "bin_ms": bin_ms, "t_cut": t_cut, "t_heal": t_heal,
            "old_leader": lead, "minority": minority, "majority": majority,
            "leaders": dict(cl.monitor.leaders), "elected_at": dict(cl.monitor.elected_at)}


# --------------------------------------------------------------------------- unsafe reads


def find_stale_read(max_seed=100):
    """The first fuzz run whose history (leader answers reads locally) is not linearizable."""
    for seed in range(max_seed):
        n = 3 if seed % 2 else 5
        r = fuzz_run(seed, n=n, cfg=RaftConfig(read_mode="local"), fault_ms=1500.0)
        v = check_history(r["history"])
        if not v.ok:
            return seed, r["history"], v
    return None


def main():
    print("Election time after a leader crash (5 servers, one-way delay 1-5 ms, 200 trials)")
    print(f"  {'timeout (ms)':>14s} {'median':>8s} {'p99':>8s} {'max':>8s} "
          f"{'mean terms':>11s} {'split votes':>12s} {'no leader in 10 s':>18s}")
    for timeout in [(150, 150), (150, 151), (150, 155), (150, 175), (150, 200), (150, 300),
                    (12, 24), (25, 50), (50, 100), (100, 200)]:
        times, rounds, unresolved = election_times(timeout)
        split = sum(r > 1 for r in rounds) / len(rounds)
        med = percentile(times, 50) if times else float("nan")
        p99 = percentile(times, 99) if times else float("nan")
        mx = max(times) if times else float("nan")
        print(f"  {str(timeout):>14s} {med:8.0f} {p99:8.0f} {mx:8.0f} "
              f"{sum(rounds) / len(rounds):11.2f} {split:11.0%} {unresolved:18d}")

    print("\nCommit latency, client next to the leader (300 sequential writes)")
    print(f"  {'servers':>7s} {'median RTT':>10s} {'p50':>7s} {'p99':>7s} "
          f"{'wait-for-all p50':>17s} {'p99':>7s}")
    for rtt in (1.0, 10.0, 50.0):
        for n in (3, 5, 7, 9):
            lat = commit_latencies(n, rtt)
            allw = wait_for_k_latencies(n, rtt, n - 1)
            print(f"  {n:7d} {rtt:8.0f} ms {percentile(lat, 50):7.2f} {percentile(lat, 99):7.2f} "
                  f"{percentile(allw, 50):17.2f} {percentile(allw, 99):7.2f}")

    print("\nThroughput while draining a backlog (RTT 0.5 ms, fsync 1 ms, 1 Gb/s leader uplink)")
    print(f"  {'batch':>6s} " + " ".join(f"{f'n={n}':>12s}" for n in (3, 5, 7)))
    for batch in (1, 4, 16, 64, 256, 1024, 4096):
        row = [drain_throughput(n, batch) for n in (3, 5, 7)]
        print(f"  {batch:6d} " + " ".join(f"{x:10,.0f}/s" for x in row))

    tl = partition_timeline()
    s = tl["series"]
    b = tl["bin_ms"]

    def rate(side, t0, t1):
        xs = s[side][int(t0 // b):int(t1 // b)]
        return sum(xs) / len(xs)

    print(f"\nPartition: leader {tl['old_leader']} + 1 follower cut off at {tl['t_cut']:.0f} ms, "
          f"healed at {tl['t_heal']:.0f} ms. Successful writes/s:")
    for side in ("minority", "majority"):
        print(f"  {side:9s} before {rate(side, 300, 1000):6.0f}   during "
              f"{rate(side, 1500, 3000):6.0f}   after {rate(side, 3500, 4500):6.0f}")
    print(f"  leaders by term: {tl['leaders']}")

    found = find_stale_read()
    if found:
        seed, _, v = found
        print(f"\nUnsafe local reads: seed {seed} is not linearizable: {v.explanation}")


if __name__ == "__main__":
    main()
