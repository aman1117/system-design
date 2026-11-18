"""
Test streams: skewed (Zipf) and adversarial item streams for the frequency sketches.

Real traffic is skewed: a few URLs, users, hashtags or ad ids get most of the events. The
frequency of the r-th most popular item is roughly proportional to 1 / r^s (Zipf's law,
s ~ 1 for web objects, words, queries). Sketch guarantees are worst-case, but their
*typical* error depends on this skew, so every check and figure in this folder runs on
these streams.

  zipf_weights(universe, s)          unnormalised Zipf weights 1/r^s for ranks 1..universe
  zipf_stream(n, universe, s, rng)   n draws (item ids 0..universe-1, id 0 most popular)
  exact_counts(stream)               the ground truth every sketch is compared against
  adversarial_stream(n, k)           every item a little below the N/k threshold, plus
                                     one true heavy hitter: the worst case for Misra-Gries

Run:
    python probabilistic/streams.py      head of a Zipf stream and its skew
"""
from __future__ import annotations

import bisect
import itertools
import random
from collections import Counter


def zipf_weights(universe: int, s: float = 1.0):
    return [1.0 / (r ** s) for r in range(1, universe + 1)]


def zipf_stream(n: int, universe: int = 100_000, s: float = 1.0, rng=None):
    rng = rng or random.Random(0)
    cumulative = list(itertools.accumulate(zipf_weights(universe, s)))
    total = cumulative[-1]
    return [bisect.bisect_left(cumulative, rng.random() * total) for _ in range(n)]


def exact_counts(stream):
    return Counter(stream)


def adversarial_stream(n: int, k: int, rng=None):
    """One item with frequency N/k + N/(4k), the rest spread so many items sit just below
    N/k; shuffled. A heavy-hitter algorithm with k counters must still report item 0."""
    rng = rng or random.Random(0)
    heavy = n // k + n // (4 * k)
    stream = [0] * heavy
    near = n // k - 1
    item = 1
    while len(stream) + near <= n:
        stream.extend([item] * near)
        item += 1
    while len(stream) < n:
        stream.append(item)
        item += 1
    rng.shuffle(stream)
    return stream


def main():
    stream = zipf_stream(200_000, universe=100_000, s=1.0, rng=random.Random(7))
    counts = exact_counts(stream)
    n = len(stream)
    top = counts.most_common(10)
    print(f"Zipf(s=1.0) stream: {n:,} events, {len(counts):,} distinct items")
    print("  top 10:", ", ".join(f"#{i}:{c:,}" for i, c in top))
    for share in (1, 10, 100, 1000):
        covered = sum(c for _, c in counts.most_common(share)) / n
        print(f"  top {share:>4} items = {covered:.1%} of all events")


if __name__ == "__main__":
    main()
