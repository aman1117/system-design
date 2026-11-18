"""
Per-tenant fair queueing with Deficit Round Robin (DRR, Shreedhar and Varghese, SIGCOMM 1995),
and what it buys against a noisy neighbour compared with one shared FIFO queue.

The key idea: a shared FIFO serves tenants in proportion to how much they SEND, so a tenant that
floods the queue takes almost all of the capacity and makes everyone wait behind it. DRR keeps a
queue per tenant and visits the non-empty queues in round robin; on each visit a tenant earns a
`quantum` (times its weight) of credit, its "deficit", and may dequeue requests while their cost
fits in the credit. Unused credit carries over while the tenant stays backlogged, so requests of
different costs are handled fairly in O(1) per request (when quantum x weight >= the largest
request cost, the paper's condition; smaller quanta cost extra rounds). The result is max-min
fairness: tenants asking for less than their share get everything they ask for, and the rest is
split by weight. Over any interval in which two tenants stay backlogged, their weight-normalised
service differs by at most quantum + 2 x (max request cost) (the check verifies it by brute
force).

Run:
    python reliability/fair_queue.py
"""
from __future__ import annotations

import random
from collections import deque
from typing import Dict, List, Optional, Sequence, Tuple


class DRRQueue:
    """Deficit Round Robin over per-tenant FIFO queues, each capped at `per_tenant_limit`."""

    def __init__(self, quantum: float = 3.0, weights: Optional[Dict[str, float]] = None,
                 per_tenant_limit: Optional[int] = None):
        self.quantum, self.weights, self.limit = quantum, dict(weights or {}), per_tenant_limit
        self.queues: Dict[str, deque] = {}
        self.deficit: Dict[str, float] = {}
        self.active: deque = deque()            # tenants with a non-empty queue, in visit order
        self.granted = False                    # has the tenant at the head had its quantum?

    def __len__(self) -> int:
        return sum(len(q) for q in self.queues.values())

    def push(self, tenant: str, item: object, cost: float) -> bool:
        """Enqueue; False (shed) if the tenant's own queue is full: a flood fills only its own."""
        q = self.queues.setdefault(tenant, deque())
        if self.limit is not None and len(q) >= self.limit:
            return False
        if not q:
            self.active.append(tenant)
            self.deficit[tenant] = 0.0
        q.append((item, cost))
        return True

    def pop(self) -> Optional[Tuple[str, object, float]]:
        while self.active:
            t = self.active[0]
            if not self.granted:
                self.deficit[t] += self.quantum * self.weights.get(t, 1.0)
                self.granted = True
            q = self.queues[t]
            item, cost = q[0]
            if cost <= self.deficit[t]:
                q.popleft()
                self.deficit[t] -= cost
                if not q:                       # an idle tenant keeps no credit
                    self.deficit[t] = 0.0
                    self.active.popleft()
                    self.granted = False
                return t, item, cost
            self.active.rotate(-1)              # not enough credit: next tenant's turn
            self.granted = False
        return None


class FifoQueue:
    """One shared FIFO with `limit` slots: the negative control."""

    def __init__(self, limit: Optional[int] = None):
        self.q: deque = deque()
        self.limit = limit

    def __len__(self) -> int:
        return len(self.q)

    def push(self, tenant: str, item: object, cost: float) -> bool:
        if self.limit is not None and len(self.q) >= self.limit:
            return False
        self.q.append((tenant, item, cost))
        return True

    def pop(self) -> Optional[Tuple[str, object, float]]:
        return self.q.popleft() if self.q else None


def service_trace(queue, arrivals: Sequence[Tuple[str, float]], n_pops: int,
                  rng: random.Random) -> List[Tuple[Dict[str, float], set, set]]:
    """Interleave pushes and pops on a queue: before each pop, push a random number (0-3) of the
    next arrivals. Returns, per pop, (cumulative cost served per tenant, tenants backlogged just
    before the pop, tenants still backlogged just after it)."""
    served: Dict[str, float] = {}
    trace = []
    i = 0
    for _ in range(n_pops):
        for _ in range(rng.randint(0, 3)):
            if i < len(arrivals):
                tenant, cost = arrivals[i]
                queue.push(tenant, i, cost)
                i += 1
        before = backlogged(queue)
        got = queue.pop()
        if got is not None:
            tenant, _, cost = got
            served[tenant] = served.get(tenant, 0.0) + cost
        trace.append((dict(served), before, backlogged(queue)))
    return trace


def backlogged(queue) -> set:
    if isinstance(queue, DRRQueue):
        return {t for t, q in queue.queues.items() if q}
    return {t for t, _, _ in queue.q}


def max_unfairness(trace, a: str, b: str, wa: float = 1.0, wb: float = 1.0) -> float:
    """Brute force over every run of consecutive pops during which both tenants stay backlogged
    (an interval may end with the pop that empties one of them): the largest
    |service_a / w_a - service_b / w_b| gained within any sub-interval."""
    worst, lo, hi, prev = 0.0, None, None, 0.0
    for served, before, after in trace:
        d = served.get(a, 0.0) / wa - served.get(b, 0.0) / wb
        if a in before and b in before:
            if lo is None:                      # the interval starts just before this pop
                lo = hi = prev
            lo, hi = min(lo, d), max(hi, d)
            worst = max(worst, hi - lo)
            if not (a in after and b in after):
                lo = hi = None                  # one of them went idle: the interval ends
        else:
            lo = hi = None
        prev = d
    return worst


def simulate_tenants(policy: str, rates: Dict[str, float], capacity: float = 200.0,
                     duration: float = 60.0, queue_limit: int = 50, quantum: float = 3.0,
                     weights: Optional[Dict[str, float]] = None,
                     seed: int = 0) -> Dict[str, Dict[str, float]]:
    """Poisson arrivals per tenant (`rates` in req/s); each request costs 1, 2 or 3 work units and
    one server does `capacity` units/s (100 req/s at the mean cost of 2). "fifo": one shared
    queue of `queue_limit` requests; "drr": a queue of `queue_limit` per tenant. Per tenant:
    offered, served and shed per second, and the p99 queueing + service latency in seconds."""
    rng = random.Random(seed)
    arrivals: List[Tuple[float, str, float]] = []
    for tenant, rate in sorted(rates.items()):
        t = rng.expovariate(rate)
        while t < duration:
            arrivals.append((t, tenant, float(rng.choice((1, 2, 3)))))
            t += rng.expovariate(rate)
    arrivals.sort()
    queue = (DRRQueue(quantum, weights, queue_limit) if policy == "drr"
             else FifoQueue(queue_limit))
    stats = {t: {"offered": 0, "served": 0, "shed": 0} for t in rates}
    latencies: Dict[str, List[float]] = {t: [] for t in rates}
    free_at, i = 0.0, 0
    while i < len(arrivals) or len(queue):
        next_arrival = arrivals[i][0] if i < len(arrivals) else float("inf")
        if len(queue) and free_at <= next_arrival:
            tenant, sent_at, cost = queue.pop()
            start = max(free_at, sent_at)
            free_at = start + cost / capacity
            if free_at <= duration:
                stats[tenant]["served"] += 1
                latencies[tenant].append(free_at - sent_at)
            continue
        t, tenant, cost = arrivals[i]
        i += 1
        stats[tenant]["offered"] += 1
        if not queue.push(tenant, t, cost):
            stats[tenant]["shed"] += 1
    out = {}
    for tenant, s in stats.items():
        lat = sorted(latencies[tenant])
        p99 = lat[min(len(lat) - 1, int(0.99 * len(lat)))] if lat else float("nan")
        out[tenant] = {"offered": s["offered"] / duration, "served": s["served"] / duration,
                       "shed": s["shed"] / duration, "p99": p99}
    return out


NOISY = {"flooder": 400.0, "a": 10.0, "b": 10.0, "c": 10.0}


def main() -> None:
    print("One server, 100 req/s of capacity; tenant 'flooder' sends 400 req/s, a/b/c 10 each.")
    print(f"  {'policy':6s} {'tenant':8s} {'offered/s':>9s} {'served/s':>9s} {'share':>6s}"
          f" {'p99 s':>6s}")
    for policy in ("fifo", "drr"):
        res = simulate_tenants(policy, NOISY)
        for tenant, s in res.items():
            print(f"  {policy:6s} {tenant:8s} {s['offered']:9.1f} {s['served']:9.1f} "
                  f"{s['served'] / s['offered']:6.0%} {s['p99']:6.3f}")
    print("\nAll four tenants flooding (400 req/s each), weights 1/1/2/4, DRR:")
    w = {"a": 1.0, "b": 1.0, "c": 2.0, "d": 4.0}
    res = simulate_tenants("drr", {t: 400.0 for t in w}, weights=w)
    total = sum(s["served"] for s in res.values())
    print("  shares: " + ", ".join(f"{t} {s['served'] / total:.1%}" for t, s in res.items()))
    rng = random.Random(1)
    arrivals = [(rng.choice("aaab"), float(rng.choice((1, 2, 3)))) for _ in range(3000)]
    for name, q in (("drr", DRRQueue(quantum=3.0)), ("fifo", FifoQueue())):
        trace = service_trace(q, arrivals, 2000, random.Random(2))
        print(f"  {name}: worst service gap while both backlogged = "
              f"{max_unfairness(trace, 'a', 'b'):.0f} units (DRR bound: 3 + 2 x 3 = 9)")


if __name__ == "__main__":
    main()
