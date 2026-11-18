"""
An estimation drill: random back-of-the-envelope problems with worked answers, and a grader
that accepts what an interviewer accepts (the right order of magnitude, with stated units).

What it builds:
  - SCENARIOS        six product shapes (feed, chat, photos, notifications, rides, URL shortener)
  - make_problem()   a seeded random instance (DAU, actions per user, sizes, peak factor ...)
  - solve()          the standard chain: DAU -> avg QPS -> peak QPS -> storage/year ->
                     bandwidth -> cache -> servers, every step one multiplication
  - grade()          ratio to the reference: within 2x "on target", within 10x "right order
                     of magnitude", else "off"
  - newsfeed()       the fixed numbers used by framework_visual.py and the README walkthrough

Key idea: estimates exist to make a decision ("does it fit on one box?", "is it read-heavy?",
"is egress the bill?"). Round aggressively (1 day ~ 10^5 s is 16% off; nobody cares), keep units,
and say what decision each number drives.

Run:
    python principal/estimation_drill.py              three problems, answers shown
    python principal/estimation_drill.py --seed 3 --quiz   type your answers, get graded
"""
from __future__ import annotations

import argparse
import math
import random
import sys

SECONDS_PER_DAY = 86_400

# DAU range, writes and reads per user per day (ranges), bytes stored per write, bytes served
# per read, peak/average factor, and what one server handles at the SLO.
SCENARIOS = {
    "social feed":   dict(dau=(50e6, 500e6), writes=(0.2, 2), reads=(5, 30), wbytes=1_000,
                          rbytes=20_000, peak=3, server_qps=2_000),
    "chat":          dict(dau=(20e6, 1e9), writes=(20, 80), reads=(20, 80), wbytes=200,
                          rbytes=200, peak=2.5, server_qps=5_000),
    "photo sharing": dict(dau=(10e6, 300e6), writes=(0.1, 1), reads=(30, 150),
                          wbytes=2_000_000, rbytes=200_000, peak=3, server_qps=1_000),
    "notifications": dict(dau=(50e6, 500e6), writes=(2, 10), reads=(1, 5), wbytes=500,
                          rbytes=500, peak=5, server_qps=5_000),
    "ride hailing":  dict(dau=(5e5, 5e6), writes=(2_000, 9_000), reads=(20, 100), wbytes=100,
                          rbytes=2_000, peak=3, server_qps=3_000, who="active drivers"),
    "url shortener": dict(dau=(10e6, 200e6), writes=(0.01, 0.2), reads=(1, 10), wbytes=500,
                          rbytes=500, peak=3, server_qps=10_000),
}


def make_problem(seed: int) -> dict:
    rng = random.Random(seed)
    name = rng.choice(sorted(SCENARIOS))
    s = SCENARIOS[name]
    lo, hi = s["dau"]
    dau = float(f"{math.exp(rng.uniform(math.log(lo), math.log(hi))):.1g}")
    writes = float(f"{rng.uniform(*s['writes']):.2g}")
    reads = float(f"{rng.uniform(*s['reads']):.2g}")
    return dict(scenario=name, who=s.get("who", "DAU"), dau=dau, writes_per_user=writes,
                reads_per_user=reads,
                write_bytes=s["wbytes"], read_bytes=s["rbytes"], peak_factor=s["peak"],
                replication=3, server_qps=s["server_qps"], target_util=0.6, hot_fraction=0.2)


def solve(p: dict) -> dict:
    """The estimation chain, one line per step."""
    w_day = p["dau"] * p["writes_per_user"]
    r_day = p["dau"] * p["reads_per_user"]
    write_qps = w_day / SECONDS_PER_DAY
    read_qps = r_day / SECONDS_PER_DAY
    peak_qps = (write_qps + read_qps) * p["peak_factor"]
    storage_tb_year = w_day * p["write_bytes"] * 365 * p["replication"] / 1e12
    egress_gbps = read_qps * p["read_bytes"] * 8 / 1e9
    cache_gb = r_day * p["read_bytes"] * p["hot_fraction"] / 1e9
    servers = math.ceil(peak_qps / (p["server_qps"] * p["target_util"]))
    return dict(write_qps=write_qps, read_qps=read_qps, peak_qps=peak_qps,
                storage_tb_year=storage_tb_year, egress_gbps=egress_gbps, cache_gb=cache_gb,
                servers=servers, read_write_ratio=read_qps / write_qps)


def grade(answer: float, reference: float) -> str:
    if answer <= 0 or reference <= 0:
        return "off"
    ratio = max(answer / reference, reference / answer)
    if ratio <= 2:
        return "on target"
    if ratio <= 10:
        return "right order of magnitude"
    return "off"


def newsfeed() -> dict:
    """Fixed numbers for the worked interview (a Twitter-like feed, 200M DAU)."""
    dau, posts_per_user, loads_per_user = 200e6, 0.5, 10
    avg_followers, peak = 200, 3
    posts_day = dau * posts_per_user
    loads_day = dau * loads_per_user
    post_qps = posts_day / SECONDS_PER_DAY
    load_qps = loads_day / SECONDS_PER_DAY
    fanout_qps = post_qps * avg_followers
    timeline_ids, id_bytes = 800, 8
    timeline_gb = dau * timeline_ids * id_bytes / 1e9
    post_tb_year = posts_day * 1_000 * 365 * 3 / 1e12
    return dict(dau=dau, posts_day=posts_day, loads_day=loads_day,
                post_qps=post_qps, post_qps_peak=post_qps * peak,
                load_qps=load_qps, load_qps_peak=load_qps * peak,
                fanout_qps=fanout_qps, fanout_qps_peak=fanout_qps * peak,
                timeline_gb=timeline_gb, timeline_gb_with_overhead=timeline_gb * 2,
                post_tb_year=post_tb_year, read_write=loads_day / posts_day,
                avg_followers=avg_followers)


def ratio(r: float) -> str:
    return f"{r:,.0f}" if r >= 10 else f"{r:.2g}"


def show(p: dict, ans: dict):
    print(f"  {p['scenario']}: {p['dau']:,.0f} {p['who']}, {p['writes_per_user']:g} writes and "
          f"{p['reads_per_user']:g} reads per user per day, {p['write_bytes']:,} B per write, "
          f"{p['read_bytes']:,} B per read, peak x{p['peak_factor']:g}")
    print(f"    writes {ans['write_qps']:>12,.0f}/s   reads {ans['read_qps']:>12,.0f}/s   "
          f"read:write {ratio(ans['read_write_ratio'])}:1")
    print(f"    peak   {ans['peak_qps']:>12,.0f}/s   storage {ans['storage_tb_year']:,.1f} TB/yr "
          f"(x3 replicas)   egress {ans['egress_gbps']:,.2f} Gbit/s")
    print(f"    cache (20% of a day's reads) {ans['cache_gb']:,.0f} GB   servers at 60% "
          f"{ans['servers']:,}")


def quiz(seed: int):
    p = make_problem(seed)
    ans = solve(p)
    print(f"  {p['scenario']}: {p['dau']:,.0f} {p['who']}, {p['writes_per_user']:g} writes and "
          f"{p['reads_per_user']:g} reads per user per day, {p['write_bytes']:,} B per write, "
          f"{p['read_bytes']:,} B per read, peak x{p['peak_factor']:g}, 3 replicas, "
          f"{p['server_qps']:,} QPS per server at 60%")
    for key, unit in (("peak_qps", "requests/s at peak"), ("storage_tb_year", "TB per year"),
                      ("egress_gbps", "Gbit/s of read egress"), ("servers", "servers")):
        raw = input(f"  your {unit}: ")
        try:
            val = float(raw.replace(",", ""))
        except ValueError:
            val = 0.0
        print(f"    reference {ans[key]:,.1f} -> {grade(val, ans[key])}")


def main(argv=None):
    ap = argparse.ArgumentParser(description="Back-of-the-envelope estimation drill")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--quiz", action="store_true")
    args = ap.parse_args(argv)
    if args.quiz and sys.stdin.isatty():
        quiz(args.seed)
        return
    print("Estimation drill (answers shown; use --quiz to be graded)\n")
    for seed in range(args.seed, args.seed + 3):
        p = make_problem(seed)
        show(p, solve(p))
        print()
    nf = newsfeed()
    print("News feed numbers used in the worked interview (200M DAU):")
    print(f"  posts {nf['post_qps']:,.0f}/s avg, {nf['post_qps_peak']:,.0f}/s peak; "
          f"feed loads {nf['load_qps']:,.0f}/s avg, {nf['load_qps_peak']:,.0f}/s peak")
    print(f"  fan-out on write {nf['fanout_qps']:,.0f} timeline inserts/s avg, "
          f"{nf['fanout_qps_peak']:,.0f}/s peak")
    print(f"  timeline cache {nf['timeline_gb']:,.0f} GB raw, "
          f"~{nf['timeline_gb_with_overhead']:,.0f} GB with overhead; "
          f"posts {nf['post_tb_year']:,.0f} TB/yr with 3 replicas")
    print(f"\n  rounding check: 1 day = 86,400 s; using 1e5 s is "
          f"{100 * (1e5 / SECONDS_PER_DAY - 1):.0f}% off - fine for every decision above")


if __name__ == "__main__":
    main()
