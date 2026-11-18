"""
Step-by-step terminal walkthrough of rate limiting, request by request.

  Step 1  a token bucket (5 tokens, refills 5/s) absorbs a burst, runs dry, then refills
  Step 2  GCRA on the same trace: one timestamp (TAT) instead of (tokens, last) - same decisions
  Step 3  the window-boundary attack: fixed window vs sliding window counter vs sliding log,
          with the counter's weighted estimate prev * (1 - f) + curr shown for every request

The key idea: watch the state each algorithm keeps and the exact arithmetic of every decision.

Run:
    python reliability/limiter_visual.py            (press Enter between steps)
    python reliability/limiter_visual.py --no-pause
"""
from __future__ import annotations

import sys

from rate_limiters import GCRA, FixedWindow, SlidingLog, SlidingWindowCounter, TokenBucket

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv


def pause():
    if PAUSE:
        input("  [Enter] ")


def bar(value, size, width=10):
    filled = int(round(width * value / size))
    return "[" + "#" * filled + "." * (width - filled) + "]"


def box(title):
    line = "─" * (len(title) + 2)
    print(f"\n┌{line}┐\n│ {title} │\n└{line}┘")


BURST_TRACE = [0.00, 0.01, 0.02, 0.03, 0.04, 0.05, 0.06, 0.07, 0.30, 0.45, 0.50, 1.20, 1.21,
               1.22, 1.23, 1.24, 1.25]


def step_token_bucket():
    box("Step 1. Token bucket: rate 5 tokens/s, burst 5")
    print("  tokens(t) = min(burst, tokens + (t - last) * rate); allow if tokens >= 1, then -1\n")
    tb = TokenBucket(5, 5)
    print(f"  {'t (s)':>6}  {'refill':>7}  {'tokens before':<22}{'decision':<10}tokens after")
    for t in BURST_TRACE:
        before = tb.tokens if tb.last is None else min(tb.burst, tb.tokens + (t - tb.last) * 5)
        refill = 0.0 if tb.last is None else before - tb.tokens
        ok = tb.allow(t)
        print(f"  {t:>6.2f}  {refill:>+7.2f}  {bar(before, 5)} {before:>5.2f}     "
              f"{'ALLOW' if ok else 'reject':<10}{tb.tokens:.2f}")
    print("\n  The first 5 requests drain the bucket; the 6th..8th arrive 10 ms apart and only")
    print("  0.05 tokens drip in between, so they are rejected. 0.70 s of quiet refills 3.5")
    print("  tokens - but never more than 5: the burst size caps how much quiet time you bank.")
    pause()


def step_gcra():
    box("Step 2. GCRA: the same policy with one stored number")
    print("  interval T = 1/rate = 0.2 s, limit = burst * T = 1.0 s")
    print("  new_tat = max(tat, t) + T; allow if new_tat - t <= limit, then tat = new_tat\n")
    g, tb = GCRA(5, 5), TokenBucket(5, 5)
    print(f"  {'t (s)':>6}  {'tat before':>10}  {'new_tat - t':>11}  {'decision':<9}"
          f"{'token bucket':<13}")
    for t in BURST_TRACE:
        tat = t if g.tat is None else max(g.tat, t)
        ahead = tat + g.interval - t
        before = "-" if g.tat is None else f"{g.tat:.2f}"
        ok = g.allow(t)
        same = "same" if ok == tb.allow(t) else "DIFFERENT"
        print(f"  {t:>6.2f}  {before:>10}  {ahead:>11.2f}  {'ALLOW' if ok else 'reject':<9}{same}")
    print("\n  tat - t = how far in the future the bucket will be full again = (burst - tokens)*T.")
    print("  One timestamp per key is why GCRA is the favourite of Redis-based limiters: a single")
    print("  GET + compare + SET (atomic in a Lua script), 8 bytes of state.")
    pause()


def step_windows():
    box("Step 3. Window boundary attack: limit 5 per 1-s window")
    trace = [0.95, 0.96, 0.97, 0.98, 0.99, 1.00, 1.01, 1.02, 1.03, 1.04, 1.50, 1.80, 1.95, 2.10]
    fw, swc, log = FixedWindow(5, 1.0), SlidingWindowCounter(5, 1.0), SlidingLog(5, 1.0)
    print("  sliding counter estimate = prev * (1 - f) + curr, f = fraction of window elapsed\n")
    print(f"  {'t (s)':>6}  {'fixed window':<14}{'prev':>5}{'curr':>5}{'f':>6}{'estimate':>9}"
          f"  {'sliding counter':<16}{'sliding log (exact)':<20}")
    totals = [0, 0, 0]
    for t in trace:
        a = fw.allow(t)
        est = swc.estimate(t)
        prev, curr, f = swc.prev, swc.curr, t - int(t)
        b = swc.allow(t)
        c = log.allow(t)
        for i, ok in enumerate((a, b, c)):
            totals[i] += ok
        print(f"  {t:>6.2f}  {'ALLOW' if a else 'reject':<14}{prev:>5}{curr:>5}{f:>6.2f}{est:>9.2f}"
              f"  {'ALLOW' if b else 'reject':<16}{'ALLOW' if c else 'reject':<20}")
    print(f"\n  admitted: fixed window {totals[0]}, sliding counter {totals[1]}, sliding log"
          f" {totals[2]}")
    print("  The fixed window let 10 requests through in 90 ms (2x the limit) because its counter")
    print("  reset at t=1.00. The sliding counter remembers the previous window, weighted by how")
    print("  much of it still overlaps the last second, and blocks the second half of the burst.")
    print("  But look at t=1.50 and t=1.80: the counter assumes the 5 earlier requests were spread")
    print("  evenly over [0, 1), while they all sat in [0.95, 1.00), still inside the last second.")
    print("  It admits 2 requests the exact sliding log rejects: 7 in (0.80, 1.80], not 5.")
    print("  Cost of exactness: the log stores every timestamp; the counter stores two integers.")
    pause()


def main():
    step_token_bucket()
    step_gcra()
    step_windows()
    print("\nDone. Next: python reliability/reliability_check.py")


if __name__ == "__main__":
    main()
