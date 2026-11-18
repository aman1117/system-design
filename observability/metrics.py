"""
Metric types from scratch: counters, gauges, histograms, labels, rate() and cardinality.

A metric is a number you update in-process and a scraper samples periodically. The *type*
decides which math is legal on the samples afterwards:

  Counter     only goes up (resets to 0 when the process restarts). Never graph it raw:
              graph increase()/rate(), which must detect and repair resets.
  Gauge       goes up and down (queue depth, memory). Sample it; you can average or max it.
  Histogram   a set of counters, one per `le` bucket, plus _sum and _count. Because they are
              counters they can be added across hosts and subtracted across time, so you
              can compute "p99 over the last 5 minutes over the whole fleet".
  Summary     quantiles computed inside each process: cheap to read, impossible to aggregate
              (sketches.average_of_quantiles shows why).

  Registry.render()          the Prometheus text exposition format
  increase(samples)          counter increase over a window with reset detection
  series_count(labels)       cardinality = product of label value counts (the bill)
  scrape(...)                a toy fleet: processes restart, the scraper samples counters

Key idea: every distinct combination of label values is a separate time series with its
own memory, index entry and storage. Cardinality multiplies; it never adds.

Run:
    python observability/metrics.py
"""
from __future__ import annotations

import bisect
import random
from typing import Dict, List, Sequence, Tuple

LabelKey = Tuple[Tuple[str, str], ...]


def _key(labels: Dict[str, str]) -> LabelKey:
    return tuple(sorted(labels.items()))


def _fmt_labels(key: LabelKey, extra: Sequence[Tuple[str, str]] = ()) -> str:
    items = list(key) + list(extra)
    if not items:
        return ""
    return "{" + ",".join(f'{k}="{v}"' for k, v in items) + "}"


class Counter:
    def __init__(self, name: str, help_text: str):
        self.name, self.help = name, help_text
        self.values: Dict[LabelKey, float] = {}

    def inc(self, amount: float = 1.0, **labels: str) -> None:
        if amount < 0:
            raise ValueError("counters only go up; use a Gauge")
        k = _key(labels)
        self.values[k] = self.values.get(k, 0.0) + amount

    def render(self) -> List[str]:
        out = [f"# HELP {self.name} {self.help}", f"# TYPE {self.name} counter"]
        out += [f"{self.name}{_fmt_labels(k)} {v:g}" for k, v in sorted(self.values.items())]
        return out


class Gauge:
    def __init__(self, name: str, help_text: str):
        self.name, self.help = name, help_text
        self.values: Dict[LabelKey, float] = {}

    def set(self, value: float, **labels: str) -> None:
        self.values[_key(labels)] = value

    def render(self) -> List[str]:
        out = [f"# HELP {self.name} {self.help}", f"# TYPE {self.name} gauge"]
        out += [f"{self.name}{_fmt_labels(k)} {v:g}" for k, v in sorted(self.values.items())]
        return out


class Histogram:
    def __init__(self, name: str, help_text: str, bounds: Sequence[float]):
        self.name, self.help, self.bounds = name, help_text, list(bounds)
        self.buckets: Dict[LabelKey, List[int]] = {}
        self.sums: Dict[LabelKey, float] = {}

    def observe(self, x: float, **labels: str) -> None:
        k = _key(labels)
        b = self.buckets.setdefault(k, [0] * (len(self.bounds) + 1))
        b[bisect.bisect_left(self.bounds, x)] += 1
        self.sums[k] = self.sums.get(k, 0.0) + x

    def render(self) -> List[str]:
        out = [f"# HELP {self.name} {self.help}", f"# TYPE {self.name} histogram"]
        for k in sorted(self.buckets):
            run = 0
            for bound, c in zip(self.bounds + [float("inf")], self.buckets[k]):
                run += c
                le = "+Inf" if bound == float("inf") else f"{bound:g}"
                out.append(f"{self.name}_bucket{_fmt_labels(k, [('le', le)])} {run}")
            out.append(f"{self.name}_sum{_fmt_labels(k)} {self.sums[k]:g}")
            out.append(f"{self.name}_count{_fmt_labels(k)} {run}")
        return out

    def series(self) -> int:
        return len(self.buckets) * (len(self.bounds) + 3)   # buckets + +Inf + _sum + _count


class Registry:
    def __init__(self):
        self.metrics: List[object] = []

    def register(self, m):
        self.metrics.append(m)
        return m

    def render(self) -> str:
        lines: List[str] = []
        for m in self.metrics:
            lines += m.render()
        return "\n".join(lines) + "\n"


# --------------------------------------------------------------------------------------
# Querying counters: increase() with reset detection
# --------------------------------------------------------------------------------------

def increase(samples: Sequence[Tuple[float, float]]) -> float:
    """Total increase of a counter over the samples (t, value), like PromQL's increase()
    without the extrapolation to the window edges: any drop means the process restarted and
    the counter started again from 0, so the new value is itself the increase since then."""
    total = 0.0
    for (_, prev), (_, cur) in zip(samples, samples[1:]):
        total += cur - prev if cur >= prev else cur
    return total


def naive_increase(samples: Sequence[Tuple[float, float]]) -> float:
    """last - first: what you get if you forget about restarts (negative control)."""
    return samples[-1][1] - samples[0][1]


def scrape(seed: int = 3, minutes: int = 120, restarts: int = 3,
           interval: int = 15) -> Tuple[List[Tuple[float, float]], float]:
    """A process serving ~100 req/s whose requests_total counter is scraped every
    `interval` s; it restarts `restarts` times (counter back to 0). Returns the scraped
    samples and the true number of requests served between the first and last scrape."""
    rng = random.Random(seed)
    restart_at = set(rng.sample(range(10, minutes * 60 // interval - 10), restarts))
    counter, true_total, samples = 0.0, 0.0, []
    for step in range(minutes * 60 // interval + 1):
        if step in restart_at:
            # Requests served between the previous scrape and the crash are lost with the
            # process's memory; only the ones after the restart are visible.
            before = rng.randint(0, 100 * interval)
            after = 100 * interval - before
            true_total += before + after
            counter = float(after)
        elif step > 0:
            n = rng.randint(90 * interval, 110 * interval)
            counter += n
            true_total += n
        samples.append((step * interval, counter))
    return samples, true_total


# --------------------------------------------------------------------------------------
# Cardinality
# --------------------------------------------------------------------------------------

def series_count(label_values: Dict[str, int], per_series: int = 1) -> int:
    """Number of time series a metric can produce: the product of label cardinalities."""
    n = per_series
    for v in label_values.values():
        n *= v
    return n


def cardinality_ladder(bytes_per_series: float = 4096.0) -> List[Tuple[str, int, float]]:
    """Add labels one at a time to an HTTP latency histogram (14 series per label set:
    11 default buckets + +Inf + _sum + _count). Returns (label added, series, GiB)."""
    labels: Dict[str, int] = {}
    ladder = []
    steps = [("service", 50), ("instance", 20), ("endpoint", 30), ("status_code", 8),
             ("region", 6), ("customer_tier", 4), ("user_id", 1000)]
    ladder.append(("(none)", series_count(labels, 14), 14 * bytes_per_series / 2 ** 30))
    for name, card in steps:
        labels[name] = card
        n = series_count(labels, 14)
        ladder.append((f"+{name} ({card})", n, n * bytes_per_series / 2 ** 30))
    return ladder


def _demo() -> None:
    reg = Registry()
    reqs = reg.register(Counter("http_requests_total", "Requests served."))
    inflight = reg.register(Gauge("http_inflight_requests", "Requests being served."))
    lat = reg.register(Histogram("http_request_duration_seconds", "Latency.",
                                 [0.05, 0.1, 0.25, 0.5, 1.0]))
    rng = random.Random(0)
    for _ in range(200):
        code = "500" if rng.random() < 0.02 else "200"
        reqs.inc(method="GET", code=code)
        lat.observe(rng.expovariate(1 / 0.08), method="GET")
    inflight.set(7)
    print("Exposition format (what GET /metrics returns):\n")
    print(reg.render())
    samples, truth = scrape()
    print(f"Counter scraped every 15 s for 2 h with 3 restarts: true requests {truth:,.0f}")
    print(f"  increase() with reset detection: {increase(samples):,.0f}"
          f"   ({(increase(samples) - truth) / truth:+.3%}: requests lost in crashes)")
    print(f"  naive last - first:              {naive_increase(samples):,.0f}"
          f"   ({(naive_increase(samples) - truth) / truth:+.1%})")
    print("\nCardinality of one latency histogram (14 series per label set, ~4 KiB/series):")
    for name, n, gib in cardinality_ladder():
        print(f"  {name:22s} {n:>16,} series {gib:>12,.2f} GiB")


if __name__ == "__main__":
    _demo()
