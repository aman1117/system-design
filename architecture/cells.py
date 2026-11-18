"""
Cell-based architecture and blast radius, from scratch.

What it builds:
  - CellRouter: the thin, boring layer in front of the cells. It owns one table,
    tenant -> cell; it places new tenants on the least-loaded cell with room, routes every
    request by table lookup, and can move a tenant (copy, then flip the pointer).
  - Rollout plans: a deploy goes out in waves (one canary cell, then more cells), with a
    bake time between waves. A bad change is detected after a random time X after the
    first cell gets it (exponential, mean D); the rollout stops and everything rolls back
    in R minutes. `expected_blast` gives the closed form, `simulate_rollouts` measures it.
  - Shared fleet vs cells: in a shared fleet every tenant's requests are spread over all
    hosts, so a bad wave touches EVERY tenant a little; in cells it touches a few tenants
    completely. Same error-minutes, very different "how many customers call support".
  - Poison tenants and shuffle sharding: a tenant whose requests crash servers takes down
    whatever it touches. Shared fleet: everything. Cells: one cell. Shuffle sharding (each
    tenant gets k of n workers): another tenant is fully down only if its k workers are
    exactly the poison's k workers, probability 1 / C(n, k).

Key idea: you cannot make every deploy safe, so you limit how much of the system any one
deploy, tenant, or bug can reach, and you make that limit a number you can compute.

Run:
    python architecture/cells.py
"""
from __future__ import annotations

import math
import random
from dataclasses import dataclass
from fractions import Fraction
from itertools import combinations
from typing import Dict, List, Tuple


class CellRouter:
    """tenant -> cell placement and routing. In production this table lives in a small,
    highly available store and is cached at the edge; it must be the most reliable thing
    in the system because it is the only thing shared by all cells."""

    def __init__(self, cells: List[str], capacity: int) -> None:
        self.cells = list(cells)
        self.capacity = capacity
        self.table: Dict[str, str] = {}
        self.load: Dict[str, int] = {c: 0 for c in cells}
        self.weight: Dict[str, int] = {}

    def place(self, tenant: str, weight: int = 1) -> str:
        """Return `tenant`'s cell, assigning a new tenant to the least-loaded cell with room
        (ties by cell name); RuntimeError if no cell fits. Sticky: a placed tenant never moves
        here (moves are explicit). Keeps self.load[c] == sum of its tenants' weights <= capacity.
        README section 10; graded by architecture_check.py section 4 ("router: every tenant in
        exactly one cell, capacity respected after a move")."""
        if tenant in self.table:
            return self.table[tenant]
        fits = [c for c in self.cells if self.load[c] + weight <= self.capacity]
        if not fits:
            raise RuntimeError("all cells full: time to add a cell")
        cell = min(fits, key=lambda c: (self.load[c], c))
        self.table[tenant], self.weight[tenant] = cell, weight
        self.load[cell] += weight
        return cell

    def route(self, tenant: str) -> str:
        return self.table[tenant]

    def move(self, tenant: str, to_cell: str) -> None:
        """Real moves copy the tenant's data, catch up, freeze briefly and flip this pointer
        (the migration recipe of migration.py, one tenant at a time)."""
        w = self.weight[tenant]
        if self.load[to_cell] + w > self.capacity:
            raise RuntimeError("target cell full")
        self.load[self.table[tenant]] -= w
        self.load[to_cell] += w
        self.table[tenant] = to_cell

    def add_cell(self, name: str) -> None:
        self.cells.append(name)
        self.load[name] = 0

    def tenants_in(self, cell: str) -> List[str]:
        return [t for t, c in self.table.items() if c == cell]


# ---------------------------------------------------------------- rollouts and blast radius

@dataclass
class Plan:
    name: str
    waves: List[float]     # fraction of cells (or hosts) in each wave; sums to 1
    bake: float            # minutes between wave starts

    def starts(self) -> List[float]:
        return [i * self.bake for i in range(len(self.waves))]


GLOBAL = Plan("all at once", [1.0], 0.0)
WAVES = Plan("waves 1/2/4/6/7 cells, 60 min bake", [1 / 20, 2 / 20, 4 / 20, 6 / 20, 7 / 20], 60)
# A shared fleet rolled out by HOSTS: the weights are shares of hosts, i.e. of requests.
# Every tenant's requests are spread over all hosts, so every exposed wave touches every
# tenant; expected_blast() then gives the expected share of requests exposed, not tenants.
HOST_WAVES = Plan("waves 1/4/15/80% of hosts, 60 min bake", [0.01, 0.04, 0.15, 0.80], 60)


def expected_blast(plan: Plan, mean_detect: float, rollback: float) -> Tuple[float, float]:
    """Closed form with X ~ Exponential(mean D) measured from the first wave.
    A wave starting at a_i is exposed iff X > a_i: P = exp(-a_i / D).
    Exposure time of that wave = (X - a_i) + R, and E[(X - a)^+] = D * exp(-a / D).
      E[fraction of tenants affected]   = sum_i w_i * exp(-a_i / D)
      E[tenant-minutes, as a fraction]  = sum_i w_i * exp(-a_i / D) * (D + R)"""
    affected = sum(w * math.exp(-a / mean_detect) for w, a in zip(plan.waves, plan.starts()))
    return affected, affected * (mean_detect + rollback)


def blast_for(plan: Plan, x: float, rollback: float) -> Tuple[float, float]:
    """Blast radius for ONE incident detected x minutes after the first wave."""
    affected = minutes = 0.0
    for w, a in zip(plan.waves, plan.starts()):
        if x > a:
            affected += w
            minutes += w * (x - a + rollback)
    return affected, minutes


def simulate_rollouts(plan: Plan, mean_detect: float, rollback: float, trials: int,
                      seed: int) -> Tuple[float, float]:
    rng = random.Random(seed)
    tot_a = tot_m = 0.0
    for _ in range(trials):
        a, m = blast_for(plan, rng.expovariate(1 / mean_detect), rollback)
        tot_a += a
        tot_m += m
    return tot_a / trials, tot_m / trials


def affected_over_time(plan: Plan, x: float, rollback: float, horizon: int, cells: bool,
                       step: float = 1.0) -> List[float]:
    """Fraction of tenants seeing errors at each minute, for one incident detected at x.
    cells=True: a tenant is affected iff its cell runs the bad version.
    cells=False (shared fleet): a tenant is affected iff ANY host runs it (requests are
    load-balanced across all hosts), so the curve jumps to 1.0 with the first wave."""
    out = []
    t = 0.0
    while t <= horizon:
        live = 0.0
        for w, a in zip(plan.waves, plan.starts()):
            if a < x and a <= t < x + rollback:
                live += w
        out.append(live if cells else (1.0 if live > 0 else 0.0))
        t += step
    return out


# ---------------------------------------------------------------- poison tenants, shuffle sharding

def p_full_overlap(n: int, k: int) -> Fraction:
    """P(a random k-subset equals the poison tenant's k-subset)."""
    return Fraction(1, math.comb(n, k))


def p_any_overlap(n: int, k: int) -> Fraction:
    return 1 - Fraction(math.comb(n - k, k), math.comb(n, k))


def brute_force_overlap(n: int, k: int) -> Tuple[Fraction, Fraction]:
    """Enumerate every possible shard of the victim against a fixed poison shard."""
    poison = set(range(k))
    shards = list(combinations(range(n), k))
    full = sum(1 for s in shards if set(s) == poison)
    some = sum(1 for s in shards if poison & set(s))
    return Fraction(full, len(shards)), Fraction(some, len(shards))


def shuffle_shard_sim(n: int, k: int, tenants: int, seed: int) -> Tuple[int, int]:
    """Assign random shards, poison tenant 0, count tenants fully down / degraded."""
    rng = random.Random(seed)
    shards = [frozenset(rng.sample(range(n), k)) for _ in range(tenants)]
    dead = shards[0]
    full = sum(1 for s in shards[1:] if s <= dead)
    some = sum(1 for s in shards[1:] if s & dead)
    return full, some


def poison_blast(model: str, n_workers: int, k: int, n_cells: int) -> float:
    """Expected fraction of OTHER tenants fully down when one tenant is poison."""
    if model == "shared fleet":
        return 1.0
    if model == "cells":
        return 1.0 / n_cells
    return float(p_full_overlap(n_workers, k))


def main() -> None:
    print("1. Router: 1,000 tenants (a few big ones) into 20 cells of capacity 80 units")
    rng = random.Random(1)
    router = CellRouter([f"cell-{i:02d}" for i in range(20)], capacity=80)
    for t in range(1000):
        router.place(f"t{t:04d}", weight=10 if rng.random() < 0.02 else 1)
    loads = sorted(router.load.values())
    print(f"   cell load min/max: {loads[0]}/{loads[-1]} units; route('t0042') -> "
          f"{router.route('t0042')}")

    print("\n2. Bad deploy blast radius (detection ~ Exp(mean 30 min), rollback 15 min)")
    for plan in (GLOBAL, WAVES):
        aff, tm = expected_blast(plan, 30, 15)
        s_aff, s_tm = simulate_rollouts(plan, 30, 15, 20000, 2)
        print(f"   {plan.name:35s} tenants affected {aff:6.1%} (sim {s_aff:6.1%}), "
              f"tenant-minutes {tm:5.1f} x N (sim {s_tm:5.1f})")

    print("\n3. Poison tenant: fraction of other tenants fully down")
    for model in ("shared fleet", "cells", "shuffle sharding"):
        print(f"   {model:17s} {poison_blast(model, 100, 5, 20):.2e}")
    full, some = shuffle_shard_sim(100, 5, 20000, 3)
    print(f"   shuffle sharding n=100, k=5, 20,000 tenants: fully down {full}, degraded "
          f"(>= 1 shared worker) {some} (expected {float(p_any_overlap(100, 5)) * 19999:.0f})")
    print(f"   Builders' Library example n=8, k=2: {math.comb(8, 2)} shards, P(full) = "
          f"{p_full_overlap(8, 2)}")


if __name__ == "__main__":
    main()
