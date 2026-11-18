"""
Durability math: how many "nines" do 3x replication, Reed-Solomon and LRC really give you?

What it builds:
  - Scheme: a redundancy scheme as (n shards, k needed, survive[i] = P(still recoverable after
    the (i+1)-th concurrent loss | recoverable with i lost)). Replication and RS are MDS (survive
    is 1 up to n - k losses, then 0); LRC's survive probabilities come from enumerating loss
    patterns with reed_solomon.recoverable_fraction().
  - mttdl(): the exact mean time to data loss of the birth-death Markov chain
    (state i = shards currently lost; failures at rate (n - i) * lam, repairs at rate i * mu),
    solved as a linear system in exact rational arithmetic
  - mttdl_approx(): the closed form f! mu^f (n-f-1)! / (n! lam^(f+1)) for MDS codes
  - annual_loss() / nines(): P(lose a stripe in one year) = 1 - exp(-year / MTTDL)
  - simulate_mttdl(): a Monte-Carlo (Gillespie) simulation of the same chain, the check's
    independent estimate
  - mttr_hours(): repair time from disk size, repair bandwidth and declustering
  - simultaneous_loss_prob(): P(data loss) when f nodes die AT ONCE (a rack or power event),
    for random placement vs copysets: the correlated-failure blind spot of the Markov model
  - zone placement: az_cap() (shards per availability zone when a stripe is spread evenly),
    az_extra_failures() (losses a stripe still survives after a whole AZ is gone, negative = an
    AZ loss loses data), brute_az_extra_failures() (the same by enumerating loss patterns with
    the real code's rank test), cross_az_repair_reads(), degraded_read_amplification() and
    cross_az_read_fraction(): what spreading an erasure-coded stripe over AZs costs

Key idea: durability is a race between failure and repair. With f tolerated losses the loss rate
scales like lam^(f+1) / mu^f, so every extra parity shard multiplies MTTDL by roughly mu/lam
(~10^4 for a 2% AFR disk repaired in 1 hour), and halving MTTR is worth as much as a better disk.
But independent-failure models are optimistic: real losses come from correlated events
(a power outage, a bad firmware push, an operator command), which is why systems also spread
shards across racks and availability zones and keep deletes reversible.

Run:
    python blob_storage/durability.py
"""
from __future__ import annotations

import math
import random
from fractions import Fraction
from typing import List, Sequence

HOURS_PER_YEAR = 8766.0          # 365.25 days


class Scheme:
    def __init__(self, name: str, n: int, k: int, survive: Sequence[float],
                 repair_reads: float):
        self.name, self.n, self.k = name, n, k
        self.survive = list(survive)        # survive[i]: going from i to i + 1 lost shards
        self.repair_reads = repair_reads    # shards read to rebuild one lost shard

    @property
    def overhead(self) -> float:
        return self.n / self.k

    @property
    def tolerated(self) -> int:
        return sum(1 for p in self.survive if p >= 1.0)


def mds(name: str, n: int, k: int) -> Scheme:
    f = n - k
    return Scheme(name, n, k, [1.0] * f + [0.0], repair_reads=k)


def replication(r: int) -> Scheme:
    return mds(f"{r}x replication", r, 1)


def lrc_scheme(k: int = 12, l: int = 2, r: int = 2) -> Scheme:
    """Survive probabilities measured by enumerating every loss pattern of the real code."""
    from reed_solomon import LRC, mean_repair_reads, recoverable_fraction
    code = LRC(k, l, r)
    frac = [1.0]
    for losses in range(1, code.m + 2):
        ok, total = recoverable_fraction(code, losses) if losses <= code.m else (0, 1)
        frac.append(ok / total)
    survive = [frac[i + 1] / frac[i] if frac[i] else 0.0 for i in range(code.m + 1)]
    return Scheme(code.name, code.n, k, survive, repair_reads=mean_repair_reads(code))


def standard_schemes() -> List[Scheme]:
    return [replication(2), replication(3), mds("RS(6,3)", 9, 6), mds("RS(10,4)", 14, 10),
            mds("RS(17,3)", 20, 17), lrc_scheme(12, 2, 2)]


# ------------------------------------------------------------------ Markov chain

def mttdl(scheme: Scheme, afr: float, mttr_h: float) -> float:
    """Exact mean time to data loss, in hours, of the birth-death chain.

    State i = shards lost (0..len(survive)-1). From state i:
      failure:  rate (n - i) * lam; leads to i + 1 with prob survive[i], else to LOSS
      repair:   rate i * mu (every lost shard is rebuilt independently, in parallel)
    Expected time to absorption T_i satisfies (a_i + b_i) T_i = 1 + a_i s_i T_{i+1} + b_i T_{i-1}.
    """
    lam = Fraction(rate_from_afr(afr))
    mu = Fraction(1) / Fraction(mttr_h)
    states = len(scheme.survive)
    a = [(scheme.n - i) * lam for i in range(states)]
    b = [i * mu for i in range(states)]
    s = [Fraction(p) for p in scheme.survive]
    # Build the linear system A T = 1 and solve it by Gaussian elimination (exact).
    A = [[Fraction(0)] * states for _ in range(states)]
    rhs = [Fraction(1)] * states
    for i in range(states):
        A[i][i] = a[i] + b[i]
        if i + 1 < states:
            A[i][i + 1] = -a[i] * s[i]
        if i > 0:
            A[i][i - 1] = -b[i]
    T = _solve(A, rhs)
    return float(T[0])


def _solve(A: List[List[Fraction]], rhs: List[Fraction]) -> List[Fraction]:
    n = len(A)
    M = [row[:] + [r] for row, r in zip(A, rhs)]
    for c in range(n):
        p = next(r for r in range(c, n) if M[r][c] != 0)
        M[c], M[p] = M[p], M[c]
        for r in range(n):
            if r != c and M[r][c] != 0:
                f = M[r][c] / M[c][c]
                M[r] = [x - f * y for x, y in zip(M[r], M[c])]
    return [M[i][n] / M[i][i] for i in range(n)]


def rate_from_afr(afr: float) -> float:
    """Per-hour failure rate of one disk from its annualized failure rate."""
    return -math.log(1.0 - afr) / HOURS_PER_YEAR


def mttdl_approx(scheme: Scheme, afr: float, mttr_h: float) -> float:
    """Closed form for an MDS code tolerating f losses, valid when lam << mu:
    MTTDL ~ f! * mu^f * (n - f - 1)! / (n! * lam^(f + 1))."""
    n, f = scheme.n, scheme.tolerated
    lam, mu = rate_from_afr(afr), 1.0 / mttr_h
    return (math.factorial(f) * mu ** f * math.factorial(n - f - 1)
            / (math.factorial(n) * lam ** (f + 1)))


def mttdl_two_replicas(afr: float, mttr_h: float) -> float:
    """Exact closed form for 2 replicas (derived in the README): (3 lam + mu) / (2 lam^2)."""
    lam, mu = rate_from_afr(afr), 1.0 / mttr_h
    return (3 * lam + mu) / (2 * lam ** 2)


def annual_loss(mttdl_h: float, years: float = 1.0) -> float:
    return -math.expm1(-years * HOURS_PER_YEAR / mttdl_h)


def nines(p_loss: float) -> float:
    return -math.log10(p_loss) if p_loss > 0 else float("inf")


def simulate_mttdl(scheme: Scheme, afr: float, mttr_h: float, trials: int,
                   seed: int = 0) -> List[float]:
    """Monte-Carlo: run the chain until data loss, `trials` times. Returns loss times (h)."""
    rng = random.Random(seed)
    lam, mu = rate_from_afr(afr), 1.0 / mttr_h
    out = []
    for _ in range(trials):
        t, i = 0.0, 0
        while True:
            fail, rep = (scheme.n - i) * lam, i * mu
            t += rng.expovariate(fail + rep)
            if rng.random() < fail / (fail + rep):
                if rng.random() >= scheme.survive[i]:
                    break
                i += 1
            else:
                i -= 1
        out.append(t)
    return out


# ------------------------------------------------------------------ repair time

def mttr_hours(disk_tb: float, scheme: Scheme, per_disk_mb_s: float = 50.0,
               helpers: int = 100, detect_h: float = 0.5) -> float:
    """Detection delay + time to rebuild one dead disk's shards when `helpers` disks each
    contribute per_disk_mb_s of rebuild bandwidth. Every rebuilt byte needs `repair_reads`
    bytes read, so the read side (the bottleneck) moves repair_reads x the disk's data."""
    bytes_to_read = disk_tb * 1e12 * scheme.repair_reads
    seconds = bytes_to_read / (helpers * per_disk_mb_s * 1e6)
    return detect_h + seconds / 3600.0


# ------------------------------------------------------------------ correlated failures

def simultaneous_loss_prob(nodes: int, r: int, failed: int, stripes: int,
                           placement: str = "random") -> float:
    """P(at least one r-replica stripe has ALL replicas on the `failed` nodes) when `failed`
    nodes die at once. Random placement: each stripe picks r of `nodes` uniformly. Copysets:
    nodes are cut into nodes // r fixed groups and every stripe lives on exactly one group."""
    if failed < r:
        return 0.0
    if placement == "random":
        p_stripe = math.comb(failed, r) / math.comb(nodes, r)
        return -math.expm1(stripes * math.log1p(-p_stripe))
    groups = nodes // r
    # P(at least one of the `groups` groups is fully inside the failed set), by
    # inclusion-exclusion over how many groups are fully failed.
    total = math.comb(nodes, failed)
    p = 0.0
    for j in range(1, min(groups, failed // r) + 1):
        ways = math.comb(groups, j) * math.comb(nodes - j * r, failed - j * r)
        p += (-1) ** (j + 1) * ways / total
    return min(1.0, max(0.0, p))


def simulate_simultaneous_loss(nodes: int, r: int, failed: int, stripes: int,
                               placement: str, trials: int, seed: int = 0) -> float:
    rng = random.Random(seed)
    groups = [list(range(g * r, (g + 1) * r)) for g in range(nodes // r)]
    hits = 0
    for _ in range(trials):
        if placement == "random":
            layout = [rng.sample(range(nodes), r) for _ in range(stripes)]
        else:
            layout = [groups[rng.randrange(len(groups))] for _ in range(stripes)]
        dead = set(rng.sample(range(nodes), failed))
        hits += any(all(x in dead for x in s) for s in layout)
    return hits / trials


# ------------------------------------------------------------------ availability zones

def az_cap(n: int, zones: int) -> int:
    """Most shards any one zone holds when n shards are spread as evenly as possible."""
    return -(-n // zones)


def az_extra_failures(k: int, m: int, zones: int) -> int:
    """For an MDS (k, m) stripe spread evenly over `zones`: how many more shard losses it
    survives after losing its fullest zone. Negative: losing that zone alone loses data.
    Surviving an AZ needs m >= ceil(n / zones), i.e. overhead n/k >= zones / (zones - 1)."""
    return m - az_cap(k + m, zones)


def round_robin_zones(n: int, zones: int) -> List[int]:
    return [i % zones for i in range(n)]


def brute_az_extra_failures(code, zones: int) -> int:
    """The same number by brute force for any linear code (MDS or not): shard i lives in zone
    i % zones; find the largest d such that every (whole zone + any d other shards) loss pattern
    still has rank k. -1 if some zone loss alone is unrecoverable."""
    import itertools
    zone = round_robin_zones(code.n, zones)
    best = -1
    for d in range(code.n):
        for z in range(zones):
            lost_zone = {i for i in range(code.n) if zone[i] == z}
            rest = [i for i in range(code.n) if zone[i] != z]
            for extra in itertools.combinations(rest, d):
                if not code.recoverable(lost_zone | set(extra)):
                    return best
        best = d
    return best


def cross_az_repair_reads(k: int, m: int, zones: int) -> int:
    """Shard-sizes read ACROSS zones to rebuild one lost shard when every zone is full
    ((k + m) % zones == 0): the replacement must stay in the lost shard's zone (all others are
    at the cap), that zone has n/zones - 1 surviving helpers, the other k - (n/zones - 1)
    reads cross zones. Replication (k = 1) copies one replica, from another zone."""
    return k - min(k, (k + m) // zones - 1)


def degraded_read_amplification(k: int, zones: int) -> float:
    """Mean shards read per single-shard range read while one zone is down: a data shard in
    the dead zone costs k reads (decode), any other costs 1; averaged over which zone is down,
    1/zones of the data shards are dead: 1 + (k - 1) / zones."""
    return 1 + (k - 1) / zones


def cross_az_read_fraction(k: int, zones: int) -> float:
    """Fraction of a healthy full-chunk GET read from other zones: the k data shards are
    spread over the zones, the reader's zone holds 1/zones of them. Replication (k = 1)
    reads the local replica: 0."""
    return 0.0 if k == 1 else 1 - 1 / zones


def main() -> None:
    afr, disk_tb = 0.02, 20.0
    print(f"Disk AFR {afr:.0%}, {disk_tb:.0f} TB disks, rebuild from 100 helpers at 50 MB/s each,"
          " 30 min to detect")
    print(f"  {'scheme':<16}{'overhead':>9}{'tolerates':>10}{'MTTR h':>8}{'MTTDL years':>14}"
          f"{'P(loss)/yr':>12}{'nines':>7}")
    for s in standard_schemes():
        mttr = mttr_hours(disk_tb, s)
        m = mttdl(s, afr, mttr)
        p = annual_loss(m)
        print(f"  {s.name:<16}{s.overhead:>8.2f}x{s.tolerated:>10}{mttr:>8.1f}"
              f"{m / HOURS_PER_YEAR:>14.3g}{p:>12.2e}{nines(p):>7.1f}")
    print("\nSame MTTR (2 h) for everyone, to isolate the code itself:")
    for s in standard_schemes():
        p = annual_loss(mttdl(s, afr, 2.0))
        print(f"  {s.name:<16} {nines(p):5.1f} nines per stripe-year")
    s3 = replication(3)
    print("\n3x replication, nines vs MTTR:")
    for h in (1, 6, 24, 72, 168):
        print(f"  MTTR {h:>4} h: {nines(annual_loss(mttdl(s3, afr, h))):5.1f} nines")
    print("\nCorrelated failure: 1% of a 1,000-node cluster dies at once, 3 replicas,"
          " 10 million stripes")
    for placement in ("random", "copyset"):
        p = simultaneous_loss_prob(1000, 3, 10, 10_000_000, placement)
        print(f"  {placement:<8} P(lose some stripe) = {p:.4f}")
    print("\nSpreading a stripe over 3 availability zones (evenly; cross-AZ at $0.02/GB):")
    print(f"  {'scheme':<16}{'overhead':>9}{'per AZ':>7}{'after AZ loss':>15}{'repair x-AZ':>12}"
          f"{'degraded':>9}{'GET x-AZ':>9}")
    for name, k, m in (("3x replication", 1, 2), ("RS(4,2)", 4, 2), ("RS(6,3)", 6, 3),
                       ("RS(10,4)", 10, 4), ("RS(10,5)", 10, 5), ("RS(6,6)", 6, 6)):
        extra = az_extra_failures(k, m, 3)
        after = "LOSES DATA" if extra < 0 else f"+{extra} losses"
        rep = f"{cross_az_repair_reads(k, m, 3)}" if (k + m) % 3 == 0 else "-"
        print(f"  {name:<16}{(k + m) / k:>8.2f}x{az_cap(k + m, 3):>7}{after:>15}{rep:>12}"
              f"{degraded_read_amplification(k, 3):>8.2f}x{cross_az_read_fraction(k, 3):>9.0%}")
    tb = disk_tb * cross_az_repair_reads(6, 3, 3)
    print(f"  one dead {disk_tb:.0f} TB disk under RS(6,3) over 3 AZs: {tb:.0f} TB read across AZs"
          f" = ${tb * 1000 * 0.02:,.0f}")


if __name__ == "__main__":
    main()
