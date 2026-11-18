"""
Distributed tracing from scratch: spans, W3C traceparent propagation, critical path, sampling.

One user request touches many services. Logs on each service tell you what happened *there*;
a trace stitches the pieces together: every unit of work is a **span** (service, operation,
start, end, error) carrying the same **trace id** and its **parent's span id**. The ids
travel between services in a header; the W3C standard header is

    traceparent: 00-<32 hex trace id>-<16 hex parent span id>-<2 hex flags>   (01 = sampled)

  format_traceparent / parse_traceparent   the header, with the validation rules of the spec
  CallNode / instantiate()                 a call graph template -> one concrete request plan
                                           (stages run in sequence, calls inside a stage run
                                           in parallel)
  execute()                                runs a plan in simulated time; each "service"
                                           parses the incoming header, opens a span, calls
                                           downstream with a new header, closes the span
  critical_path(spans)                     from span timestamps ONLY: walk back from the end
                                           of the root picking the last-finishing child
  longest_path_bruteforce(plan)            enumerate every path through the plan: the reference
  head_sample / tail_sample / independent_sample   which traces you keep, and what it costs

Key idea: the critical path is the chain of work that determined the end-to-end latency.
Speeding up anything off it changes nothing; the critical path is where you optimize.

Run:
    python observability/tracing.py
"""
from __future__ import annotations

import itertools
import math
import random
import re
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Sequence, Set, Tuple

TRACEPARENT_RE = re.compile(r"^([0-9a-f]{2})-([0-9a-f]{32})-([0-9a-f]{16})-([0-9a-f]{2})$")


@dataclass
class SpanContext:
    trace_id: int
    span_id: int
    sampled: bool = True


def format_traceparent(ctx: SpanContext) -> str:
    return f"00-{ctx.trace_id:032x}-{ctx.span_id:016x}-{'01' if ctx.sampled else '00'}"


def parse_traceparent(header: str) -> Optional[SpanContext]:
    """Return the context, or None if the header is invalid (then start a new trace).
    Rules from the W3C Trace Context spec: lowercase hex, version ff is invalid, all-zero
    trace id or parent id is invalid."""
    m = TRACEPARENT_RE.match(header.strip())
    if not m:
        return None
    version, trace_hex, span_hex, flags = m.groups()
    if version == "ff" or int(trace_hex, 16) == 0 or int(span_hex, 16) == 0:
        return None
    return SpanContext(int(trace_hex, 16), int(span_hex, 16), bool(int(flags, 16) & 1))


@dataclass
class Span:
    trace_id: int
    span_id: int
    parent_id: Optional[int]
    service: str
    name: str
    start: float
    end: float = 0.0
    error: bool = False
    node: int = -1          # which plan node produced it (for the brute-force comparison)

    @property
    def duration(self) -> float:
        return self.end - self.start


# --------------------------------------------------------------------------------------
# The call graph and its execution in simulated time
# --------------------------------------------------------------------------------------

@dataclass
class CallNode:
    """Template: `before` ms of own work, then each stage (calls in parallel), then `after`."""
    service: str
    op: str
    before: float
    after: float = 0.5
    stages: List[List["CallNode"]] = field(default_factory=list)
    err_prob: float = 0.0
    sigma: float = 0.4          # lognormal spread of the durations
    slow_prob: float = 0.0      # chance of a 10x slow call (GC pause, cold cache)


@dataclass
class PlanNode:
    """One concrete call: durations already drawn, so execution is deterministic."""
    uid: int
    service: str
    op: str
    before: float
    after: float
    net: float                  # round-trip network time of the call into this node
    error: bool
    stages: List[List["PlanNode"]]


def instantiate(t: CallNode, rng: random.Random, counter=None) -> PlanNode:
    counter = counter if counter is not None else itertools.count()

    def draw(mean: float) -> float:
        x = mean * math.exp(rng.gauss(0, t.sigma) - t.sigma ** 2 / 2)
        return x * 10 if rng.random() < t.slow_prob else x

    uid = next(counter)
    stages = [[instantiate(c, rng, counter) for c in stage] for stage in t.stages]
    return PlanNode(uid, t.service, t.op, draw(t.before), draw(t.after),
                    0.4 * math.exp(rng.gauss(0, 0.3)), rng.random() < t.err_prob, stages)


class Tracer:
    """Collects finished spans; `ids` makes trace and span ids deterministic."""

    def __init__(self, seed: int = 0, keep_log: bool = False):
        self.ids = random.Random(seed)
        self.spans: List[Span] = []
        self.keep_log = keep_log
        self.log: List[Tuple[float, str]] = []    # (time, event) for the visual

    def new_id(self, bits: int) -> int:
        return self.ids.getrandbits(bits) or 1


def id_sampled(trace_id: int, p: float) -> bool:
    """Consistent sampling decision from the trace id alone, so every service agrees.
    Uses the rightmost 56 bits (the random part in W3C Trace Context Level 2) as an integer
    compared with p * 2**56: no float rounding, so p = 1.0 keeps every trace."""
    return (trace_id & ((1 << 56) - 1)) < p * 2 ** 56


def execute(plan: PlanNode, start: float, header: Optional[str], tracer: Tracer,
            sample_rate: float = 1.0, client_spans: bool = True) -> Tuple[float, bool]:
    """Serve one call sent at `start`: returns (time the caller gets the response, error).
    The only thing crossing the 'network' between caller and callee is the traceparent.

    The span is timed from the caller's side (send -> response received, an OpenTelemetry
    CLIENT span), so it includes both network legs. client_spans=False times only the
    server's own work (a SERVER span): then the return leg is invisible, and the critical
    path can pick the wrong branch (an exercise in the README)."""
    ctx = parse_traceparent(header) if header else None
    root = ctx is None
    if root:                                           # we are the root: start a trace
        trace_id = tracer.new_id(128)
        sampled = id_sampled(trace_id, sample_rate)        # head decision, from the id
        ctx = SpanContext(trace_id, 0, sampled)
    leg = 0.0 if root else plan.net / 2
    span = Span(ctx.trace_id, tracer.new_id(64), ctx.span_id or None, plan.service, plan.op,
                start if client_spans else start + leg, node=plan.uid)
    if tracer.keep_log:
        tracer.log.append((start, f"open  {plan.service}.{plan.op} "
                                  f"traceparent={header or '(none: new trace)'}"))
    t = start + leg + plan.before
    error = plan.error
    out_header = format_traceparent(SpanContext(ctx.trace_id, span.span_id, ctx.sampled))
    for stage in plan.stages:
        ends = []
        for child in stage:
            end, child_err = execute(child, t, out_header, tracer, sample_rate, client_spans)
            ends.append(end)
            error = error or child_err
        t = max(ends)
    t += plan.after
    span.end, span.error = (t + leg if client_spans else t), error
    if tracer.keep_log:
        tracer.log.append((t + leg, f"close {plan.service}.{plan.op} ({span.duration:.1f} ms)"
                                    + (" ERROR" if error else "")))
    tracer.spans.append(span)
    return t + leg, error


# --------------------------------------------------------------------------------------
# Critical path: from timestamps, and by brute force from the plan
# --------------------------------------------------------------------------------------

def critical_path(spans: Sequence[Span]) -> List[Tuple[Span, float, float]]:
    """Segments (span, from, to) whose lengths add up to the root's duration. Each segment
    is time when that span was the reason the request was not finished yet. Uses timestamps
    only: walk back from each span's end, descending into the child that ended last before the
    cursor. README section 9. Graded by observability_check.py section 5: "critical path length
    == brute-force longest path == root duration" and "critical path spans == ..."."""
    by_parent: Dict[Optional[int], List[Span]] = {}
    for s in spans:
        by_parent.setdefault(s.parent_id, []).append(s)
    root = by_parent[None][0]
    segments: List[Tuple[Span, float, float]] = []

    def walk(span: Span) -> None:
        cursor = span.end
        kids = sorted(by_parent.get(span.span_id, []), key=lambda c: c.end, reverse=True)
        for child in kids:
            if child.end > cursor:          # overlaps a child already on the path: parallel
                continue
            segments.append((span, child.end, cursor))
            walk(child)
            cursor = child.start
        segments.append((span, span.start, cursor))

    walk(root)
    return [seg for seg in segments if seg[2] - seg[1] > 1e-12]


def critical_path_nodes(spans: Sequence[Span]) -> Set[int]:
    return {s.node for s, _, _ in critical_path(spans)}


def longest_path_bruteforce(plan: PlanNode) -> Tuple[float, Set[int]]:
    """Enumerate every combination of 'which call in each parallel stage do I follow' and
    return the longest total time and the plan nodes on it."""
    def paths(node: PlanNode) -> List[Tuple[float, Tuple[int, ...]]]:
        per_stage = []
        for stage in node.stages:
            options = []
            for child in stage:
                for length, nodes in paths(child):
                    options.append((child.net + length, nodes))
            per_stage.append(options)
        out = []
        for combo in itertools.product(*per_stage):
            length = node.before + node.after + sum(c[0] for c in combo)
            nodes = (node.uid,) + tuple(n for c in combo for n in c[1])
            out.append((length, nodes))
        return out

    best = max(paths(plan), key=lambda p: p[0])
    return best[0], set(best[1])


def random_call_tree(rng: random.Random, depth: int = 3, max_stages: int = 2,
                     max_fanout: int = 3) -> CallNode:
    names = itertools.count()

    def build(d: int) -> CallNode:
        stages = []
        if d < depth:
            for _ in range(rng.randint(0, max_stages)):
                stages.append([build(d + 1) for _ in range(rng.randint(1, max_fanout))])
        return CallNode(f"svc{next(names)}", "op", rng.uniform(0.5, 10), rng.uniform(0, 3),
                        stages, sigma=0.6)
    return build(0)


# --------------------------------------------------------------------------------------
# A shop checkout, and sampling policies
# --------------------------------------------------------------------------------------

def checkout_service() -> CallNode:
    """frontend -> auth, then {catalog -> db, cart -> cache, db, recommendations} in
    parallel, then pricing -> db. 10 spans per request; ~2-3% of requests fail somewhere."""
    db = lambda name, ms: CallNode("postgres", name, ms, 0.1, err_prob=0.002, slow_prob=0.01)
    return CallNode("frontend", "GET /checkout", 2.0, 1.0, [
        [CallNode("auth", "verify_token", 3.0, 0.2, err_prob=0.001)],
        [CallNode("catalog", "get_items", 2.0, 0.5, [[db("select_items", 8.0)]]),
         CallNode("cart", "get_cart", 1.0, 0.5, [
             [CallNode("redis", "GET cart", 0.6, 0.05, err_prob=0.001)],
             [db("select_cart", 5.0)]]),
         CallNode("recommendations", "for_user", 25.0, 1.0, err_prob=0.005, sigma=0.7,
                  slow_prob=0.02)],
        [CallNode("pricing", "quote", 4.0, 0.5, [[db("select_prices", 5.0)]],
                  err_prob=0.002)],
    ])


def simulate_traces(n: int, seed: int = 0, sample_rate: float = 1.0
                    ) -> Tuple[List[List[Span]], List[PlanNode]]:
    rng = random.Random(seed)
    template = checkout_service()
    tracer = Tracer(seed + 1)
    traces, plans = [], []
    t = 0.0
    for _ in range(n):
        plan = instantiate(template, rng)
        before = len(tracer.spans)
        execute(plan, t, None, tracer, sample_rate)
        traces.append(tracer.spans[before:])
        plans.append(plan)
        t += 10.0
    return traces, plans


def root_of(trace: Sequence[Span]) -> Span:
    return next(s for s in trace if s.parent_id is None)


def head_sample(traces: Sequence[Sequence[Span]], p: float) -> List[Sequence[Span]]:
    """Decision made once at the root from the trace id, propagated in the sampled flag,
    so every service agrees: complete traces, chosen blind to how the request will end."""
    return [tr for tr in traces if id_sampled(tr[0].trace_id, p)]


def tail_sample(traces: Sequence[Sequence[Span]], p: float, slow_ms: float
                ) -> List[Sequence[Span]]:
    """Decision made by a collector after the whole trace arrived: keep every error and
    every slow trace, plus a fraction p of the rest (by trace id, so it is reproducible)."""
    kept = []
    for tr in traces:
        root = root_of(tr)
        if any(s.error for s in tr) or root.duration > slow_ms \
                or id_sampled(root.trace_id, p):
            kept.append(tr)
    return kept


def independent_sample(traces: Sequence[Sequence[Span]], p: float, seed: int = 0
                       ) -> Tuple[int, int]:
    """Negative control: every service flips its own coin (no propagated decision).
    Returns (traces with at least one span kept, traces kept complete)."""
    rng = random.Random(seed)
    any_kept = complete = 0
    for tr in traces:
        flags = [rng.random() < p for _ in tr]
        any_kept += any(flags)
        complete += all(flags)
    return any_kept, complete


def _demo() -> None:
    traces, plans = simulate_traces(1, seed=4)
    spans = sorted(traces[0], key=lambda s: s.start)
    root = root_of(spans)
    print(f"One checkout request: {len(spans)} spans, {root.duration:.1f} ms end to end")
    on_path = critical_path_nodes(spans)
    for s in spans:
        mark = "*" if s.node in on_path else " "
        print(f"  {mark} {s.service + '.' + s.name:32s} {s.start:7.2f} -> {s.end:7.2f} ms")
    length, nodes = longest_path_bruteforce(plans[0])
    seg_total = sum(b - a for _, a, b in critical_path(spans))
    print(f"  critical path (*) from timestamps: {seg_total:.2f} ms; brute force over "
          f"the plan: {length:.2f} ms; same spans: {nodes == on_path}")

    n = 20_000
    traces, _ = simulate_traces(n, seed=1)
    errors = [tr for tr in traces if any(s.error for s in tr)]
    durations = sorted(root_of(tr).duration for tr in traces)
    slow = durations[int(0.99 * n)]
    print(f"\n{n:,} traces, {len(errors)} with an error ({len(errors) / n:.2%}), "
          f"p99 latency {slow:.1f} ms")
    for p in (0.01, 0.1):
        head = head_sample(traces, p)
        tail = tail_sample(traces, p, slow)
        he = sum(1 for tr in head if any(s.error for s in tr))
        te = sum(1 for tr in tail if any(s.error for s in tr))
        print(f"  p={p:<5} head keeps {len(head) / n:6.2%} of traces, {he / len(errors):6.1%}"
              f" of errors | tail keeps {len(tail) / n:6.2%}, {te / len(errors):6.1%} of errors")
    any_kept, complete = independent_sample(traces, 0.5)
    print(f"  independent 50% coin per service: {any_kept / n:.1%} of traces have some span, "
          f"{complete / n:.2%} are complete (0.5^10 = {0.5 ** 10:.2%})")


if __name__ == "__main__":
    _demo()
