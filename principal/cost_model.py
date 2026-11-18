"""
A small total-cost-of-ownership (TCO) calculator for cloud architectures.

What it builds: a price table (approximate 2024 us-east-1 list prices, illustrative only),
tiered egress pricing, compute pricing under on-demand vs 1-year vs 3-year commitments, a
monthly bill for three sample architectures, the commitment break-even utilization, and a
build-vs-buy cumulative cost comparison.

Key idea: in an interview, "cost" is not a vibe, it is four multiplications. Compute is
instance-hours x rate, storage is GB-months x rate, transfer is GB x a *tiered* rate, and
requests are count x rate per thousand. Once you write the four lines down, the dominant
term jumps out - and it is very often egress or cross-AZ transfer, not the servers you spent
20 minutes drawing.

PRICES ARE ILLUSTRATIVE. They approximate public 2024 us-east-1 list prices so the
*proportions* are realistic; real bills depend on region, negotiated discounts, free tiers
and the month you read this. Re-check current pricing before quoting a number at work.

Run:
    python principal/cost_model.py
"""
from __future__ import annotations

import math
from dataclasses import dataclass, field

HOURS_PER_MONTH = 730          # 8,760 h / 12
# Tier boundaries use decimal TB (1 TB = 1,000 GB); close enough for estimates.

# Approximate 2024 us-east-1 list prices (USD). Illustrative: re-check before you rely on them.
PRICES = {
    "general_hr": 0.192,        # 4 vCPU / 16 GiB general-purpose VM (m6i.xlarge class)
    "memory_hr": 0.252,         # 4 vCPU / 32 GiB memory-optimized VM (r6i.xlarge class)
    "block_gb_month": 0.08,     # network block storage (gp3 class)
    "get_per_1k": 0.0004,       # object GET requests
    "put_per_1k": 0.005,        # object PUT requests
    "cross_az_gb": 0.02,        # inter-AZ transfer: 0.01 out + 0.01 in
    "cdn_req_per_10k": 0.01,    # CDN HTTPS requests
}
# (tier size in GB, $/GB); the last tier has size None = unbounded.
INTERNET_EGRESS_TIERS = [(10_000, 0.09), (40_000, 0.085), (100_000, 0.07), (None, 0.05)]
CDN_EGRESS_TIERS = [(10_000, 0.085), (40_000, 0.080), (100_000, 0.060), (350_000, 0.040),
                    (524_000, 0.030), (4_000_000, 0.025), (None, 0.020)]
OBJECT_STORAGE_TIERS = [(50_000, 0.023), (450_000, 0.022), (None, 0.021)]   # $/GB-month
# Effective hourly rate as a fraction of on-demand (typical no-upfront commitments).
COMMITMENT_FACTOR = {"on_demand": 1.0, "reserved_1y": 0.62, "reserved_3y": 0.40}
ENGINEER_YEAR = 250_000         # fully loaded cost of one engineer-year: an assumption


def tiered_cost(gb: float, tiers) -> float:
    """Total $ for `gb` under `tiers` = [(size_gb or None for "the rest", $ per GB), ...].
    Marginal, like a tax bracket: each GB pays the price of the tier it falls in, so the
    bill is continuous and never decreases with usage (not "the whole volume at one rate").
    README section 10; graded by principal_check.py section 1 ("tiered egress == GB-by-GB brute
    force", "== clamp formulation", "1 PB egress", "more usage never lowers the bill")."""
    total, remaining = 0.0, gb
    for size, price in tiers:
        chunk = remaining if size is None else min(remaining, size)
        total += chunk * price
        remaining -= chunk
        if remaining <= 0:
            break
    return total


def compute_cost(instances: dict, commitment: str = "on_demand",
                 hours: float = HOURS_PER_MONTH) -> float:
    """instances: {"general_hr": count, "memory_hr": count}. Commitments discount compute only."""
    factor = COMMITMENT_FACTOR[commitment]
    return sum(PRICES[kind] * n * hours * factor for kind, n in instances.items())


def commitment_breakeven(commitment: str) -> float:
    """A commitment is billed for every hour; on-demand only for the hours used. Break-even
    utilization u solves u * rate = factor * rate, so u = factor."""
    return COMMITMENT_FACTOR[commitment]


def cost_at_utilization(rate_hr: float, utilization: float, commitment: str) -> float:
    """Monthly cost of one instance slot that is needed `utilization` of the month."""
    if commitment == "on_demand":
        return rate_hr * HOURS_PER_MONTH * utilization
    return rate_hr * HOURS_PER_MONTH * COMMITMENT_FACTOR[commitment]


@dataclass
class Architecture:
    name: str
    instances: dict
    block_gb: float = 0.0
    object_gb: float = 0.0
    object_gets: float = 0.0
    object_puts: float = 0.0
    internet_egress_gb: float = 0.0
    cdn_egress_gb: float = 0.0
    cdn_requests: float = 0.0
    cross_az_gb: float = 0.0
    note: str = ""


CATEGORIES = ["compute", "storage", "requests", "egress", "cross_az"]


def monthly_bill(arch: Architecture, commitment: str = "on_demand") -> dict:
    """Return {category: $ per month}. Categories are what you would say out loud."""
    return {
        "compute": compute_cost(arch.instances, commitment),
        "storage": (arch.block_gb * PRICES["block_gb_month"]
                    + tiered_cost(arch.object_gb, OBJECT_STORAGE_TIERS)),
        "requests": (arch.object_gets / 1000 * PRICES["get_per_1k"]
                     + arch.object_puts / 1000 * PRICES["put_per_1k"]
                     + arch.cdn_requests / 10_000 * PRICES["cdn_req_per_10k"]),
        "egress": (tiered_cost(arch.internet_egress_gb, INTERNET_EGRESS_TIERS)
                   + tiered_cost(arch.cdn_egress_gb, CDN_EGRESS_TIERS)),
        "cross_az": arch.cross_az_gb * PRICES["cross_az_gb"],
    }


def url_shortener() -> Architecture:
    """10B redirects/month (~3,800/s average); a few TB of link data."""
    redirects = 10e9
    return Architecture(
        "URL shortener",
        instances={"general_hr": 12, "memory_hr": 6},     # app tier + cache + 3-node DB
        block_gb=3 * 2_000,                               # 2 TB DB, 3 replicas
        internet_egress_gb=redirects * 500 / 1e9,         # ~500 B per 301 response
        cross_az_gb=redirects * (2 / 3) * 1_000 / 1e9,    # 2/3 of cache/DB calls cross an AZ
        note="egress is tiny: a redirect is ~500 bytes; compute dominates",
    )


def photo_sharing() -> Architecture:
    """10M DAU, each views ~100 photos/day at ~200 KB via a CDN; 500 TB of originals."""
    views = 10e6 * 100 * 30
    return Architecture(
        "Photo sharing",
        instances={"general_hr": 40, "memory_hr": 10},
        block_gb=3 * 5_000,
        object_gb=500_000,
        object_gets=views * 0.05,                         # 5% CDN miss goes to origin
        object_puts=10e6 * 2 * 30 * 3,                    # 2 uploads/user/day, 3 sizes each
        cdn_egress_gb=views * 200e3 / 1e9,
        cdn_requests=views,
        cross_az_gb=50_000,
        note="CDN egress dominates; per-request CDN fees are second",
    )


def event_pipeline() -> Architecture:
    """A Kafka-like log: 200 MB/s ingest, replication factor 3 over 3 AZs, 2 consumer groups,
    7-day retention on block storage."""
    ingest_gb = 0.2 * 86_400 * 30                         # GB per month
    # producer->leader crosses an AZ 2/3 of the time; leader->2 followers always does;
    # each consumer group reads from the leader, crossing an AZ 2/3 of the time.
    cross = ingest_gb * (2 / 3 + 2 + 2 * (2 / 3))
    retained_gb = 0.2 * 86_400 * 7 * 3
    return Architecture(
        "Event pipeline",
        instances={"memory_hr": 24},
        block_gb=retained_gb,
        cross_az_gb=cross,
        note="cross-AZ replication and consumer traffic is the surprise line",
    )


SAMPLES = [url_shortener, photo_sharing, event_pipeline]


def build_vs_buy(build_eng_years: float, run_fte: float, build_infra_month: float,
                 buy_month: float, months: int, team: int = 3,
                 vendor_during_build: bool = False) -> tuple:
    """Cumulative cost curves. Building costs a team of `team` engineers until
    `build_eng_years` are spent, then `run_fte` engineers plus infra forever; buying costs a
    subscription from month 1. vendor_during_build: the product needs the capability now, so
    the build path ALSO pays the vendor until the build ships (the usual case, and a much later
    break-even). Returns (build_curve, buy_curve, break-even month or None)."""
    build_months = max(1, int(math.ceil(12 * build_eng_years / team)))
    eng_month = ENGINEER_YEAR / 12
    build, buy, b, s, breakeven = [], [], 0.0, 0.0, None
    for m in range(1, months + 1):
        if m <= build_months:
            b += team * eng_month + (buy_month if vendor_during_build else 0.0)
        else:
            b += run_fte * eng_month + build_infra_month
        s += buy_month
        build.append(b)
        buy.append(s)
        if breakeven is None and m > build_months and b <= s:
            breakeven = m
    return build, buy, breakeven


def fmt(x: float) -> str:
    return f"${x:,.0f}"


def main():
    print("Monthly cost of three sample architectures")
    print("(approximate 2024 us-east-1 list prices, illustrative; re-check current pricing)\n")
    header = f"{'architecture':15s} {'commitment':12s}" + "".join(f"{c:>11s}" for c in CATEGORIES)
    print(header + f"{'total':>11s}  top line")
    print("-" * (len(header) + 26))
    for make in SAMPLES:
        arch = make()
        for commitment in ("on_demand", "reserved_3y"):
            bill = monthly_bill(arch, commitment)
            total = sum(bill.values())
            top = max(bill, key=bill.get)
            print(f"{arch.name:15s} {commitment:12s}"
                  + "".join(f"{fmt(bill[c]):>11s}" for c in CATEGORIES)
                  + f"{fmt(total):>11s}  {top} {100 * bill[top] / total:.0f}%")
        print(f"{'':15s} note: {arch.note}")

    print("\nCommitment break-even utilization (commit if the slot is needed more than this):")
    for c in ("reserved_1y", "reserved_3y"):
        print(f"  {c}: {100 * commitment_breakeven(c):.0f}% of hours")

    pb = 1_000_000
    print(f"\nEgress for 1 PB/month: internet {fmt(tiered_cost(pb, INTERNET_EGRESS_TIERS))}, "
          f"CDN {fmt(tiered_cost(pb, CDN_EGRESS_TIERS))}, "
          f"a flat first-tier price would say {fmt(pb * 0.09)}")

    build, buy, be = build_vs_buy(build_eng_years=3, run_fte=1.5, build_infra_month=8_000,
                                  buy_month=45_000, months=60)
    print("\nBuild vs buy (3 engineer-years to build with a team of 3, then 1.5 FTE + $8k/mo "
          "infra, vs a $45k/mo vendor):")
    for m in (12, 24, 36, 48, 60):
        print(f"  month {m:2d}: build {fmt(build[m - 1]):>11s}   buy {fmt(buy[m - 1]):>11s}")
    print(f"  break-even month: {be}")
    _, _, be_v = build_vs_buy(build_eng_years=3, run_fte=1.5, build_infra_month=8_000,
                              buy_month=45_000, months=240, vendor_during_build=True)
    print(f"  ... if you also pay the vendor while building (12 months): break-even month {be_v}"
          f" ({be_v / 12:.1f} years)")


if __name__ == "__main__":
    main()
