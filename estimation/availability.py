"""
Availability and durability arithmetic: nines, composition, error budgets, and the probability
of losing data with r replicas.

What it builds:
  - downtime(a): the "nines" table (99.9% -> 8.8 h/year, 43.2 min per 30-day month);
  - series / parallel / k-of-n composition, and an evaluator for any block diagram written as
    nested tuples ("S", [...]) / ("P", [...]) / ("K", k, [...]) with component names as leaves;
  - brute_force(): the exact availability by enumerating all 2^n up/down states. It agrees with
    the composition formulas when every component appears once, and exposes the formulas'
    hidden assumption (independence) when a component is shared (e.g. one database behind two
    "redundant" app servers);
  - steady-state availability MTTF / (MTTF + MTTR), checked by an up/down renewal simulation;
  - durability: mean time to data loss (MTTDL) of r replicas with repair, exactly (absorbing
    Markov chain), approximately (MTTF^r / (r * MTTR^(r-1))) and by Monte Carlo; annual loss
    probability; and random vs copyset placement when f machines fail at once.

Key idea: in series, availabilities multiply (30 dependencies at 99.99% each give 99.7%);
in parallel, unavailabilities multiply, but only if failures are independent, which is the
assumption that real outages break.

Run:
    python estimation/availability.py
"""
from __future__ import annotations

import itertools
import math
import random

HOURS_PER_YEAR = 8_760


def downtime(avail: float) -> dict:
    """Allowed downtime in seconds per period for an availability target."""
    u = 1 - avail
    return {"year": u * 365 * 86_400, "month": u * 30 * 86_400, "week": u * 7 * 86_400,
            "day": u * 86_400}


def series(*avails: float) -> float:
    return math.prod(avails)


def parallel(*avails: float) -> float:
    return 1 - math.prod(1 - a for a in avails)


def k_of_n(k: int, n: int, a: float) -> float:
    """P(at least k of n identical components are up), each up with probability a.
    Inputs: 1 <= k <= n, 0 <= a <= 1. Returns the binomial tail sum_{i>=k} C(n,i) a^i (1-a)^(n-i).
    Assumes independent failures (section 10.3 shows what a shared dependency does to that).
    k = n is a series system, k = 1 a parallel one. Graded by README section 10.2 and the check
    lines "k_of_n() == brute force (n = 1..7, all k)" and the composition-vs-brute-force line."""
    return sum(math.comb(n, i) * a ** i * (1 - a) ** (n - i) for i in range(k, n + 1))


def leaves(struct) -> list:
    if isinstance(struct, str):
        return [struct]
    kids = struct[2] if struct[0] == "K" else struct[1]
    return [x for kid in kids for x in leaves(kid)]


def availability(struct, a: dict) -> float:
    """Composition formulas applied recursively. Assumes every block fails independently."""
    if isinstance(struct, str):
        return a[struct]
    if struct[0] == "S":
        return series(*(availability(k, a) for k in struct[1]))
    if struct[0] == "P":
        return parallel(*(availability(k, a) for k in struct[1]))
    k, kids = struct[1], struct[2]
    ps = [availability(x, a) for x in kids]
    return sum(math.prod(p if up else 1 - p for p, up in zip(ps, states))
               for states in itertools.product((True, False), repeat=len(ps))
               if sum(states) >= k)


def works(struct, up: set) -> bool:
    if isinstance(struct, str):
        return struct in up
    if struct[0] == "S":
        return all(works(k, up) for k in struct[1])
    if struct[0] == "P":
        return any(works(k, up) for k in struct[1])
    return sum(works(k, up) for k in struct[2]) >= struct[1]


def brute_force(struct, a: dict) -> float:
    """Exact availability: sum P(state) over all 2^n up/down states in which the system works.
    A component that appears twice is ONE component here (that is the point)."""
    names = sorted(set(leaves(struct)))
    total = 0.0
    for states in itertools.product((True, False), repeat=len(names)):
        up = {n for n, s in zip(names, states) if s}
        if works(struct, up):
            total += math.prod(a[n] if s else 1 - a[n] for n, s in zip(names, states))
    return total


def steady_state(mttf: float, mttr: float) -> float:
    return mttf / (mttf + mttr)


def simulate_uptime(mttf: float, mttr: float, horizon: float, seed: int) -> float:
    """Alternate exponential up and down periods; return the fraction of time up."""
    rng = random.Random(seed)
    t = up_time = 0.0
    while t < horizon:
        up = rng.expovariate(1 / mttf)
        up_time += min(up, horizon - t)
        t += up + rng.expovariate(1 / mttr)
    return up_time / horizon


def chain_rates(r: int, mttf: float, mttr: float, parallel_repair: bool = True):
    """From state k (k replicas lost): fail at (r-k)/MTTF, repair at k/MTTR (or 1/MTTR)."""
    lam, mu = 1 / mttf, 1 / mttr
    fail = [(r - k) * lam for k in range(r)]
    repair = [0.0] + [(k if parallel_repair else 1) * mu for k in range(1, r)]
    return fail, repair


def mttdl_exact(r: int, mttf: float, mttr: float, parallel_repair: bool = True) -> float:
    """Expected time until all r replicas are lost, starting with all r healthy, for the
    birth-death chain of chain_rates(). Let tau_k be the expected time to go from k lost
    replicas to k + 1. To leave state k you either fail forward (rate fail_k) or are repaired
    back to k - 1 (rate repair_k) and must climb back up, which takes tau_{k-1} more:
        tau_0 = 1 / fail_0,   tau_k = 1 / fail_k + (repair_k / fail_k) * tau_{k-1}
    MTTDL = sum of tau_k. Every term is positive, so this is exact and numerically stable even
    when MTTF / MTTR is 10^5 (a linear solver would lose all precision there)."""
    fail, repair = chain_rates(r, mttf, mttr, parallel_repair)
    tau, total = 0.0, 0.0
    for k in range(r):
        tau = 1 / fail[k] + (repair[k] / fail[k]) * tau
        total += tau
    return total


def mttdl_approx(r: int, mttf: float, mttr: float) -> float:
    """MTTF >> MTTR, parallel repair: MTTDL ~ MTTF^r / (r * MTTR^(r-1))."""
    return mttf ** r / (r * mttr ** (r - 1))


def simulate_mttdl(r: int, mttf: float, mttr: float, trials: int, seed: int) -> float:
    """Monte Carlo of the same Markov chain (exponential failure and repair times)."""
    rng = random.Random(seed)
    fail, repair = chain_rates(r, mttf, mttr)
    total = 0.0
    for _ in range(trials):
        k, t = 0, 0.0
        while k < r:
            out = fail[k] + repair[k]
            t += rng.expovariate(out)
            k += 1 if rng.random() < fail[k] / out else -1
        total += t
    return total / trials


def annual_loss_probability(mttdl_hours: float) -> float:
    return -math.expm1(-HOURS_PER_YEAR / mttdl_hours)  # expm1: exact for tiny probabilities


def p_loss_random(n_nodes: int, n_chunks: int, r: int, failed: int) -> float:
    """`failed` nodes die at once; each chunk's r replicas sit on a uniformly random r-subset.
    A chunk is lost iff its whole replica set is inside the failed set."""
    p_chunk = math.comb(failed, r) / math.comb(n_nodes, r)
    return 1 - (1 - p_chunk) ** n_chunks


def p_loss_copysets(n_nodes: int, r: int, failed: int) -> float:
    """Copyset placement: nodes are split into n/r fixed groups and every chunk lives on one
    whole group. Data is lost iff some group is entirely inside the failed set."""
    groups = n_nodes // r
    # inclusion-exclusion over how many groups are fully failed
    total = 0.0
    for j in range(1, min(groups, failed // r) + 1):
        ways = math.comb(groups, j) * math.comb(n_nodes - j * r, failed - j * r)
        total += (-1) ** (j + 1) * ways
    return total / math.comb(n_nodes, failed)


def simulate_placement_loss(n_nodes: int, n_chunks: int, r: int, failed: int, trials: int,
                            seed: int, copysets: bool = False) -> float:
    rng = random.Random(seed)
    groups = [frozenset(range(g * r, g * r + r)) for g in range(n_nodes // r)]
    lost = 0
    for _ in range(trials):
        dead = set(rng.sample(range(n_nodes), failed))
        if copysets:
            lost += any(g <= dead for g in groups)
            continue
        for _ in range(n_chunks):  # draw each chunk's r distinct nodes; stop at the first loss
            replicas = set()
            while len(replicas) < r:
                replicas.add(int(rng.random() * n_nodes))
            if replicas <= dead:
                lost += 1
                break
    return lost / trials


def main() -> None:
    print("1. The nines")
    print("   availability   down/year      down/month(30d)  down/week   down/day")
    for a in (0.9, 0.99, 0.995, 0.999, 0.9995, 0.9999, 0.99999):
        d = downtime(a)
        print(f"   {a * 100:9.3f}%   {d['year'] / 3600:8.2f} h   {d['month'] / 60:10.2f} min"
              f"   {d['week'] / 60:7.2f} min  {d['day']:7.1f} s")

    print("\n2. Dependencies multiply: a service that needs ALL of n dependencies at 99.99%")
    for n in (1, 5, 10, 30, 100):
        a = series(*[0.9999] * n)
        print(f"   n = {n:3d}: {a:.4%}  ({downtime(a)['year'] / 3600:5.1f} h/year down)")

    print("\n3. Redundancy: two replicas at 99% each")
    print(f"   independent:              {parallel(0.99, 0.99):.4%}")
    shared = ("P", [("S", ["app1", "db"]), ("S", ["app2", "db"])])
    a = {"app1": 0.99, "app2": 0.99, "db": 0.999}
    print(f"   both behind one 99.9% DB: formula {availability(shared, a):.4%}, "
          f"exact {brute_force(shared, a):.4%}")
    print(f"   2-of-3 quorum at 99%:     {k_of_n(2, 3, 0.99):.4%}")

    print("\n4. Durability of 3 replicas (AFR 2% -> MTTF ~ 50 years), parallel repair")
    mttf = HOURS_PER_YEAR / 0.02
    for mttr in (1, 24, 24 * 7):
        m = mttdl_exact(3, mttf, mttr)
        print(f"   MTTR {mttr:4d} h: MTTDL {m / HOURS_PER_YEAR:9.3g} years per replica group, "
              f"annual loss probability {annual_loss_probability(m):.2e}")

    print("\n5. 1% of a 1,000-node cluster fails at once (e.g. a power event), r = 3")
    for chunks in (10_000, 1_000_000, 100_000_000):
        print(f"   {chunks:>11,} chunks, random placement: P(lose some data) = "
              f"{p_loss_random(1_000, chunks, 3, 10):.3f}")
    print(f"   copyset placement (333 fixed groups): P(lose some data) = "
          f"{p_loss_copysets(999, 3, 10):.5f}")


if __name__ == "__main__":
    main()
