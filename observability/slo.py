"""
SLOs, error budgets and multi-window multi-burn-rate alerting, from scratch.

An SLO turns "is the service healthy?" into arithmetic. With a 99.9% availability SLO over
30 days, the **error budget** is 0.1% of the period's requests; the **burn rate** is how fast
you spend it relative to plan:

    burn rate = error ratio / (1 - SLO)          (1.0 = budget exactly used up in 30 days)
    budget consumed in a window = burn rate * window / period

Paging on "error ratio > 0.1% over 5 minutes" pages on every blip; paging on the 30-day
ratio pages days late. The Google SRE workbook's answer is to page when the budget is being
burned fast enough to matter, measured over a long window (significance) AND a short window
(the problem is still happening, so the alert resets quickly):

    severity  long  short  burn rate  budget consumed when it fires
    page      1 h   5 m    14.4       2%   = 14.4 * 1 / 720
    page      6 h   30 m   6          5%   = 6 * 6 / 720
    ticket    3 d   6 h    1          10%  = 1 * 72 / 720

  Timeline / make_timeline()    requests and errors per minute for 30 days: diurnal traffic,
                                background errors, deploy blips, injected incidents
  AlertRule / evaluate()        multi-window burn-rate rules evaluated every minute with
                                prefix sums (O(1) per window)
  detection_time_formula()      closed form: t = burn * (1 - SLO) * window / error ratio
  score()                       precision, recall, detection time and reset time of a rule
                                set against the incidents that really happened

Run:
    python observability/slo.py
"""
from __future__ import annotations

import math
import random
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Sequence, Tuple

MINUTES_PER_DAY = 1440
PERIOD_DAYS = 30
PERIOD_MIN = PERIOD_DAYS * MINUTES_PER_DAY      # 43,200 minutes
SLO = 0.999
BUDGET = 1 - SLO


def burn_rate_for(budget_fraction: float, window_min: float,
                  period_min: float = PERIOD_MIN) -> float:
    """Burn rate that consumes `budget_fraction` of the budget in `window_min`."""
    return budget_fraction * period_min / window_min


def budget_consumed(burn: float, window_min: float, period_min: float = PERIOD_MIN) -> float:
    return burn * window_min / period_min


def detection_time_formula(burn: float, window_min: float, error_ratio: float,
                           budget: float = BUDGET) -> float:
    """Minutes after a step to `error_ratio` (from ~0) until the window's average error
    ratio reaches burn * budget, assuming flat traffic. inf if it never does."""
    threshold = burn * budget
    if error_ratio < threshold:
        return math.inf
    return threshold * window_min / error_ratio


@dataclass
class AlertRule:
    name: str
    long_min: int
    short_min: int          # 0 = single-window rule
    burn: float

    @property
    def threshold(self) -> float:
        return self.burn * BUDGET


WORKBOOK_PAGE = [AlertRule("1h/5m @14.4x", 60, 5, 14.4), AlertRule("6h/30m @6x", 360, 30, 6.0)]
WORKBOOK_TICKET = [AlertRule("3d/6h @1x", 3 * MINUTES_PER_DAY, 360, 1.0)]

STRATEGIES: Dict[str, List[AlertRule]] = {
    "ratio > SLO over 5m": [AlertRule("5m @1x", 5, 0, 1.0)],
    "ratio > 10x SLO over 5m": [AlertRule("5m @10x", 5, 0, 10.0)],
    "1h @14.4x (single window)": [AlertRule("1h @14.4x", 60, 0, 14.4)],
    "1h/5m @14.4x": [WORKBOOK_PAGE[0]],
    "workbook: 1h/5m@14.4 + 6h/30m@6": WORKBOOK_PAGE,
}


# --------------------------------------------------------------------------------------
# Synthetic timelines
# --------------------------------------------------------------------------------------

@dataclass
class Incident:
    start: int
    duration: int
    error_ratio: float

    @property
    def end(self) -> int:
        return self.start + self.duration


@dataclass
class Timeline:
    requests: List[float]
    errors: List[float]
    incidents: List[Incident] = field(default_factory=list)
    _r: List[float] = field(default_factory=list, repr=False)
    _e: List[float] = field(default_factory=list, repr=False)

    def __post_init__(self):
        self._r, self._e = [0.0], [0.0]
        for r, e in zip(self.requests, self.errors):
            self._r.append(self._r[-1] + r)
            self._e.append(self._e[-1] + e)

    def __len__(self) -> int:
        return len(self.requests)

    def ratio(self, m: int, window: int) -> float:
        """Error ratio over the `window` minutes ending at minute m (inclusive)."""
        lo = max(0, m + 1 - window)
        req = self._r[m + 1] - self._r[lo]
        return (self._e[m + 1] - self._e[lo]) / req if req else 0.0

    def budget_used(self, lo: int = 0, hi: Optional[int] = None) -> float:
        """Fraction of the period's error budget consumed by minutes [lo, hi)."""
        hi = len(self) if hi is None else hi
        allowed = BUDGET * self._r[len(self)] * PERIOD_MIN / len(self)
        return (self._e[hi] - self._e[lo]) / allowed


def poisson(rng: random.Random, lam: float) -> int:
    if lam < 30:
        limit, k, p = math.exp(-lam), 0, 1.0
        while True:
            p *= rng.random()
            if p <= limit:
                return k
            k += 1
    return max(0, int(round(rng.gauss(lam, math.sqrt(lam)))))


def make_timeline(seed: int = 0, minutes: int = PERIOD_MIN, rpm: float = 6000.0,
                  diurnal: float = 0.6, background: float = 0.0002,
                  incidents: Sequence[Incident] = (), blips_per_day: float = 2.0,
                  noise: bool = True) -> Timeline:
    """Per-minute traffic around `rpm` (+-60% over the day), background error ratio,
    short deploy blips (1-3 min of 1-5% errors: real but not page-worthy) and incidents.
    noise=False: exact expected counts, flat traffic, no blips (for closed-form checks)."""
    rng = random.Random(seed)
    ratio = [background] * minutes
    if noise:
        for _ in range(int(blips_per_day * minutes / MINUTES_PER_DAY)):
            s, d = rng.randrange(minutes), rng.randint(1, 3)
            for m in range(s, min(minutes, s + d)):
                ratio[m] = max(ratio[m], rng.uniform(0.01, 0.05))
    for inc in incidents:
        for m in range(inc.start, min(minutes, inc.end)):
            ratio[m] = max(ratio[m], inc.error_ratio)
    req, err = [], []
    for m in range(minutes):
        if noise:
            mean = rpm * (1 + diurnal * math.sin(2 * math.pi * (m % MINUTES_PER_DAY)
                                                 / MINUTES_PER_DAY - math.pi / 2))
            n = poisson(rng, mean)
            req.append(float(n))
            err.append(float(min(n, poisson(rng, n * ratio[m]))))
        else:
            req.append(rpm)
            err.append(rpm * ratio[m])
    return Timeline(req, err, list(incidents))


def random_incidents(rng: random.Random, n: int, minutes: int = PERIOD_MIN) -> List[Incident]:
    """Log-uniform severity (0.05% .. 30% errors) and duration (3 min .. 6 h), spaced apart."""
    out: List[Incident] = []
    slots = rng.sample(range(1, minutes // 720 - 1), n)
    for s in sorted(slots):
        ratio = math.exp(rng.uniform(math.log(0.0005), math.log(0.3)))
        duration = int(math.exp(rng.uniform(math.log(3), math.log(360))))
        out.append(Incident(s * 720 + rng.randrange(300), duration, ratio))
    return out


# --------------------------------------------------------------------------------------
# Alert evaluation and scoring
# --------------------------------------------------------------------------------------

def evaluate(tl: Timeline, rules: Sequence[AlertRule]) -> List[bool]:
    """Firing state per minute: any rule whose long AND short window exceed its threshold."""
    firing = []
    for m in range(len(tl)):
        on = False
        for r in rules:
            if tl.ratio(m, r.long_min) >= r.threshold and \
                    (r.short_min == 0 or tl.ratio(m, r.short_min) >= r.threshold):
                on = True
                break
        firing.append(on)
    return firing


def episodes(firing: Sequence[bool]) -> List[Tuple[int, int]]:
    """Contiguous firing intervals [start, end)."""
    out, start = [], None
    for m, f in enumerate(firing):
        if f and start is None:
            start = m
        elif not f and start is not None:
            out.append((start, m))
            start = None
    if start is not None:
        out.append((start, len(firing)))
    return out


@dataclass
class Score:
    pages: int
    true_pages: int
    significant: int
    detected: int
    detect_minutes: List[float]
    reset_minutes: List[float]
    missed_budget: float        # budget consumed by significant incidents never paged

    @property
    def precision(self) -> float:
        return self.true_pages / self.pages if self.pages else 1.0

    @property
    def recall(self) -> float:
        return self.detected / self.significant if self.significant else 1.0


def score(tl: Timeline, rules: Sequence[AlertRule], significant_budget: float = 0.02,
          grace: int = 60) -> Score:
    """A page is 'true' if it starts during an incident or within `grace` min after one.
    An incident is significant if it consumed >= `significant_budget` of the 30-day budget;
    it is detected if a page starts during it or within `grace` min after it ends."""
    eps = episodes(evaluate(tl, rules))
    true_pages = sum(1 for s, _ in eps
                     if any(i.start <= s < i.end + grace for i in tl.incidents))
    sig = [i for i in tl.incidents if tl.budget_used(i.start, i.end) >= significant_budget]
    detected, delays, resets, missed = 0, [], [], 0.0
    for inc in sig:
        hits = [(s, e) for s, e in eps if inc.start <= s < inc.end + grace]
        if hits:
            detected += 1
            delays.append(hits[0][0] - inc.start)
            resets.append(max(0, hits[-1][1] - inc.end))
        else:
            missed += tl.budget_used(inc.start, inc.end)
    return Score(len(eps), true_pages, len(sig), detected, delays, resets, missed)


def compare_strategies(seeds: Sequence[int] = range(6), incidents_per_month: int = 12
                       ) -> Dict[str, Score]:
    """Same random months for every strategy; scores are summed over the months."""
    totals: Dict[str, Score] = {k: Score(0, 0, 0, 0, [], [], 0.0) for k in STRATEGIES}
    for seed in seeds:
        rng = random.Random(1000 + seed)
        tl = make_timeline(seed, incidents=random_incidents(rng, incidents_per_month))
        for name, rules in STRATEGIES.items():
            s, t = score(tl, rules), totals[name]
            t.pages += s.pages
            t.true_pages += s.true_pages
            t.significant += s.significant
            t.detected += s.detected
            t.detect_minutes += s.detect_minutes
            t.reset_minutes += s.reset_minutes
            t.missed_budget += s.missed_budget
    return totals


def median(xs: Sequence[float]) -> float:
    s = sorted(xs)
    return s[len(s) // 2] if s else float("nan")


def _demo() -> None:
    print(f"SLO {SLO:.1%} over {PERIOD_DAYS} days: budget = {BUDGET * PERIOD_MIN:.1f} minutes of "
          f"total outage ({BUDGET:.1%} of requests)")
    print("\nSRE workbook burn rates (burn = budget fraction * period / window):")
    for frac, window, name in ((0.02, 60, "1 h"), (0.05, 360, "6 h"), (0.10, 4320, "3 d")):
        b = burn_rate_for(frac, window)
        print(f"  {frac:4.0%} of budget in {name:>3}: burn {b:5.1f}x = error ratio "
              f"{b * BUDGET:.2%}; budget gone in {PERIOD_MIN / b / 60:6.1f} h at that rate")
    print("\nDetection time (min) after a step to error ratio e, flat traffic:")
    print(f"  {'e':>7} " + " ".join(f"{r.name:>14}" for r in WORKBOOK_PAGE + WORKBOOK_TICKET))
    for e in (1.0, 0.1, 0.02, 0.01, 0.005, 0.002):
        cells = [detection_time_formula(r.burn, r.long_min, e)
                 for r in WORKBOOK_PAGE + WORKBOOK_TICKET]
        print(f"  {e:7.1%} " + " ".join(f"{c:14.1f}" for c in cells))

    tl = make_timeline(0, incidents=[Incident(10 * 1440 + 600, 45, 0.03)])
    print(f"\nOne month, one 45-min incident at 3% errors: budget used "
          f"{tl.budget_used():.1%} (incident alone: "
          f"{tl.budget_used(10 * 1440 + 600, 10 * 1440 + 645):.1%})")
    print("\nAlert strategies over 6 simulated months (12 random incidents each):")
    print(f"  {'strategy':34s} {'pages':>6} {'precision':>9} {'recall':>7} "
          f"{'median detect':>13} {'median reset':>12}")
    for name, s in compare_strategies().items():
        print(f"  {name:34s} {s.pages:6d} {s.precision:9.0%} {s.recall:7.0%} "
              f"{median(s.detect_minutes):10.0f} min {median(s.reset_minutes):9.0f} min")


if __name__ == "__main__":
    _demo()
