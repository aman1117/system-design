"""
Step-by-step terminal walkthrough of one distributed trace.

  1. the call graph of a checkout request (10 calls, 4 parallel)
  2. the request executing in simulated time: every span opening and closing, with the
     W3C traceparent header that each service received from its caller
  3. the finished trace as a Gantt chart, the critical path drawn in solid blocks
  4. the critical path as a table of segments (who was the bottleneck, when, for how long)
  5. "what if": make one on-path and one off-path call 2x faster and re-run the same request

Run:
    python observability/trace_visual.py            (press Enter between steps)
    python observability/trace_visual.py --no-pause
"""
from __future__ import annotations

import copy
import random
import sys

from tracing import (Tracer, checkout_service, critical_path, critical_path_nodes, execute,
                     instantiate, root_of)

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv
WIDTH = 64


def pause() -> None:
    if PAUSE:
        input("  [Enter] ")


def header(title: str) -> None:
    print("\n" + "=" * 78 + f"\n{title}\n" + "=" * 78)


def show_topology() -> None:
    header("1. The call graph of GET /checkout (stages run in sequence, calls in a stage "
           "in parallel)")
    print("""
   frontend ──1──> auth.verify_token
            ──2──> catalog.get_items ──> postgres.select_items
                   cart.get_cart     ──> redis.GET cart, then postgres.select_cart
                   recommendations.for_user
            ──3──> pricing.quote     ──> postgres.select_prices
""")


def run(plan, seed: int = 11):
    tracer = Tracer(seed, keep_log=True)
    execute(plan, 0.0, None, tracer)
    return tracer


def show_execution(tracer: Tracer) -> None:
    header("2. Executing: spans open and close; the header is all that crosses the network")
    for t, event in sorted(tracer.log, key=lambda e: e[0]):
        line = f"  t={t:6.2f} ms  {event}"
        print(line if len(line) <= 140 else line[:137] + "...")
    tid = root_of(tracer.spans).trace_id
    print(f"\n  every span carries trace id {tid:032x};")
    print("  each child's parent id is the span id of the caller (the 3rd field of its header).")


def gantt(spans, on_path_nodes) -> None:
    root = root_of(spans)
    scale = WIDTH / root.duration
    segs = critical_path(spans)
    print(f"  {'span':30s} 0 ms{' ' * (WIDTH - 10)}{root.duration:5.1f} ms")
    for s in sorted(spans, key=lambda x: (x.start, -x.end)):
        row = [" "] * WIDTH
        a, b = int(s.start * scale), max(int(s.start * scale) + 1, int(s.end * scale))
        for i in range(a, min(b, WIDTH)):
            row[i] = "░"
        for span, lo, hi in segs:
            if span is s:
                for i in range(int(lo * scale), min(int(hi * scale) + 1, WIDTH)):
                    if a <= i < b:
                        row[i] = "█"
        mark = "*" if s.node in on_path_nodes else " "
        print(f" {mark}{s.service + '.' + s.name:30s}|{''.join(row)}|")
    print("  █ = on the critical path (this span was what the request waited for), "
          "░ = off it")


def show_gantt(tracer: Tracer) -> None:
    header("3. The trace as a Gantt chart")
    gantt(tracer.spans, critical_path_nodes(tracer.spans))


def show_segments(tracer: Tracer) -> None:
    header("4. Critical path segments, walking back from the end of the root span")
    segs = sorted(critical_path(tracer.spans), key=lambda x: x[1])
    total = root_of(tracer.spans).duration
    by_span = {}
    for span, lo, hi in segs:
        print(f"  {lo:6.2f} -> {hi:6.2f} ms  {hi - lo:6.2f} ms  {span.service}.{span.name}")
        by_span[span.service + "." + span.name] = by_span.get(span.service + "." + span.name,
                                                              0) + hi - lo
    print(f"  sum of segments = {sum(hi - lo for _, lo, hi in segs):.2f} ms = root duration "
          f"{total:.2f} ms")
    top = sorted(by_span.items(), key=lambda kv: -kv[1])[:3]
    print("  biggest contributors: " + ", ".join(f"{k} {v / total:.0%}" for k, v in top))


def find(plan, service):
    if plan.service == service:
        return plan
    for stage in plan.stages:
        for child in stage:
            hit = find(child, service)
            if hit is not None:
                return hit
    return None


def show_what_if(plan, base: float) -> None:
    header("5. What if: make one call 2x faster and replay the very same request")
    for service in ("recommendations", "catalog"):
        p = copy.deepcopy(plan)
        node = find(p, service)
        node.before /= 2
        tr = Tracer(11)
        execute(p, 0.0, None, tr)
        new = root_of(tr.spans).duration
        print(f"  {service:16s} own work {node.before * 2:5.1f} -> {node.before:5.1f} ms: "
              f"end to end {base:5.1f} -> {new:5.1f} ms ({(new - base) / base:+.0%})")
    print("  Only work on the critical path moves the end-to-end latency. Optimizing the\n"
          "  catalog call is wasted effort for this request (until it becomes the longest\n"
          "  branch). Aggregated over many traces, this is how you pick what to speed up.")


def main() -> None:
    plan = instantiate(checkout_service(), random.Random(4))
    show_topology()
    pause()
    tracer = run(plan)
    show_execution(tracer)
    pause()
    show_gantt(tracer)
    pause()
    show_segments(tracer)
    pause()
    show_what_if(plan, root_of(tracer.spans).duration)


if __name__ == "__main__":
    main()
