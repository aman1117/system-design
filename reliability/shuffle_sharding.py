"""
Shuffle sharding from scratch: blast-radius math and a simulation that checks it.

The problem: n workers serve many customers. One customer sends a "poison" request (a query of
death, a payload that crashes the parser, a flood). Every worker that receives it goes down.

  no sharding     every customer can land on every worker   -> the poison kills all n workers,
                                                               100% of customers are down
  cells           n/k fixed groups of k workers             -> the poison kills one cell, the
                                                               k/n of customers in it are down
  shuffle shards  each customer gets its own random k-subset -> another customer is down only if
                  of the n workers (clients retry inside it)   ALL k of its workers are poisoned:
                                                               probability 1 / C(n, k)

The key idea: the number of distinct shards is C(n, k), which grows explosively (C(8, 2) = 28,
C(100, 5) = 75,287,520), so two customers rarely share their whole shard. The overlap of two
random shards follows the hypergeometric distribution:

    P(overlap = m) = C(k, m) * C(n - k, k - m) / C(n, k)

Run:
    python reliability/shuffle_sharding.py
"""
from __future__ import annotations

import random
from math import comb

SCHEMES = ["none", "cells", "shuffle"]


def overlap_pmf(n, k):
    """P(two independent random k-subsets of n workers share exactly m workers), m = 0..k."""
    total = comb(n, k)
    return [comb(k, m) * comb(n - k, k - m) / total for m in range(k + 1)]


def p_full_overlap(n, k):
    return 1 / comb(n, k)


def assign(scheme, n, k, customers, rng):
    """The set of workers each customer may be routed to."""
    workers = list(range(n))
    if scheme == "none":
        return [frozenset(workers)] * customers
    if scheme == "cells":
        cells = [frozenset(workers[i:i + k]) for i in range(0, n - n % k, k)]
        return [cells[rng.randrange(len(cells))] for _ in range(customers)]
    if scheme == "shuffle":
        return [frozenset(rng.sample(workers, k)) for _ in range(customers)]
    raise ValueError(scheme)


def blast_radius(shards, poison):
    """The poison customer's workers all die. Returns (fraction of OTHER customers with no healthy
    worker left = down, fraction with at least one dead worker = degraded but up)."""
    dead = shards[poison]
    down = degraded = 0
    for c, shard in enumerate(shards):
        if c == poison:
            continue
        hit = len(shard & dead)
        if hit == len(shard):
            down += 1
        elif hit:
            degraded += 1
    others = len(shards) - 1
    return down / others, degraded / others


def simulate(scheme, n, k, customers=2000, trials=20, seed=0):
    """Average blast radius over `trials` independent assignments and poison customers."""
    rng = random.Random(seed)
    down = degraded = 0.0
    for _ in range(trials):
        shards = assign(scheme, n, k, customers, rng)
        d, g = blast_radius(shards, rng.randrange(customers))
        down += d
        degraded += g
    return down / trials, degraded / trials


def overlap_histogram(n, k, pairs, seed=0):
    """Empirical distribution of |A & B| for `pairs` random pairs of shuffle shards."""
    rng = random.Random(seed)
    counts = [0] * (k + 1)
    workers = list(range(n))
    for _ in range(pairs):
        a = set(rng.sample(workers, k))
        b = rng.sample(workers, k)
        counts[sum(1 for w in b if w in a)] += 1
    return [c / pairs for c in counts]


def main():
    print("Distinct shards C(n, k) and the chance another customer shares your whole shard:")
    for n, k in [(8, 2), (100, 5), (2048, 4)]:
        print(f"  n={n:<5} k={k}: C(n,k) = {comb(n, k):>17,}   P(full overlap) = "
              f"{p_full_overlap(n, k):.3g}")

    print("\nOverlap distribution, n=8, k=2 (formula vs 200,000 random pairs):")
    for m, (f, e) in enumerate(zip(overlap_pmf(8, 2), overlap_histogram(8, 2, 200000))):
        print(f"  share {m} workers: formula {f:.4f}  simulated {e:.4f}")

    print("\nBlast radius of one poison customer, n=100 workers, k=5, 2,000 customers:")
    print(f"  {'scheme':<10}{'customers down':>16}{'degraded (up)':>16}")
    for scheme in SCHEMES:
        down, degraded = simulate(scheme, 100, 5)
        print(f"  {scheme:<10}{down * 100:>15.3f}%{degraded * 100:>15.2f}%")
    print(f"  formulas: none 100%, cells k/n = {5 / 100:.0%}, shuffle 1/C(100,5) = "
          f"{p_full_overlap(100, 5):.2e}")


if __name__ == "__main__":
    main()
