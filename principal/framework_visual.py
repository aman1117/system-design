"""
A step-by-step terminal walkthrough of the 45-minute framework on one problem: "Design a
news feed". Each phase shows the clock, what you say, what you draw, the probe you get, and
the signal you just earned (or lost).

Key idea: the framework is a clock, not a checklist. Each phase has a budget and an exit
condition ("we agreed on scope", "the numbers say read-heavy 20:1", "a post and a feed load
both work end to end"). When the exit condition is met you move on, out loud.

Run:
    python principal/framework_visual.py              press Enter between phases
    python principal/framework_visual.py --no-pause
"""
from __future__ import annotations

import sys

from estimation_drill import newsfeed
from mock_interview import schedule

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv
W = 84


def wait():
    if PAUSE:
        input("  [Enter] ")


def clock(start: int, stop: int, total: int = 45) -> str:
    width = 45
    a, b = round(start / total * width), round(stop / total * width)
    return "[" + "=" * a + "#" * (b - a) + " " * (width - b) + f"] {start:2d}-{stop:2d} min"


def box(title: str, lines: list):
    print("┌" + "─" * (W - 2) + "┐")
    print("│ " + title.ljust(W - 4) + " │")
    print("├" + "─" * (W - 2) + "┤")
    for line in lines:
        print("│ " + line.ljust(W - 4) + " │")
    print("└" + "─" * (W - 2) + "┘")


def phase_lines(nf: dict) -> dict:
    return {
        "Clarify & scope": (
            ["SAY  Users follow others; the feed shows their posts, newest-ranked first.",
             "     In scope: post, follow, load feed, pagination. Out: ads, DMs, search.",
             "     Scale? 200M DAU, avg 200 followees. Latency? feed p99 < 200 ms.",
             "     Freshness? a post appears in followers' feeds within ~5 s is fine.",
             "DRAW (nothing yet - a short list of requirements on the board)",
             "PROBE 'What would you cut?' -> ranking ML: chronological + simple score first.",
             "SIGNAL scope: you made the problem smaller *on purpose* and said why."]),
        "Estimate & SLOs": (
            [f"SAY  Posts: 200M x 0.5/day = {nf['posts_day'] / 1e6:.0f}M/day = "
             f"{nf['post_qps']:,.0f}/s avg, ~{nf['post_qps_peak']:,.0f}/s peak (x3).",
             f"     Feed loads: 200M x 10 = {nf['loads_day'] / 1e9:.0f}B/day = "
             f"{nf['load_qps']:,.0f}/s avg, ~{nf['load_qps_peak']:,.0f}/s peak.",
             f"     Read:write = {nf['read_write']:.0f}:1. Fan-out on write = "
             f"{nf['post_qps']:,.0f} x {nf['avg_followers']} = {nf['fanout_qps']:,.0f}/s.",
             f"     Timelines: 200M x 800 ids x 8 B = {nf['timeline_gb']:,.0f} GB "
             f"(~{nf['timeline_gb_with_overhead']:,.0f} GB in a cache).",
             "DECISION reads dominate and fit in RAM across ~40-60 cache nodes:",
             "     precompute feeds (fan-out on write) is affordable - except celebrities.",
             "SIGNAL every number drove a decision; none were decoration."]),
        "API & data model": (
            ["SAY  POST /posts {text, media_ids, idempotency_key} -> post_id",
             "     GET  /feed?cursor=..&limit=50  -> [post], next_cursor",
             "     POST /follow {followee_id}",
             "DATA posts(post_id PK, author_id, created_at, body)   partition: post_id",
             "     follows(follower_id, followee_id)   two tables, both directions",
             "     timeline cache: user_id -> [post_id ...] (bounded list, newest 800)",
             "PROBE 'How does the client retry POST /posts?' -> idempotency key, dedup 24h.",
             "SIGNAL access patterns first, then keys; cursor not offset pagination."]),
        "High-level design": (
            ["DRAW",
             "  client ─> LB ─> post svc ─> posts DB ──┐",
             "                      │                  └─> CDC/queue ─> fan-out workers",
             "                      │                                       │",
             "  client ─> LB ─> feed svc <── timeline cache <───────────────┘",
             "                      └──> post cache / posts DB (hydrate ids -> posts)",
             "SAY  Walk a post: write DB, emit event, workers push id into followers' lists.",
             "     Walk a load: read id list, hydrate 50 posts from the post cache, rank.",
             "SIGNAL a design that works end to end before any optimization."]),
        "Deep dives": (
            ["1 FAN-OUT: push for normal users; PULL for accounts with > ~10k followers,",
             "  merged at read time. One celebrity post x 50M followers = 50M inserts:",
             f"  {50e6 / nf['fanout_qps_peak']:.0f} s of the whole fleet's peak fan-out budget.",
             "2 HOT KEYS: a celebrity's post is read by millions -> replicate the post",
             "  object in the cache (or a small in-process cache) instead of one shard.",
             "3 FAILURE: fan-out lag is the SLI. If the queue backs up, feeds go stale,",
             "  not down; shed fan-out to inactive users first (they won't notice).",
             "TRADE-OFF push gives ~5 ms reads at the cost of write amplification x200;",
             "  we accept because reads are 20x writes; revisit if avg followers > 1k.",
             "SIGNAL you chose the hard part yourself and quantified both sides."]),
        "Wrap-up: failures & evolution": (
            ["SAY  Top risk: the fan-out queue during a viral event -> alert on lag p99.",
             "     SLOs: feed load p99 < 200 ms, 99.9%; post visible to followers < 5 s.",
             "     Cost: the cache fleet and fan-out workers dominate; skip inactive users",
             "     (no feed built for someone who hasn't logged in for 30 days).",
             "     At 10x: shard the fan-out by follower id; ranking as a separate service.",
             "SIGNAL you ended with operations, cost and evolution - unprompted."]),
    }


def main():
    nf = newsfeed()
    lines = phase_lines(nf)
    print("The 45-minute framework, phase by phase: Design a news feed\n")
    for name, start, stop in schedule(45):
        print(clock(start, stop))
        box(name, lines[name])
        print()
        wait()
    print("Budget check: 5 + 4 + 6 + 10 + 15 + 5 = 45 minutes; one third is deep dives.")


if __name__ == "__main__":
    main()
