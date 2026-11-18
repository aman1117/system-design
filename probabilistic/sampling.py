"""
Sampling a stream: a fair sample of k items from a stream of unknown length, in O(k) memory.

Builds, from scratch:

  reservoir_sample(stream, k)       Algorithm R (Vitter 1985 credits it to Waterman): keep
                                    the first k; item i (1-based, i > k) replaces a uniformly
                                    random slot with probability k / i
  reservoir_sample_skip(stream, k)  Algorithm L (Li 1994): jump straight to the next item
                                    that will be kept, O(k (1 + log(n/k))) random numbers
                                    instead of n
  weighted_sample(stream, k)        A-Res (Efraimidis & Spirakis 2006): give item i the key
                                    u_i^(1 / w_i), u uniform in (0,1); keep the k largest keys
                                    (a min-heap). Inclusion probability grows with w_i
  merge_weighted(samples, k)        keys make samples MERGEABLE: the k largest keys of the
                                    union of shard samples = the sample of the union stream
  biased_sample(stream, k)          negative control: "replace a random slot with probability
                                    1/2" looks plausible and is heavily biased toward the end

Key idea (Algorithm R, by induction): after i items, each has probability k/i of being in the
reservoir. Item i+1 enters with probability k/(i+1); an item already inside survives with
probability 1 - (k/(i+1)) (1/k) = i/(i+1). So it is inside with prob (k/i)(i/(i+1)) = k/(i+1).

Run:
    python probabilistic/sampling.py       inclusion frequencies of each algorithm
"""
from __future__ import annotations

import heapq
import math
import random

_END = object()  # sentinel: the stream may legitimately contain None


def reservoir_sample(stream, k: int, rng: random.Random):
    """Algorithm R (Vitter 1985): one pass over any iterable, returns a list of min(k, n) items.
    Keeps the first k; item i (0-based, i >= k) replaces a uniformly chosen slot with
    probability k / (i + 1), so every item ends up kept with probability k / n. Draw only from
    `rng` (determinism). README section 9. Graded by probabilistic_check.py section 7:
    "Algorithm R: every item kept with probability k/n"."""
    reservoir = []
    for i, x in enumerate(stream):
        if i < k:
            reservoir.append(x)
        else:
            j = rng.randrange(i + 1)  # uniform in [0, i]: keep x with prob k / (i + 1)
            if j < k:
                reservoir[j] = x
    return reservoir


def reservoir_sample_skip(stream, k: int, rng: random.Random):
    it = iter(stream)
    reservoir = []
    for x in it:
        reservoir.append(x)
        if len(reservoir) == k:
            break
    if len(reservoir) < k:
        return reservoir
    w = math.exp(math.log(rng.random()) / k)
    while True:
        skip = int(math.log(rng.random()) / math.log(1.0 - w))
        for _ in range(skip):  # discard `skip` items without drawing random numbers
            if next(it, _END) is _END:
                return reservoir
        x = next(it, _END)
        if x is _END:
            return reservoir
        reservoir[rng.randrange(k)] = x
        w *= math.exp(math.log(rng.random()) / k)


def weighted_sample(stream, k: int, rng: random.Random, with_keys: bool = False):
    """stream yields (item, weight > 0). Returns k items (or (key, item) pairs)."""
    heap = []  # min-heap of (key, tiebreak, item)
    for t, (x, w) in enumerate(stream):
        key = rng.random() ** (1.0 / w)
        if len(heap) < k:
            heapq.heappush(heap, (key, t, x))
        elif key > heap[0][0]:
            heapq.heapreplace(heap, (key, t, x))
    if with_keys:
        return [(key, x) for key, _, x in heap]
    return [x for _, _, x in heap]


def merge_weighted(samples_with_keys, k: int):
    """Merge per-shard A-Res samples (lists of (key, item)) into a sample of the union."""
    allk = [kv for sample in samples_with_keys for kv in sample]
    return [x for _, x in heapq.nlargest(k, allk, key=lambda kv: kv[0])]


def biased_sample(stream, k: int, rng: random.Random):
    reservoir = []
    for x in stream:
        if len(reservoir) < k:
            reservoir.append(x)
        elif rng.random() < 0.5:
            reservoir[rng.randrange(k)] = x
    return reservoir


def inclusion_counts(sampler, n: int, k: int, trials: int, seed: int = 0):
    rng = random.Random(seed)
    counts = [0] * n
    for _ in range(trials):
        for x in sampler(range(n), k, rng):
            counts[x] += 1
    return counts


def main():
    n, k, trials = 20, 5, 20_000
    expected = trials * k / n
    print(f"Sample k = {k} of n = {n} items, {trials:,} trials: how often is each item kept?"
          f" (fair = {expected:,.0f})")
    for name, sampler in (("Algorithm R", reservoir_sample),
                          ("Algorithm L (skip)", reservoir_sample_skip),
                          ("biased (p = 1/2)", biased_sample)):
        c = inclusion_counts(sampler, n, k, trials)
        print(f"  {name:<19} first {c[0]:>6,}  middle {c[n // 2]:>6,}  last {c[-1]:>6,}"
              f"   min {min(c):>6,}  max {max(c):>6,}")
    rng = random.Random(1)
    items = [(i, float(i + 1)) for i in range(10)]
    counts = [0] * 10
    for _ in range(trials):
        counts[weighted_sample(items, 1, rng)[0]] += 1
    total_w = sum(w for _, w in items)
    print("\nA-Res with k = 1, weights 1..10: observed vs w_i / sum(w)")
    print("  " + "  ".join(f"{c / trials:.3f}/{w / total_w:.3f}"
                           for c, (_, w) in zip(counts, items)))


if __name__ == "__main__":
    main()
