"""
Metastable failure from scratch: a discrete-event simulation of a service whose overload outlives
its trigger, and of the mitigations that let it recover.

The setup (Bronson et al., "Metastable Failures in Distributed Systems", HotOS 2021):
  - clients send new calls at `rate` req/s (Poisson); each attempt has a `timeout`; when it fires
    the client gives up on that attempt and retries immediately, up to `max_attempts` attempts;
  - one server works through a FIFO queue at `capacity` req/s (exponential service times) and
    does NOT know that a client has given up, so it keeps serving dead requests;
  - a trigger temporarily cuts capacity (a deploy, a GC storm, a noisy neighbour, a cache flush).

The key idea: before the trigger the system is stable at 70% utilisation. During the trigger the
queue grows until queueing delay > timeout. From then on every attempt times out, every timeout
becomes a retry, so the server sees up to `max_attempts` x the offered load, the queue keeps
growing and the server spends 100% of its time on requests nobody is waiting for. Removing the
trigger does not help: the retries are the sustaining effect. That is a metastable failure.

Mitigations compared (`mitigation=`):
  "none"         the vulnerable system above
  "no_retries"   control: same trigger, clients never retry -> recovers by itself
  "budget"       clients retry only within a 10% retry budget (resilience.RetryBudget)
  "shed"         the server drops requests whose deadline has passed before working on them, and
                 rejects new ones at the door when the estimated queueing delay (queue length /
                 capacity) exceeds `max_queue_delay` (half the client timeout)
  "lifo"         adaptive LIFO: under overload serve the newest request first (fresh ones succeed)

`goodput_curve` runs the same server without a trigger at increasing offered load: the
congestion-collapse curve.

Run:
    python reliability/metastable.py
"""
from __future__ import annotations

import heapq
import random
from collections import deque

from resilience import Deadline, RetryBudget

MITIGATIONS = ["none", "no_retries", "budget", "shed", "lifo"]


def simulate(mitigation="none", duration=120.0, rate=70.0, capacity=100.0, timeout=1.0,
             max_attempts=4, trigger=(20.0, 30.0), trigger_factor=0.4, shed_cost=0.05,
             budget_ratio=0.1, max_queue_delay=0.5, seed=0):
    """Returns per-second series: offered (new calls), arrivals (all attempts reaching the
    server), goodput (replies within the client deadline), wasted (server seconds spent on
    requests the client had given up on), queue (length at the end of each second)."""
    rng = random.Random(seed)
    n = int(duration)
    series = {k: [0.0] * n for k in ("offered", "arrivals", "goodput", "wasted", "queue")}
    retries_on = mitigation != "no_retries"
    budget = RetryBudget(budget_ratio) if mitigation == "budget" else None
    events, seq = [], [0]
    queue = deque()
    busy = [False]
    deadline, call_of, attempt_of = {}, {}, {}
    call_done = {}

    def push(t, kind, payload):
        seq[0] += 1
        heapq.heappush(events, (t, seq[0], kind, payload))

    def cap_at(t):
        return capacity * (trigger_factor if trigger and trigger[0] <= t < trigger[1] else 1.0)

    def send(t, call, attempt):
        rid = seq[0] + 1
        push(t, "arrive", rid)
        deadline[rid], call_of[rid], attempt_of[rid] = Deadline(t + timeout), call, attempt
        push(t + timeout, "timeout", rid)

    def retry(t, rid):
        call, attempt = call_of[rid], attempt_of[rid]
        if call_done[call] or not retries_on or attempt + 1 >= max_attempts:
            return
        if budget is not None and not budget.can_retry():
            return
        send(t + rng.uniform(0, 0.01), call, attempt + 1)

    def start_next(t):
        while queue:
            rid = queue.pop() if mitigation == "lifo" and len(queue) > capacity * 0.1 \
                else queue.popleft()
            service = rng.expovariate(cap_at(t))
            if mitigation == "shed" and deadline[rid].expired(t):
                t += service * shed_cost
                if int(t) < n:
                    series["wasted"][int(t)] += service * shed_cost
                continue
            busy[0] = True
            push(t + service, "done", (rid, service))
            return
        busy[0] = False

    t, call = 0.0, 0
    while True:
        t += rng.expovariate(rate)
        if t >= duration:
            break
        push(t, "new", call)
        call += 1
    for sec in range(1, n + 1):
        push(sec - 1e-9, "sample", sec - 1)

    while events:
        t, _, kind, payload = heapq.heappop(events)
        if t >= duration:
            break
        sec = int(t)
        if kind == "new":
            call_done[payload] = False
            series["offered"][sec] += 1
            if budget is not None:
                budget.record_request()
            send(t, payload, 0)
        elif kind == "arrive":
            series["arrivals"][sec] += 1
            if mitigation == "shed" and len(queue) / cap_at(t) > max_queue_delay:
                retry(t, payload)
                continue
            queue.append(payload)
            if not busy[0]:
                start_next(t)
        elif kind == "done":
            rid, service = payload
            if not deadline[rid].expired(t) and not call_done[call_of[rid]]:
                call_done[call_of[rid]] = True
                series["goodput"][sec] += 1
            elif deadline[rid].expired(t):
                series["wasted"][sec] += service
            start_next(t)
        elif kind == "timeout":
            if not call_done[call_of[payload]]:
                retry(t, payload)
        elif kind == "sample":
            series["queue"][payload] = len(queue)
    return series


def recovered(series, rate=70.0, last=30):
    """Mean goodput over the last `last` seconds as a fraction of the offered rate."""
    g = series["goodput"][-last:]
    return sum(g) / len(g) / rate


def goodput_curve(loads, mitigation, capacity=100.0, duration=40.0, warmup=10.0, seed=1):
    """Offered load (req/s) -> goodput (req/s) at steady state, no trigger."""
    out = []
    for load in loads:
        s = simulate(mitigation, duration=duration, rate=load, capacity=capacity, trigger=None,
                     seed=seed)
        g = s["goodput"][int(warmup):]
        out.append(sum(g) / len(g))
    return out


def main():
    print("Service: capacity 100 req/s, offered 70 req/s, timeout 1 s, up to 4 attempts.")
    print("Trigger: capacity drops to 40% from t=20 s to t=30 s.\n")
    print(f"  {'mitigation':<12}{'goodput 0-20s':>14}{'20-30s':>8}{'30-60s':>8}{'90-120s':>9}"
          f"{'max queue':>11}{'wasted s':>10}  verdict")
    for m in MITIGATIONS:
        s = simulate(m)
        g = s["goodput"]

        def avg(a, b):
            return sum(g[a:b]) / (b - a)

        verdict = "recovers" if recovered(s) > 0.9 else "STUCK (metastable)"
        print(f"  {m:<12}{avg(0, 20):>14.1f}{avg(20, 30):>8.1f}{avg(30, 60):>8.1f}"
              f"{avg(90, 120):>9.1f}{max(s['queue']):>11.0f}{sum(s['wasted']):>10.1f}  {verdict}")

    loads = [50, 80, 100, 120, 150, 200, 300]
    print("\nCongestion collapse (no trigger): goodput (req/s) vs offered load, capacity 100")
    print("  offered   " + "".join(f"{x:>7}" for x in loads))
    for m in ("none", "no_retries", "shed"):
        print(f"  {m:<10}" + "".join(f"{x:>7.1f}" for x in goodput_curve(loads, m)))


if __name__ == "__main__":
    main()
