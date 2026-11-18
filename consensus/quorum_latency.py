"""
What consensus costs: commit latency = the round trip to the *majority-th* closest replica.

A leader can acknowledge a write once a majority of servers (itself included) has it durably.
It sends to all followers in parallel, so it waits for the (majority - 1)-th fastest follower:

    commit = max( leader fsync,  (m-1)-th smallest of { RTT(leader, f) + follower fsync } )

with m = floor(n/2) + 1. Where you put the replicas therefore sets your write latency, and the
tail of the slow replicas does not matter as long as enough fast ones exist.

The RTTs below are *illustrative round numbers* for cloud regions, derived from distance:
light in fiber covers about 200 km per ms, so the floor is about 1 ms of RTT per 100 km of
fiber path, and real routes add 20-50%. Measure your own before deciding anything.

Run:
    python consensus/quorum_latency.py
"""
from __future__ import annotations

from typing import Dict, List, Tuple

from raft import Cluster, Probe, RaftConfig

# Approximate round-trip times in ms (order of magnitude, not a benchmark).
RTT: Dict[Tuple[str, str], float] = {}


def _set(a: str, b: str, ms: float) -> None:
    RTT[(a, b)] = RTT[(b, a)] = ms


for _r in ("us-east", "us-west", "eu-west", "ap-ne", "us-east-b", "us-east-c", "us-central"):
    _set(_r, _r, 0.5)                                       # same zone / same building
_set("us-east", "us-east-b", 1.0)                           # availability zones, same region
_set("us-east", "us-east-c", 1.2)
_set("us-east-b", "us-east-c", 1.0)
_set("us-east", "us-central", 25.0)
_set("us-east", "us-west", 65.0)
_set("us-central", "us-west", 40.0)
_set("us-east", "eu-west", 80.0)
_set("us-west", "eu-west", 140.0)
_set("us-central", "eu-west", 100.0)
_set("us-east", "ap-ne", 160.0)
_set("us-west", "ap-ne", 105.0)
_set("us-central", "ap-ne", 130.0)
_set("eu-west", "ap-ne", 220.0)

ZONE_OF = {"us-east-b": "us-east", "us-east-c": "us-east"}


def rtt(a: str, b: str) -> float:
    """Zones b and c of us-east reach other regions about 1 ms slower than zone a."""
    if (a, b) in RTT:
        return RTT[(a, b)]
    return RTT[(ZONE_OF.get(a, a), ZONE_OF.get(b, b))] + 1.0


PLACEMENTS: Dict[str, List[str]] = {
    "3 zones, 1 region": ["us-east", "us-east-b", "us-east-c"],
    "5 replicas: 3 zones + 2 regions": ["us-east", "us-east-b", "us-east-c", "us-west",
                                        "eu-west"],
    "3 US regions": ["us-east", "us-central", "us-west"],
    "3 continents": ["us-east", "eu-west", "ap-ne"],
    "5 regions, global": ["us-east", "us-central", "us-west", "eu-west", "ap-ne"],
}


def commit_latency(leader: str, replicas: List[str], fsync=0.0) -> float:
    """Closed form: the leader's own fsync runs in parallel with the followers' round trips.
    `replicas[0]` must be the leader's own location; the rest are its followers."""
    majority = len(replicas) // 2 + 1
    times = sorted([fsync] + [rtt(leader, r) + fsync for r in replicas[1:]])
    return times[majority - 1]


def simulate_commit_latency(replicas: List[str], fsync=0.0) -> float:
    """The same number measured on raft.py: one write on an idle, fixed-latency cluster whose
    first replica is the leader. The client sits next to the leader (zero network delay)."""
    n = len(replicas)
    ids = [f"S{i + 1}" for i in range(n)]
    where = dict(zip(ids, replicas))

    def delay(src, dst, rng):
        if src not in where or dst not in where:
            return 0.0
        return rtt(where[src], where[dst]) / 2

    cfg = RaftConfig(election_timeout=(1e9, 1e9), heartbeat=1e8, fsync=fsync)
    cl = Cluster(n=n, cfg=cfg, delay_fn=delay).start()
    probe = Probe(cl)
    cl.nodes["S1"].start_election()
    cl.run(2000.0)                       # elected, no-op committed, no RPC in flight
    t0 = cl.sim.now
    probe.submit("S1", ("put", "k", 1, None))
    cl.run(5000.0, stop=lambda: bool(probe.replies))
    return cl.sim.now - t0


def best_leader(replicas: List[str], fsync=0.0) -> Tuple[str, float]:
    options = []
    for i, r in enumerate(replicas):
        order = [r] + replicas[:i] + replicas[i + 1:]
        options.append((commit_latency(r, order, fsync), r))
    lat, where = min(options)
    return where, lat


def table(fsync=0.5) -> List[Tuple[str, str, float, float, float]]:
    rows = []
    for name, reps in PLACEMENTS.items():
        lead, best = best_leader(reps, fsync)
        worst = max(commit_latency(r, [r] + [x for x in reps if x != r], fsync) for r in reps)
        # a client far from the leader pays one more round trip to reach it
        far_client = max(rtt(c, lead) for c in reps)
        rows.append((name, lead, best, worst, best + far_client))
    return rows


def main():
    print(f"{'placement':34s} {'best leader':>11s} {'commit (best)':>14s} "
          f"{'commit (worst)':>15s} {'farthest client':>16s}")
    for name, lead, best, worst, far in table():
        print(f"{name:34s} {lead:>11s} {best:11.1f} ms {worst:12.1f} ms {far:13.1f} ms")
    print("\nclosed form vs raft.py simulation (leader = first replica, fsync 0.5 ms):")
    for name, reps in PLACEMENTS.items():
        print(f"  {name:34s} formula {commit_latency(reps[0], reps, 0.5):7.2f} ms   "
              f"simulated {simulate_commit_latency(reps, 0.5):7.2f} ms")


if __name__ == "__main__":
    main()
