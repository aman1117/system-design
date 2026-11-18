"""
Heavy hitters: find the top items of a stream in O(k) memory.

"Which 100 hashtags are trending?", "which IPs send the most requests?", "which ads got the
most clicks this minute?": you can't keep a counter per distinct item (there are billions),
but you can keep k counters and still catch every item that is more than 1/k of the stream.

Builds, from scratch:

  MisraGries(k)        k - 1 counters. A new item when all are taken decrements EVERY
                       counter (and drops zeros). Each decrement "cancels" k distinct
                       occurrences, so it happens at most N/k times:
                           f(x) - N/k  <=  estimate(x)  <=  f(x)
  SpaceSaving(k)       k counters. A new item when all are taken REPLACES the minimum
                       counter m and starts at m + 1, remembering m as its possible error:
                           f(x) <= estimate(x) <= f(x) + min_count,   min_count <= N/k
                       O(1) per update with the "stream-summary" structure: buckets of
                       items with equal counts and a pointer to the minimum.
  CountMinTopK(k)      the common interview answer: a Count-Min sketch for frequencies plus
                       a size-k min-heap of the current top estimates.
  exact_top_k          the brute-force reference (a Counter).

Key idea (both algorithms): any item with frequency > N/k cannot be cancelled or evicted
often enough to disappear, so it is ALWAYS in the summary. False positives (small items
that happen to sit in a counter) are possible; false negatives above N/k are not.

Run:
    python probabilistic/heavy_hitters.py     recall and error on a Zipf and an adversarial stream
"""
from __future__ import annotations

import heapq
import random

from cms import CountMinSketch
from streams import adversarial_stream, exact_counts, zipf_stream


class MisraGries:
    def __init__(self, k: int):
        self.k = k
        self.counters = {}
        self.n = 0
        self.decrements = 0

    def update(self, item) -> None:
        self.n += 1
        c = self.counters
        if item in c:
            c[item] += 1
        elif len(c) < self.k - 1:
            c[item] = 1
        else:
            self.decrements += 1
            for key in list(c):
                if c[key] == 1:
                    del c[key]
                else:
                    c[key] -= 1

    def estimate(self, item) -> int:
        return self.counters.get(item, 0)

    def candidates(self, threshold: float):
        """Items whose true count MAY exceed threshold (est >= threshold - N/k)."""
        slack = self.n / self.k
        return {x for x, c in self.counters.items() if c + slack > threshold}

    def merge(self, other: "MisraGries") -> "MisraGries":
        """Mergeable summaries (Agarwal et al. 2012): add counters, then subtract the k-th
        largest count from all and keep the positive ones. Error stays <= N_total / k."""
        out = MisraGries(self.k)
        combined = dict(self.counters)
        for x, c in other.counters.items():
            combined[x] = combined.get(x, 0) + c
        if len(combined) > self.k - 1:
            kth = sorted(combined.values(), reverse=True)[self.k - 1]
            combined = {x: c - kth for x, c in combined.items() if c > kth}
        out.counters, out.n = combined, self.n + other.n
        return out


class SpaceSaving:
    """Space-Saving (Metwally, Agrawal, El Abbadi 2005) with an O(1) stream-summary."""

    def __init__(self, k: int):
        self.k = k
        self.count = {}           # item -> estimated count
        self.error = {}           # item -> overestimation bound (count of evicted predecessor)
        self.buckets = {}         # count -> set of items with that count
        self.min_count = 0
        self.n = 0

    def _move(self, item, old: int, new: int) -> None:
        if old:
            bucket = self.buckets[old]
            bucket.discard(item)
            if not bucket:
                del self.buckets[old]
                if self.min_count == old:
                    self.min_count = new
        self.buckets.setdefault(new, set()).add(item)
        self.count[item] = new
        if not old and (self.min_count == 0 or new < self.min_count):
            self.min_count = new

    def update(self, item) -> None:
        """Count one occurrence (Metwally et al. 2005, stream-summary buckets, O(1)).
        Monitored: +1. Fewer than k monitored: insert at count 1, error 0. Otherwise evict a
        minimum-count item m and insert the newcomer at count m + 1 with error m. Keeps
        self.count, self.error, self.buckets and self.min_count consistent and self.n = N, so
        count - error <= f <= count. README section 7. Graded by probabilistic_check.py
        section 5: the "zipf: ...", "uniform: ..." and "adversarial: ..." lines."""
        self.n += 1
        if item in self.count:
            self._move(item, self.count[item], self.count[item] + 1)
            return
        if len(self.count) < self.k:
            self.error[item] = 0
            self._move(item, 0, 1)
            if self.min_count > 1:
                self.min_count = 1
            return
        m = self.min_count
        victim = next(iter(self.buckets[m]))
        self.buckets[m].discard(victim)
        if not self.buckets[m]:
            del self.buckets[m]
        del self.count[victim], self.error[victim]
        self.error[item] = m
        self.count[item] = m + 1
        self.buckets.setdefault(m + 1, set()).add(item)
        if m not in self.buckets:
            self.min_count = m + 1

    def estimate(self, item) -> int:
        """Upper bound on f(item). For items not monitored, f <= min_count."""
        return self.count.get(item, self.min_count if len(self.count) >= self.k else 0)

    def guaranteed(self, item) -> int:
        """Lower bound on f(item): count - error."""
        return self.count[item] - self.error[item] if item in self.count else 0

    def top(self, n: int):
        return heapq.nlargest(n, self.count.items(), key=lambda kv: kv[1])


class CountMinTopK:
    """Count-Min sketch + a min-heap of the k largest estimates seen so far."""

    def __init__(self, k: int, width: int, depth: int = 4, seed: int = 0):
        self.k = k
        self.cms = CountMinSketch(width, depth, seed=seed, conservative=True)
        self.top = {}  # item -> latest estimate (at most k entries)

    def update(self, item) -> None:
        self.cms.update(item)
        est = self.cms.estimate(item)
        if item in self.top or len(self.top) < self.k:
            self.top[item] = est
            return
        smallest = min(self.top, key=self.top.get)  # a heap with lazy updates in production
        if est > self.top[smallest]:
            del self.top[smallest]
            self.top[item] = est

    def items(self):
        return sorted(self.top.items(), key=lambda kv: -kv[1])


def exact_top_k(stream, k: int):
    return exact_counts(stream).most_common(k)


def run(stream, k: int):
    counts = exact_counts(stream)
    n = len(stream)
    mg, ss = MisraGries(k), SpaceSaving(k)
    for x in stream:
        mg.update(x)
        ss.update(x)
    heavy = {x for x, c in counts.items() if c > n / k}
    mg_found = heavy <= set(mg.counters)
    ss_found = heavy <= set(ss.count)
    mg_err = max(counts[x] - mg.estimate(x) for x in counts)
    ss_err = max(ss.estimate(x) - counts[x] for x in ss.count)
    return heavy, mg_found, ss_found, mg_err, ss_err, mg, ss


def main():
    k = 100
    for name, stream in (("Zipf s=1.0", zipf_stream(100_000, 50_000, 1.0, random.Random(5))),
                         ("adversarial", adversarial_stream(100_000, k, random.Random(5)))):
        heavy, mg_ok, ss_ok, mg_err, ss_err, mg, ss = run(stream, k)
        n = len(stream)
        print(f"{name}: N = {n:,}, k = {k}, N/k = {n // k:,}, items above N/k: {len(heavy)}")
        print(f"  Misra-Gries ({k - 1} counters): all heavy found = {mg_ok}, "
              f"max underestimate = {mg_err:,} (bound {n // k:,}), decrements = {mg.decrements:,}")
        print(f"  Space-Saving ({k} counters):   all heavy found = {ss_ok}, "
              f"max overestimate = {ss_err:,} (bound min_count = {ss.min_count:,})")
    stream = zipf_stream(100_000, 50_000, 1.0, random.Random(5))
    truth = set(x for x, _ in exact_top_k(stream, 20))
    print("\nTop-20 recall on the Zipf stream (the 20th item has "
          f"{exact_top_k(stream, 20)[-1][1]:,} occurrences):")
    for k_ss in (20, 100, 1000):
        ss = SpaceSaving(k_ss)
        for x in stream:
            ss.update(x)
        got = {x for x, _ in ss.top(20)}
        print(f"  Space-Saving({k_ss:>4} counters): recall {len(got & truth) / 20:.0%}, "
              f"min_count {ss.min_count:,}")
    for width in (136, 544):
        cmk = CountMinTopK(20, width=width, depth=4, seed=1)
        for x in stream:
            cmk.update(x)
        got = {x for x, _ in cmk.items()}
        print(f"  CMS({width}x4, CU) + top-20 heap: recall {len(got & truth) / 20:.0%}")


if __name__ == "__main__":
    main()
