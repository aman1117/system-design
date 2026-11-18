"""
Capacity planning: forecast demand with growth and seasonality, then size a fleet with
headroom, N+2 spares and zone-loss survival; fit growth from history; simulate failures.

What it builds:
  - forecast()            peak demand per month = base * (1 + g)^m * seasonal[m mod 12]
  - fit_growth()          recovers g and the 12 seasonal factors from noisy history
                          (least squares on log demand, solved with Gauss-Jordan elimination)
  - plan()                servers needed at a target utilization, plus spares, plus enough
                          per zone that losing a whole zone still serves peak (running hotter)
  - procurement()         capacity bought ahead of demand given a lead time
  - overload_probability  P(more than `spares` servers down) - binomial formula vs simulation

Key idea: capacity = demand / (per-server capacity x target utilization), rounded up, then
padded for the failures you promise to survive. Every padding term is a cost you can name:
the headroom tax. A principal answer says which constraint binds (headroom, spares, or zone
loss) and what it costs per month.

Run:
    python principal/capacity.py
"""
from __future__ import annotations

import math
import random
from dataclasses import dataclass

# Retail-style seasonality: multipliers on the monthly peak, January = index 0.
SEASONAL = [0.92, 0.90, 0.95, 0.97, 0.98, 0.97, 0.96, 0.97, 1.00, 1.04, 1.25, 1.35]


def forecast(base_peak: float, monthly_growth: float, months: int,
             seasonal=SEASONAL, start_month: int = 0) -> list:
    """Peak demand for each of `months` months; base_peak is the de-seasonalized peak at m=0."""
    return [base_peak * (1 + monthly_growth) ** m * seasonal[(start_month + m) % 12]
            for m in range(months)]


def _solve(a: list, b: list) -> list:
    """Solve a x = b by Gauss-Jordan elimination with partial pivoting (a is square)."""
    n = len(b)
    m = [row[:] + [b[i]] for i, row in enumerate(a)]
    for col in range(n):
        pivot = max(range(col, n), key=lambda r: abs(m[r][col]))
        m[col], m[pivot] = m[pivot], m[col]
        p = m[col][col]
        m[col] = [v / p for v in m[col]]
        for r in range(n):
            if r != col and m[r][col] != 0.0:
                f = m[r][col]
                m[r] = [v - f * w for v, w in zip(m[r], m[col])]
    return [m[i][n] for i in range(n)]


def fit_growth(history: list, start_month: int = 0) -> tuple:
    """Fit log(y_t) = a + b*t + s[t mod 12] with sum(s) = 0 by least squares.
    Returns (monthly_growth, seasonal multipliers normalized to mean 1, base_peak)."""
    n = len(history)
    # Design: intercept, slope, 11 seasonal dummies (month 11 = minus the sum of the others).
    rows, ys = [], []
    for t, y in enumerate(history):
        mo = (start_month + t) % 12
        dummies = [0.0] * 11
        if mo < 11:
            dummies[mo] = 1.0
        else:
            dummies = [-1.0] * 11
        rows.append([1.0, float(t)] + dummies)
        ys.append(math.log(y))
    k = len(rows[0])
    ata = [[sum(rows[i][p] * rows[i][q] for i in range(n)) for q in range(k)] for p in range(k)]
    aty = [sum(rows[i][p] * ys[i] for i in range(n)) for p in range(k)]
    coef = _solve(ata, aty)
    a, b, s = coef[0], coef[1], coef[2:]
    s = s + [-sum(s)]
    mult = [math.exp(v) for v in s]
    mean = sum(mult) / 12
    seasonal = [v / mean for v in mult]
    return math.exp(b) - 1, seasonal, math.exp(a) * mean


@dataclass
class Plan:
    total: int            # servers to run
    per_zone: int
    binding: str          # which constraint set the number
    util_normal: float    # utilization at peak with every server up
    util_zone_loss: float  # utilization at peak after losing one zone


def plan(peak: float, per_server: float, target_util: float = 0.6, spares: int = 2,
         zones: int = 3, survive_zone_loss: bool = True, emergency_util: float = 0.85,
         policy: str = "B") -> Plan:
    """Policy B (default): smallest even-across-zones fleet such that
       (a) (total - spares) * per_server * target_util >= peak     (headroom + N+spares)
       (b) if survive_zone_loss: (zones - 1) * per_zone * per_server * emergency_util >= peak
    Spreading evenly matters: an uneven fleet loses more when its biggest zone dies.
    Policy A (keep target_util after a zone loss): zones * ceil(base / (zones - 1)) + spares,
    base = ceil(peak / (per_server * target_util)), as estimation.servers_needed. README 11."""
    if policy == "A" and survive_zone_loss and zones > 1:
        base = math.ceil(peak / (per_server * target_util) - 1e-9)
        k = math.ceil(base / (zones - 1))
        total = zones * k + spares
        return Plan(total, math.ceil(total / zones), "zone loss, policy A",
                    peak / (total * per_server),
                    peak / ((total - total // zones) * per_server))
    normal = math.ceil(peak / (per_server * target_util) - 1e-9) + spares
    k_headroom = math.ceil(normal / zones)
    k_zone = 0
    if survive_zone_loss and zones > 1:
        k_zone = math.ceil(peak / ((zones - 1) * per_server * emergency_util) - 1e-9)
    k = max(k_headroom, k_zone, 1)
    binding = "zone loss" if k_zone > k_headroom else "headroom + spares"
    total = k * zones
    util_zl = peak / ((zones - 1) * k * per_server) if zones > 1 else float("inf")
    return Plan(total, k, binding, peak / (total * per_server), util_zl)


def procurement(peaks: list, per_server: float, lead_time: int, batch_months: int = 3,
                **plan_kw) -> list:
    """Capacity in place each month when you can only add servers every `batch_months` and
    each order takes `lead_time` months: at the start of every batch, provision for the max
    demand until the next batch can land."""
    caps = []
    for m in range(len(peaks)):
        start = (m // batch_months) * batch_months
        horizon = peaks[start:min(len(peaks), start + batch_months + lead_time)]
        caps.append(plan(max(horizon), per_server, **plan_kw).total)
    return caps


def overload_probability(n: int, spares: int, p_down: float) -> float:
    """P(more than `spares` of n independent servers are down) = 1 - binomial CDF."""
    return 1.0 - sum(math.comb(n, i) * p_down ** i * (1 - p_down) ** (n - i)
                     for i in range(spares + 1))


def simulate_overload(n: int, spares: int, p_down: float, hours: int, seed: int) -> float:
    """Fraction of simulated hours in which more than `spares` servers are down."""
    rng = random.Random(seed)
    bad = 0
    for _ in range(hours):
        down = sum(1 for _ in range(n) if rng.random() < p_down)
        bad += down > spares
    return bad / hours


def sample_history(months: int = 36, growth: float = 0.04, base: float = 20_000,
                   noise: float = 0.05, seed: int = 7) -> list:
    rng = random.Random(seed)
    return [v * math.exp(rng.gauss(0, noise)) for v in forecast(base, growth, months)]


def main():
    hist = sample_history()
    g, seas, base = fit_growth(hist)
    print("1. Fit growth + seasonality from 36 months of noisy history (true g = 4.0%/month)")
    print(f"   fitted g = {100 * g:.2f}%/month  ({100 * ((1 + g) ** 12 - 1):.0f}%/year), "
          f"Dec factor {seas[11]:.2f} (true {SEASONAL[11] / (sum(SEASONAL) / 12):.2f})")

    now_peak = base * (1 + g) ** len(hist)
    peaks = forecast(now_peak, g, 24)
    per_server, lead = 1_000, 3
    print(f"\n2. Plan the next 24 months: per-server capacity {per_server:,} QPS at the SLO knee, "
          "target 60% utilization, N+2, 3 zones, survive a zone at 85%")
    print(f"   {'month':>5s} {'peak QPS':>10s} {'servers':>8s} {'per zone':>8s} "
          f"{'util':>6s} {'util -AZ':>8s}  binding")
    for m in range(0, 24, 3):
        p = plan(peaks[m], per_server)
        print(f"   {m:5d} {peaks[m]:10,.0f} {p.total:8d} {p.per_zone:8d} "
              f"{100 * p.util_normal:5.0f}% {100 * p.util_zone_loss:7.0f}%  {p.binding}")

    caps = procurement(peaks, per_server, lead_time=lead)
    jit = [plan(v, per_server).total for v in peaks]
    tax = sum(caps) / sum(jit) - 1
    print(f"\n3. Quarterly orders with a {lead}-month lead time: servers grow {caps[0]} -> "
          f"{caps[-1]}; {100 * tax:.0f}% more server-months than just-in-time "
          f"({sum(caps):,} vs {sum(jit):,})")

    peak = 50_000
    print(f"\n4. The headroom tax at {peak:,} QPS peak ({per_server:,} QPS per server):")
    for label, kw in [("no headroom, N+0, 1 zone", dict(target_util=1.0, spares=0, zones=1,
                                                        survive_zone_loss=False)),
                      ("60% target, N+0, 1 zone", dict(spares=0, zones=1,
                                                       survive_zone_loss=False)),
                      ("60% target, N+2, 1 zone", dict(zones=1, survive_zone_loss=False)),
                      ("60% target, N+2, 3 zones, policy B (85% after loss)", dict()),
                      ("60% target, N+2, 2 zones, policy B (85% after loss)", dict(zones=2)),
                      ("60% target, N+2, 3 zones, policy A (60% after loss)", dict(policy="A")),
                      ("60% target, N+2, 2 zones, policy A (60% after loss)",
                       dict(zones=2, policy="A"))]:
        p = plan(peak, per_server, **kw)
        print(f"   {label:52s} {p.total:4d} servers ({p.binding}; "
              f"{100 * p.util_zone_loss:.0f}% after a zone loss)" if "zones," in label else
              f"   {label:52s} {p.total:4d} servers ({p.binding})")

    n, p_down = 60, 0.01
    print(f"\n5. P(headroom breach) = P(more than the spares are down) for {n} servers, "
          "each down 1% of hours:")
    for spares in (0, 1, 2, 3):
        f = overload_probability(n, spares, p_down)
        print(f"   N+{spares}: {100 * f:7.3f}% of hours  (~{f * 8760:,.0f} h/year)")


if __name__ == "__main__":
    main()
