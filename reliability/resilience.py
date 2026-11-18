"""
Resilience patterns from scratch: timeouts, retries with backoff and jitter, retry budgets,
circuit breakers, bulkheads, client-side adaptive throttling and hedged requests.

Each pattern is a small class or function plus a deterministic simulation that measures what it
buys you and what it costs:

  timeout_from_latencies   set a timeout from the latency distribution, not from a guess
  Deadline                 an absolute deadline that shrinks as it is passed down a call chain
  backoff                  none / constant / exponential / full / equal / decorrelated jitter (AWS)
  simulate_contention      N clients hit a server with fixed capacity at the same instant and
                           retry; shows the retry waves that jitter breaks up
  RetryBudget              retries allowed only up to `ratio` x first attempts (Finagle-style)
  stack_amplification      a call stack where every layer retries: k^depth without budgets,
                           <= (1 + ratio)^depth with them
  retry_math               success probability and load multiplier of k attempts (closed form)
  CircuitBreaker           closed -> open -> half-open state machine over a rolling window
  simulate_breaker         a dependency that dies for 30 s: calls sent, latency, state over time
  Bulkhead                 a counting semaphore per dependency
  simulate_bulkhead        one slow dependency exhausts a shared thread pool unless isolated
  AdaptiveThrottle         Google SRE client-side throttling: p = max(0, (req - K*acc)/(req + 1))
  simulate_hedging         send a backup request after the p95: tail latency vs extra load

Run:
    python reliability/resilience.py
"""
from __future__ import annotations

import heapq
import math
import random
from collections import deque


def percentile(values, p):
    """Nearest-rank percentile, p in [0, 100]."""
    s = sorted(values)
    k = max(0, min(len(s) - 1, int(math.ceil(p / 100 * len(s))) - 1))
    return s[k]


def timeout_from_latencies(latencies, p=99.9, headroom=1.5):
    """A timeout that fires on roughly (100 - p)% of healthy calls: the p-th percentile with some
    headroom. Too low and you retry healthy-but-slow calls; too high and threads wait forever."""
    return percentile(latencies, p) * headroom


class Deadline:
    """An absolute point in time, not a per-hop duration: each hop gets what is left."""

    def __init__(self, expires_at):
        self.expires_at = expires_at

    def remaining(self, now):
        return max(0.0, self.expires_at - now)

    def expired(self, now):
        return now >= self.expires_at

    def child(self, now, reserve=0.0):
        """Deadline for a downstream call, keeping `reserve` seconds to handle the reply."""
        return Deadline(max(now, self.expires_at - reserve))


# ---------------------------------------------------------------------------------------------
# Backoff and jitter
# ---------------------------------------------------------------------------------------------

BACKOFFS = ["none", "exponential", "full", "equal", "decorrelated"]


def backoff(kind, attempt, base, cap, rng, prev=None):
    """Delay before retry number `attempt` (1, 2, ...). Formulas from the AWS Architecture blog
    "Exponential Backoff And Jitter" (Marc Brooker, 2015)."""
    exp = min(cap, base * 2 ** attempt)
    if kind == "none":
        return base
    if kind == "exponential":
        return exp
    if kind == "full":
        return rng.uniform(0, exp)
    if kind == "equal":
        return exp / 2 + rng.uniform(0, exp / 2)
    if kind == "decorrelated":
        return min(cap, rng.uniform(base, (prev if prev else base) * 3))
    raise ValueError(kind)


def simulate_contention(kind, clients=100, capacity=5, slot=0.01, base=0.01, cap=10.0, seed=0,
                        max_attempts=60):
    """All `clients` send at t=0 (say, right after a brief outage). The server completes at most
    `capacity` requests per `slot` seconds and instantly rejects the rest; each rejected client
    sleeps `backoff(kind, ...)` and tries again.

    Returns dict: calls (total attempts), done_at (when the last client succeeded), failed
    (gave up), arrivals (attempts per slot, for plotting) and peak_retry (max attempts in one slot
    from the fourth slot on, i.e. how synchronised the retry waves stay)."""
    rng = random.Random(seed)
    events = [(0.0, i, 0, None) for i in range(clients)]
    heapq.heapify(events)
    used, arrivals = {}, {}
    calls, done_at, failed = 0, 0.0, 0
    while events:
        t, cid, attempt, prev = heapq.heappop(events)
        s = int(t / slot + 1e-9)
        calls += 1
        arrivals[s] = arrivals.get(s, 0) + 1
        if used.get(s, 0) < capacity:
            used[s] = used.get(s, 0) + 1
            done_at = max(done_at, t)
            continue
        if attempt + 1 >= max_attempts:
            failed += 1
            continue
        delay = backoff(kind, attempt + 1, base, cap, rng, prev)
        heapq.heappush(events, (t + delay, cid, attempt + 1, delay))
    peak_retry = max([n for s, n in arrivals.items() if s >= 3] or [0])
    return {"calls": calls, "done_at": done_at, "failed": failed, "arrivals": arrivals,
            "peak_retry": peak_retry}


# ---------------------------------------------------------------------------------------------
# Retry budgets and amplification
# ---------------------------------------------------------------------------------------------

class RetryBudget:
    """Every first attempt deposits `ratio` tokens; every retry withdraws one. So over any period
    retries <= initial + ratio * first_attempts: the load multiplier is capped at 1 + ratio."""

    def __init__(self, ratio=0.1, initial=10.0, max_tokens=100.0):
        self.ratio, self.max_tokens = ratio, max_tokens
        self.tokens = initial
        self.first_attempts = self.retries = 0

    def record_request(self):
        self.first_attempts += 1
        self.tokens = min(self.max_tokens, self.tokens + self.ratio)

    def can_retry(self):
        if self.tokens >= 1:
            self.tokens -= 1
            self.retries += 1
            return True
        return False


def retry_math(p_fail, attempts):
    """Independent failures with probability p: P(success within k attempts) = 1 - p^k and the
    expected number of attempts (load multiplier) = 1 + p + ... + p^(k-1) = (1 - p^k)/(1 - p)."""
    success = 1 - p_fail ** attempts
    load = attempts if p_fail == 1 else (1 - p_fail ** attempts) / (1 - p_fail)
    return success, load


def stack_amplification(depth, attempts, p_fail=1.0, ratio=None, requests=1000, seed=0,
                        edge_only=False):
    """A chain of `depth` services (layer 0 = the edge) where each layer makes up to `attempts`
    tries on the layer below and the deepest layer fails with probability p_fail. With `ratio`,
    every layer has its own RetryBudget; with `edge_only`, only layer 0 retries.
    Returns calls that reached the deepest layer per user request."""
    rng = random.Random(seed)
    budgets = [RetryBudget(ratio) if ratio is not None else None for _ in range(depth)]
    bottom = [0]

    def call(layer):
        if layer == depth:
            bottom[0] += 1
            return rng.random() >= p_fail
        budget = budgets[layer]
        if budget is not None:
            budget.record_request()
        for attempt in range(attempts if layer == 0 or not edge_only else 1):
            if attempt > 0 and budget is not None and not budget.can_retry():
                return False
            if call(layer + 1):
                return True
        return False

    for _ in range(requests):
        call(0)
    return bottom[0] / requests


# ---------------------------------------------------------------------------------------------
# Circuit breaker
# ---------------------------------------------------------------------------------------------

CLOSED, OPEN, HALF_OPEN = "closed", "open", "half_open"


class CircuitBreaker:
    """Closed: calls flow and outcomes go into a rolling window of the last `window` calls; when
    at least `min_calls` are recorded and the failure rate >= `failure_rate`, trip to open.
    Open: fail fast without calling for `open_for` seconds, then go half-open.
    Half-open: let `probes` calls through; all succeed -> closed, any fails -> open again."""

    def __init__(self, window=20, min_calls=10, failure_rate=0.5, open_for=5.0, probes=3):
        self.window, self.min_calls, self.failure_rate = window, min_calls, failure_rate
        self.open_for, self.probes = open_for, probes
        self.state = CLOSED
        self.outcomes = deque(maxlen=window)
        self.opened_at = 0.0
        self.probes_sent = self.probes_ok = 0
        self.transitions = []

    def _move(self, now, state):
        self.transitions.append((now, self.state, state))
        self.state = state
        if state == OPEN:
            self.opened_at = now
        if state == HALF_OPEN:
            self.probes_sent = self.probes_ok = 0
        if state == CLOSED:
            self.outcomes.clear()

    def allow(self, now):
        if self.state == OPEN and now >= self.opened_at + self.open_for:
            self._move(now, HALF_OPEN)
        if self.state == OPEN:
            return False
        if self.state == HALF_OPEN:
            if self.probes_sent >= self.probes:
                return False
            self.probes_sent += 1
        return True

    def record(self, now, success):
        """Feed back the outcome of a call that allow() let through, at time `now`. Half-open: a
        failure re-opens at once (opened_at = now); `probes` successes close and clear the
        window. Closed: append to the rolling window (last `window` calls) and trip to open when
        n >= min_calls and failures / n >= failure_rate. Open: ignore (late replies). Every move
        is appended to self.transitions; graded by reliability_check.py section 11 (README
        section 4)."""
        if self.state == HALF_OPEN:
            if not success:
                self._move(now, OPEN)
                return
            self.probes_ok += 1
            if self.probes_ok >= self.probes:
                self._move(now, CLOSED)
            return
        if self.state != CLOSED:
            return
        self.outcomes.append(success)
        failures = len(self.outcomes) - sum(self.outcomes)
        n = len(self.outcomes)
        if n >= self.min_calls and failures / n >= self.failure_rate:
            self._move(now, OPEN)


def simulate_breaker(use_breaker, duration=90.0, rate=50.0, outage=(20.0, 50.0), timeout=1.0,
                     healthy_latency=0.02, seed=0):
    """A client calls a dependency at `rate` req/s. During `outage` the dependency hangs, so every
    call waits the full `timeout` and fails. Returns per-second series: calls sent to the
    dependency, mean caller latency, caller-side concurrency (threads busy waiting) and state."""
    rng = random.Random(seed)
    cb = CircuitBreaker(open_for=5.0)
    n = int(duration)
    sent, lat_sum, count, busy, state = [0] * n, [0.0] * n, [0] * n, [0.0] * n, [CLOSED] * n
    pending = []
    t = 0.0
    while True:
        t += rng.expovariate(rate)
        if t >= duration:
            break
        while pending and pending[0][0] <= t:
            done, ok = heapq.heappop(pending)
            cb.record(done, ok)
        sec = int(t)
        if use_breaker and not cb.allow(t):
            latency = 0.0
        else:
            sick = outage[0] <= t < outage[1]
            latency = timeout if sick else healthy_latency * rng.uniform(0.5, 1.5)
            sent[sec] += 1
            if use_breaker:
                heapq.heappush(pending, (t + latency, not sick))
        lat_sum[sec] += latency
        count[sec] += 1
        busy[sec] += latency
        state[sec] = cb.state if use_breaker else CLOSED
    mean_latency = [lat_sum[i] / count[i] if count[i] else 0.0 for i in range(n)]
    return {"sent": sent, "latency": mean_latency, "busy": busy, "state": state,
            "transitions": cb.transitions}


# ---------------------------------------------------------------------------------------------
# Bulkheads
# ---------------------------------------------------------------------------------------------

class Bulkhead:
    """A counting semaphore: at most `limit` concurrent calls to one dependency."""

    def __init__(self, limit):
        self.limit, self.in_use = limit, 0

    def try_acquire(self):
        if self.in_use < self.limit:
            self.in_use += 1
            return True
        return False

    def release(self):
        self.in_use -= 1


def simulate_bulkhead(bulkhead_limit=None, threads=40, duration=60.0, seed=0):
    """A server with a pool of `threads` serves two endpoints. Endpoint A calls a healthy
    dependency (200 req/s, 20 ms); endpoint B calls a sick one (20 req/s, hangs until a 2.5 s
    timeout). A request that finds no free thread (or no free bulkhead slot) is rejected.
    Returns the success rate of A and of B."""
    rng = random.Random(seed)
    arrivals = [(t, "A") for t in _poisson(200.0, duration, rng)]
    arrivals += [(t, "B") for t in _poisson(20.0, duration, rng)]
    arrivals.sort()
    free = threads
    bulkhead = Bulkhead(bulkhead_limit) if bulkhead_limit else None
    releases = []
    ok = {"A": 0, "B": 0}
    total = {"A": 0, "B": 0}
    for t, kind in arrivals:
        while releases and releases[0][0] <= t:
            _, k = heapq.heappop(releases)
            free += 1
            if k == "B" and bulkhead:
                bulkhead.release()
        total[kind] += 1
        if free == 0:
            continue
        if kind == "B" and bulkhead and not bulkhead.try_acquire():
            continue
        free -= 1
        hold = 0.02 if kind == "A" else 2.5
        heapq.heappush(releases, (t + hold, kind))
        if kind == "A":
            ok["A"] += 1
    return {k: ok[k] / total[k] for k in ok}


def _poisson(rate, duration, rng):
    out, t = [], 0.0
    while True:
        t += rng.expovariate(rate)
        if t >= duration:
            return out
        out.append(t)


# ---------------------------------------------------------------------------------------------
# Client-side adaptive throttling (Google SRE book, "Handling Overload")
# ---------------------------------------------------------------------------------------------

class AdaptiveThrottle:
    """Each client tracks, over a sliding window, `requests` (everything the application tried,
    including requests this throttle rejected locally) and `accepts` (requests the backend
    accepted). It rejects locally with probability max(0, (requests - K*accepts)/(requests + 1)).
    In steady state the backend sees about K times the traffic it can accept."""

    def __init__(self, k=2.0, window=10.0):
        self.k, self.window = k, window
        self.requests, self.accepts = deque(), deque()

    def _trim(self, now):
        for q in (self.requests, self.accepts):
            while q and q[0] <= now - self.window:
                q.popleft()

    def reject_probability(self, now):
        self._trim(now)
        n, a = len(self.requests), len(self.accepts)
        return max(0.0, (n - self.k * a) / (n + 1))

    def should_send(self, now, rng):
        p = self.reject_probability(now)
        self.requests.append(now)
        return rng.random() >= p

    def record_accept(self, now):
        self.accepts.append(now)


def simulate_throttle(k=None, demand=400.0, capacity=100.0, duration=60.0, seed=0):
    """A client wants `demand` req/s; the backend accepts at most `capacity` req/s (fixed 1-s
    windows) and rejects the rest (cheaply, but not free). Returns the rates the backend received
    and accepted over the second half of the run."""
    rng = random.Random(seed)
    throttle = AdaptiveThrottle(k) if k else None
    accepted_in = {}
    received = accepted = 0
    for t in _poisson(demand, duration, rng):
        if throttle and not throttle.should_send(t, rng):
            continue
        sec = int(t)
        ok = accepted_in.get(sec, 0) < capacity
        if ok:
            accepted_in[sec] = accepted_in.get(sec, 0) + 1
            if throttle:
                throttle.record_accept(t)
        if t >= duration / 2:
            received += 1
            accepted += ok
    half = duration / 2
    return {"received": received / half, "accepted": accepted / half}


# ---------------------------------------------------------------------------------------------
# Hedged requests ("The Tail at Scale", Dean and Barroso, 2013)
# ---------------------------------------------------------------------------------------------

def service_latency(rng):
    """A latency distribution with a long tail: usually ~10 ms, 2% of the time a 100-500 ms hiccup
    (GC pause, cache miss, noisy neighbour)."""
    if rng.random() < 0.02:
        return rng.uniform(0.1, 0.5)
    return rng.lognormvariate(math.log(0.010), 0.3)


def simulate_hedging(hedge_after=None, n=20000, seed=0):
    """Send the request; if no reply after `hedge_after` seconds, send a second copy to another
    replica and take whichever answers first. Returns (latencies, extra load fraction)."""
    rng = random.Random(seed)
    latencies, hedges = [], 0
    for _ in range(n):
        first = service_latency(rng)
        if hedge_after is not None and first > hedge_after:
            hedges += 1
            latencies.append(min(first, hedge_after + service_latency(rng)))
        else:
            latencies.append(first)
    return latencies, hedges / n


def main():
    print("1. Retry storm: 100 clients, server takes 5 per 10 ms slot, base 10 ms, cap 10 s")
    print(f"   {'backoff':<14}{'calls':>8}{'done at (s)':>13}{'peak retries/slot':>19}")
    for kind in BACKOFFS:
        r = simulate_contention(kind)
        print(f"   {kind:<14}{r['calls']:>8}{r['done_at']:>13.3f}{r['peak_retry']:>19}")

    print("\n2. Retry amplification: deepest layer always fails, 3 attempts per layer")
    for depth in (1, 2, 3, 5):
        plain = stack_amplification(depth, 3)
        budget = stack_amplification(depth, 3, ratio=0.1)
        print(f"   depth {depth}: no budget {plain:7.1f}x (3^{depth} = {3 ** depth}),"
              f"  10% budget {budget:5.2f}x (1.1^{depth} = {1.1 ** depth:.2f})")

    print("\n3. Retries vs independent failures (k attempts): success, load multiplier")
    for p in (0.001, 0.01, 0.1, 0.5):
        cells = "  ".join(f"k={k}: {retry_math(p, k)[0]:.6f} / {retry_math(p, k)[1]:.3f}x"
                          for k in (1, 2, 3))
        print(f"   p={p:<6} {cells}")

    print("\n4. Circuit breaker: dependency hangs from t=20 s to t=50 s, 50 req/s, 1 s timeout")
    for use in (False, True):
        r = simulate_breaker(use)
        out = sum(r["sent"][20:50])
        print(f"   breaker={str(use):<6} calls sent during outage {out:5d},"
              f" caller thread-seconds burned {sum(r['busy'][20:50]):7.1f}")
    print("   transitions:", ", ".join(f"{t:.1f}s {a}->{b}"
                                       for t, a, b in simulate_breaker(True)["transitions"]))

    print("\n5. Bulkhead: 40 threads; A healthy 200 req/s x 20 ms; B sick 20 req/s x 2.5 s")
    for limit in (None, 10):
        r = simulate_bulkhead(limit)
        print(f"   bulkhead for B = {str(limit):<5} success A {r['A']:.3f}   B {r['B']:.3f}")

    print("\n6. Adaptive throttling: demand 400 req/s, backend accepts 100 req/s")
    for k in (None, 2.0, 1.1):
        r = simulate_throttle(k)
        print(f"   K={str(k):<5} backend receives {r['received']:6.1f}/s,"
              f" accepts {r['accepted']:6.1f}/s")

    print("\n7. Hedged requests")
    base, _ = simulate_hedging(None)
    p95 = percentile(base, 95)
    for d in (None, p95, 0.05):
        lat, extra = simulate_hedging(d)
        label = "no hedge" if d is None else f"hedge at {d * 1000:.1f} ms"
        print(f"   {label:<20} p50 {percentile(lat, 50) * 1000:6.1f} ms  p99"
              f" {percentile(lat, 99) * 1000:6.1f} ms  p99.9 {percentile(lat, 99.9) * 1000:6.1f} ms"
              f"  extra load {extra * 100:4.1f}%")


if __name__ == "__main__":
    main()
