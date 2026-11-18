"""
What a service boundary costs: availability, latency and dollars of a call graph,
monolith vs microservices, computed from first principles.

What it builds:
  - Availability of a call tree. A request succeeds iff every service on its REQUIRED path
    is up; an OPTIONAL dependency has a fallback (cached value, default, degraded page) and
    cannot fail the request. `tree_availability` is the closed form (a product over the
    required nodes); `brute_force_availability` enumerates every up/down state to prove it.
  - Latency of a request that crosses `hops` service boundaries in sequence, or fans out to
    k services in parallel, by Monte Carlo: each service does lognormal work; each remote
    hop adds serialization + network + proxy time and, rarely, a slow hop (GC pause,
    retransmission). The monolith does the same work with in-process calls.
  - Fan-out tail: if each of k parallel calls is slow with probability p, the request is
    slow with probability 1 - (1 - p)^k.
  - A monthly cost model (compute, sidecars, per-service minimum footprint, cross-AZ
    traffic, internet egress, storage, per-step orchestration charges) for a monolith vs
    microservices, and the cost of orchestrating every request with a per-transition
    workflow service (the Prime Video lesson).

Key idea: every boundary you draw multiplies availabilities, adds a tail, and sends bytes
over a wire someone bills you for. Draw boundaries where the org and the data need them.

Run:
    python architecture/service_graph.py
"""
from __future__ import annotations

import math
import random
from dataclasses import dataclass, field, replace
from itertools import product
from typing import Dict, List, Tuple

# ---------------------------------------------------------------- availability


@dataclass
class Node:
    name: str
    availability: float
    required: List["Node"] = field(default_factory=list)
    optional: List["Node"] = field(default_factory=list)   # has a fallback

    def all_nodes(self) -> List["Node"]:
        out = [self]
        for c in self.required + self.optional:
            out.extend(c.all_nodes())
        return out


def serial(avails: List[float]) -> float:
    return math.prod(avails)


def parallel(avails: List[float]) -> float:
    """At least one of several redundant replicas is up (independent failures)."""
    return 1 - math.prod(1 - a for a in avails)


def tree_availability(node: Node) -> float:
    return node.availability * math.prod(tree_availability(c) for c in node.required)


def request_ok(node: Node, up: Dict[str, bool]) -> bool:
    return up[node.name] and all(request_ok(c, up) for c in node.required)


def brute_force_availability(root: Node) -> float:
    nodes = root.all_nodes()
    total = 0.0
    for states in product((True, False), repeat=len(nodes)):
        p = 1.0
        for n, s in zip(nodes, states):
            p *= n.availability if s else 1 - n.availability
        if request_ok(root, {n.name: s for n, s in zip(nodes, states)}):
            total += p
    return total


def example_tree(a: float = 0.999) -> Node:
    """A checkout request: 6 required services and 4 optional ones (recommendations,
    reviews, ads, loyalty) that degrade gracefully."""
    leaf = lambda n: Node(n, a)   # noqa: E731
    pricing = Node("pricing", a, required=[leaf("tax")])
    cart = Node("cart", a, required=[pricing], optional=[leaf("recommendations")])
    return Node("gateway", a, required=[leaf("auth"), cart, leaf("payments")],
                optional=[leaf("reviews"), leaf("ads"), leaf("loyalty")])


# ---------------------------------------------------------------- latency


@dataclass
class LatencyModel:
    work_ms: float = 2.0          # median work per service (lognormal)
    work_sigma: float = 0.5
    hop_ms: float = 0.6           # median remote-call overhead: serialize, network, proxies
    hop_sigma: float = 0.4
    p_slow_hop: float = 0.002     # rare slow hop: GC pause, retransmission, cold connection
    slow_ms: float = 50.0
    inproc_ms: float = 0.002      # an in-process function call


def one_call(m: LatencyModel, rng: random.Random, remote: bool) -> float:
    t = rng.lognormvariate(math.log(m.work_ms), m.work_sigma)
    if remote:
        t += rng.lognormvariate(math.log(m.hop_ms), m.hop_sigma)
        if rng.random() < m.p_slow_hop:
            t += m.slow_ms
    else:
        t += m.inproc_ms
    return t


def chain_latency(hops: int, remote: bool, n: int, seed: int,
                  m: LatencyModel = LatencyModel()) -> List[float]:
    """The same business logic as `hops + 1` sequential steps; remote=True puts a network
    boundary between consecutive steps (microservices), False keeps them in one process."""
    rng = random.Random(seed)
    out = []
    for _ in range(n):
        t = rng.lognormvariate(math.log(m.work_ms), m.work_sigma)
        for _ in range(hops):
            t += one_call(m, rng, remote)
        out.append(t)
    return out


def fanout_slow_fraction(k: int, p: float, n: int, seed: int) -> float:
    """Measured fraction of requests that wait for at least one slow leaf."""
    rng = random.Random(seed)
    return sum(1 for _ in range(n) if any(rng.random() < p for _ in range(k))) / n


def percentile(xs: List[float], q: float) -> float:
    s = sorted(xs)
    i = min(len(s) - 1, max(0, int(math.ceil(q / 100 * len(s))) - 1))
    return s[i]


# ---------------------------------------------------------------- cost

SECONDS_PER_MONTH = 30 * 24 * 3600
HOURS_PER_MONTH = 730

# Approximate public list prices (AWS us-east-1 on-demand, rounded) used for illustration
# only; check current pricing before you quote a number in a design review.
PRICES = {
    "vcpu_hour": 0.048,          # general-purpose instance, per vCPU-hour
    "cross_az_gb": 0.02,         # $0.01/GB charged on each side of an inter-AZ transfer
    "egress_gb": 0.09,           # internet egress, first pricing tier
    "storage_gb_month": 0.10,    # replicated block/database storage, per GB-month
    "transition": 0.000025,      # standard workflow service, per state transition
}


@dataclass
class Architecture:
    name: str
    services: int
    cpu_ms_per_request: float      # business logic
    internal_calls: int            # RPCs per user request
    cpu_ms_per_call: float         # serialization + proxy CPU per RPC (both sides)
    bytes_per_call: int            # request + response
    min_vcpu_per_service: float    # floor: 3 replicas x 2 vCPU across 3 AZs, etc.
    target_utilization: float
    transitions_per_request: int = 0


@dataclass
class Workload:
    requests_per_s: float = 2000
    response_bytes: int = 30_000
    storage_gb: int = 5_000
    cross_az_fraction: float = 2 / 3   # random routing over 3 AZs


def monthly_bill(arch: Architecture, w: Workload, prices: Dict[str, float] = PRICES
                 ) -> Dict[str, float]:
    reqs = w.requests_per_s * SECONDS_PER_MONTH
    busy_vcpu = w.requests_per_s * arch.cpu_ms_per_request / 1000
    rpc_vcpu = w.requests_per_s * arch.internal_calls * arch.cpu_ms_per_call / 1000
    needed = (busy_vcpu + rpc_vcpu) / arch.target_utilization
    floor = arch.services * arch.min_vcpu_per_service
    vcpus = max(needed, floor)
    app_share = busy_vcpu / (busy_vcpu + rpc_vcpu)
    compute = vcpus * HOURS_PER_MONTH * prices["vcpu_hour"]
    internal_gb = reqs * arch.internal_calls * arch.bytes_per_call / 1e9
    return {
        "compute (app)": compute * app_share,
        "compute (RPC + sidecars)": compute * (1 - app_share),
        "cross-AZ traffic": internal_gb * w.cross_az_fraction * prices["cross_az_gb"],
        "internet egress": reqs * w.response_bytes / 1e9 * prices["egress_gb"],
        "storage": w.storage_gb * prices["storage_gb_month"],
        "orchestration": reqs * arch.transitions_per_request * prices["transition"],
        "vcpus": vcpus,
    }


MONOLITH = Architecture("modular monolith", services=1, cpu_ms_per_request=10.0,
                        internal_calls=0, cpu_ms_per_call=0.0, bytes_per_call=0,
                        min_vcpu_per_service=12, target_utilization=0.5)
# The monolith autoscales one big pool at 50% CPU. Each of 12 small services keeps its own
# headroom (N+1 replicas, independent spikes, per-service autoscaling lag), so the fleet
# averages a lower 35%. MICRO_EQUAL_UTIL removes that assumption to isolate the rest.
MICRO = Architecture("microservices (12 services)", services=12, cpu_ms_per_request=10.0,
                     internal_calls=8, cpu_ms_per_call=0.6, bytes_per_call=6_000,
                     min_vcpu_per_service=6, target_utilization=0.35)
MICRO_EQUAL_UTIL = replace(MICRO, name="microservices at 50% utilization",
                           target_utilization=0.5)


def bill_total(bill: Dict[str, float]) -> float:
    return sum(v for k, v in bill.items() if k != "vcpus")


def orchestration_cost(requests_per_s: float, transitions: int,
                       prices: Dict[str, float] = PRICES) -> float:
    return requests_per_s * SECONDS_PER_MONTH * transitions * prices["transition"]


def main() -> None:
    print("1. Availability of a checkout call tree (every service 99.9%)")
    root = example_tree()
    print(f"   closed form {tree_availability(root):.6f}, brute force over "
          f"2^{len(root.all_nodes())} states {brute_force_availability(root):.6f}")
    print(f"   if the 4 optional services were required: {0.999 ** 10:.6f}")
    for n in (1, 5, 10, 20, 50):
        print(f"   {n:2d} required services at 99.9%: {serial([0.999] * n):.4%}  "
              f"-> {(1 - serial([0.999] * n)) * 525_600:7.0f} min/year down")

    print("\n2. Latency of the same work: in-process vs remote hops (20,000 requests)")
    for hops in (0, 2, 5, 10):
        mono = chain_latency(hops, False, 20000, 1)
        micro = chain_latency(hops, True, 20000, 1)
        print(f"   {hops:2d} hops: monolith p50 {percentile(mono, 50):5.1f} ms p99 "
              f"{percentile(mono, 99):5.1f} ms | microservices p50 {percentile(micro, 50):5.1f}"
              f" ms p99 {percentile(micro, 99):5.1f} ms")

    print("\n3. Fan-out: P(at least one of k leaves is slow), p = 1%")
    for k in (1, 10, 50, 100):
        print(f"   k={k:3d}: formula {1 - 0.99 ** k:.3f}, measured "
              f"{fanout_slow_fraction(k, 0.01, 20000, 2):.3f}")

    print("\n4. Monthly bill at 2,000 req/s (approximate list prices)")
    w = Workload()
    base = bill_total(monthly_bill(MONOLITH, w))
    for arch in (MONOLITH, MICRO, MICRO_EQUAL_UTIL):
        bill = monthly_bill(arch, w)
        total = bill_total(bill)
        parts = ", ".join(f"{k} ${v:,.0f}" for k, v in bill.items() if k != "vcpus")
        floor = arch.services * arch.min_vcpu_per_service
        print(f"   {arch.name} ({arch.target_utilization:.0%} CPU target, floor {floor:g} "
              f"vCPU): {bill['vcpus']:.0f} vCPU; {parts}; TOTAL ${total:,.0f} "
              f"(premium ${total - base:,.0f}, {total / base - 1:+.0%})")
    for rps in (1, 10, 100):
        print(f"   orchestrating every request with 10 transitions at {rps:3d} req/s: "
              f"${orchestration_cost(rps, 10):,.0f}/month")


if __name__ == "__main__":
    main()
