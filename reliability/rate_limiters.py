"""
Rate limiters from scratch: the six classic algorithms and three ways to run one across many
gateway nodes.

Every limiter answers one question, `allow(now) -> bool`, for a request arriving at time `now`
(seconds). They differ in what they remember and in which promise they keep:

  TokenBucket           rate r, burst b: in ANY interval of length d at most b + r*d requests pass.
  LeakyBucketMeter      the same promise seen upside down (a bucket that fills and leaks).
  GCRA                  the same promise again, storing ONE timestamp instead of (tokens, last).
  LeakyBucketQueue      a shaper, not a policer: it delays requests so they leave evenly spaced.
  FixedWindow           at most N per aligned window, but up to 2N across a window boundary.
  SlidingLog            exactly at most N in any window of length W, at the cost of N timestamps.
  SlidingWindowCounter  two counters and a weighted estimate: <= N + prev * f (f = window elapsed).

The key idea: a limiter is defined by its invariant, and the check proves each invariant by brute
force over every window of a random trace. The classes are duck-typed over numbers, so the check
can feed them `fractions.Fraction` timestamps and get exact (not approximate) equivalences.

`simulate_distributed` runs one global limit over several gateway nodes with three strategies:
a central counter (exact, one network round trip per request), a static local split (no network,
under-admits under skew) and local counters synchronised every S seconds (overshoots by up to
nodes x rate x S).

Run:
    python reliability/rate_limiters.py
"""
from __future__ import annotations

import random
from collections import deque


class TokenBucket:
    """Holds up to `burst` tokens, refilled continuously at `rate` tokens/s; a request takes one."""

    def __init__(self, rate, burst):
        self.rate, self.burst = rate, burst
        self.tokens = burst
        self.last = None

    def allow(self, now, cost=1):
        """Refill by (now - last) * rate, capped at `burst`, then take `cost` tokens if there are
        that many: return True (admitted) or False (tokens unchanged). `now` never decreases.
        Invariant: admitted cost in any [t_i, t_j] <= burst + rate * (t_j - t_i), and the
        decisions equal GCRA's exactly. Graded by reliability_check.py sections 1-2 (README
        section 8)."""
        if self.last is not None:
            self.tokens = min(self.burst, self.tokens + (now - self.last) * self.rate)
        self.last = now
        if self.tokens >= cost:
            self.tokens -= cost
            return True
        return False


class LeakyBucketMeter:
    """A bucket of size `capacity` that leaks `rate` units/s; a request adds one unit if it fits.
    level == burst - tokens of the equivalent token bucket, so the decisions are identical."""

    def __init__(self, rate, capacity):
        self.rate, self.capacity = rate, capacity
        self.level = 0
        self.last = None

    def allow(self, now, cost=1):
        if self.last is not None:
            self.level = max(0, self.level - (now - self.last) * self.rate)
        self.last = now
        if self.level + cost <= self.capacity:
            self.level += cost
            return True
        return False


class GCRA:
    """Generic Cell Rate Algorithm (from ATM networks; used by many Redis rate limiters).

    State is one number, the theoretical arrival time `tat`: the time at which the bucket would
    be full again. Each request pushes it `interval` = 1/rate into the future; a request is allowed
    if that does not push it more than burst * interval ahead of now."""

    def __init__(self, rate, burst):
        self.interval = 1 / rate
        self.limit = burst * self.interval
        self.tat = None

    def allow(self, now, cost=1):
        """One number of state: tat = max(tat, now) + cost * interval would be the new theoretical
        arrival time; admit (and store it) only if new_tat - now <= burst * interval, else
        return False and leave tat unchanged. Must make exactly the token bucket's decisions
        (checked with exact Fractions). Graded by reliability_check.py section 1 (README
        section 8)."""
        tat = now if self.tat is None else max(self.tat, now)
        new_tat = tat + cost * self.interval
        if new_tat - now <= self.limit:
            self.tat = new_tat
            return True
        return False


class LeakyBucketQueue:
    """The leaky bucket as a queue (a traffic shaper): requests wait in a FIFO of `capacity` and
    leave at a constant `rate`. `offer` returns the departure time, or None if the queue is full."""

    def __init__(self, rate, capacity):
        self.interval = 1 / rate
        self.capacity = capacity
        self.departures = deque()
        self.last_departure = None

    def offer(self, now):
        while self.departures and self.departures[0] <= now:
            self.departures.popleft()
        if len(self.departures) >= self.capacity:
            return None
        if self.last_departure is None:
            leave = now
        else:
            leave = max(now, self.last_departure + self.interval)
        self.last_departure = leave
        self.departures.append(leave)
        return leave

    def allow(self, now, cost=1):
        return self.offer(now) is not None


class FixedWindow:
    """At most `limit` requests per aligned window [k*W, (k+1)*W). One counter per key."""

    def __init__(self, limit, window):
        self.limit, self.window = limit, window
        self.current, self.count = None, 0

    def allow(self, now, cost=1):
        w = int(now // self.window)
        if w != self.current:
            self.current, self.count = w, 0
        if self.count + cost <= self.limit:
            self.count += cost
            return True
        return False


class SlidingLog:
    """Keeps the timestamp of every admitted request in the last W seconds: exact, O(N) memory."""

    def __init__(self, limit, window):
        self.limit, self.window = limit, window
        self.log = deque()

    def allow(self, now, cost=1):
        while self.log and self.log[0] <= now - self.window:
            self.log.popleft()
        if len(self.log) + cost <= self.limit:
            for _ in range(cost):
                self.log.append(now)
            return True
        return False


class SlidingWindowCounter:
    """Two counters (previous and current aligned window) and a weighted estimate of the sliding
    count: prev * (1 - f) + curr, where f is the fraction of the current window elapsed. Exact if
    the previous window's requests were spread evenly; never worse than N + prev * f."""

    def __init__(self, limit, window):
        self.limit, self.window = limit, window
        self.current, self.curr, self.prev = None, 0, 0

    def estimate(self, now):
        """Weighted count of the sliding window ending at `now`: prev * (1 - f) + curr, where f
        is the elapsed fraction of the current aligned window. Rolls the counters when `now`
        enters a new window (prev = curr only if the windows are adjacent, else 0). Error bound
        checked by reliability_check.py section 5, incl. ~2N on a ramp (README section 8)."""
        w = int(now // self.window)
        if w != self.current:
            self.prev = self.curr if self.current == w - 1 else 0
            self.current, self.curr = w, 0
        f = (now - w * self.window) / self.window
        return self.prev * (1 - f) + self.curr

    def allow(self, now, cost=1):
        if self.estimate(now) + cost <= self.limit:
            self.curr += cost
            return True
        return False


LIMITERS = ["token_bucket", "leaky_meter", "gcra", "leaky_queue", "fixed_window", "sliding_log",
            "sliding_counter"]


def make_limiter(name, limit, window):
    """Every limiter configured for the same headline policy: `limit` requests per `window` s."""
    rate = limit / window
    return {
        "token_bucket": lambda: TokenBucket(rate, limit),
        "leaky_meter": lambda: LeakyBucketMeter(rate, limit),
        "gcra": lambda: GCRA(rate, limit),
        "leaky_queue": lambda: LeakyBucketQueue(rate, limit),
        "fixed_window": lambda: FixedWindow(limit, window),
        "sliding_log": lambda: SlidingLog(limit, window),
        "sliding_counter": lambda: SlidingWindowCounter(limit, window),
    }[name]()


def run(limiter, times):
    """Feed a sorted trace of arrival times; return the admitted timestamps."""
    return [t for t in times if limiter.allow(t)]


def max_in_window(admitted, window):
    """The most admitted requests in any window (t - W, t] (two pointers over a sorted list)."""
    best, lo = 0, 0
    for hi, t in enumerate(admitted):
        while admitted[lo] <= t - window:
            lo += 1
        best = max(best, hi - lo + 1)
    return best


def poisson_trace(rate, duration, rng, start=0.0):
    times, t = [], start
    while True:
        t += rng.expovariate(rate)
        if t >= start + duration:
            return times
        times.append(t)


def bursty_trace(base_rate, duration, rng, burst_every=3.0, burst_size=150, burst_len=0.05):
    """Poisson background plus a dense burst every few seconds (a client in a retry loop)."""
    times = poisson_trace(base_rate, duration, rng)
    t = rng.uniform(0, burst_every)
    while t < duration:
        times.extend(t + rng.uniform(0, burst_len) for _ in range(burst_size))
        t += burst_every * rng.uniform(0.5, 1.5)
    return sorted(times)


def boundary_attack(limit, window, n_windows=3, eps=1e-3):
    """The fixed-window exploit: `limit` requests just before a boundary, `limit` just after."""
    times = []
    for k in range(1, n_windows + 1):
        b = k * window * 2
        times.extend(b - eps + eps * i / limit for i in range(limit))
        times.extend(b + eps * i / limit for i in range(limit))
    return sorted(times)


def ramp_attack(limit, window, n_windows=3, eps=1e-3, step=1e-3):
    """The sliding-window-counter exploit: `limit` requests just before a boundary (the previous
    window is now full), then one request every `step` s through the next window. The counter
    weights the previous window by (1 - f) although all of its requests are still inside the
    sliding window, so it admits about limit * f more: close to 2N by the end of the window."""
    times = []
    for k in range(n_windows):
        b = (2 * k + 1) * window * 2
        times.extend(b - eps + eps * i / limit for i in range(limit))
        times.extend(b + step * i for i in range(int(window / step)))
    return sorted(times)


def simulate_distributed(strategy, nodes, limit, demand, duration, rng, sync=0.1, skew=0.0):
    """One client is limited to `limit` req/s (fixed 1-s windows) across `nodes` gateways.

    strategy "central": every request asks one shared counter (exact; costs a round trip each).
             "split":   each node enforces limit / nodes locally (no coordination at all).
             "sync":    each node admits against (global count at its last sync + its own count
                        since), and pushes its delta / pulls the global count every `sync` s.
    `skew` in [0, 1): fraction of the traffic that a load balancer pins to node 0.
    Returns (admitted per 1-s window, round trips to the shared store)."""
    times = poisson_trace(demand, duration, rng)
    route = [0 if rng.random() < skew else rng.randrange(nodes) for _ in times]
    admitted = [0] * int(duration)
    if strategy == "central":
        counter = FixedWindow(limit, 1.0)
        for t in times:
            if counter.allow(t):
                admitted[int(t)] += 1
        return admitted, len(times)
    if strategy == "split":
        local = [FixedWindow(limit / nodes, 1.0) for _ in range(nodes)]
        for t, n in zip(times, route):
            if local[n].allow(t):
                admitted[int(t)] += 1
        return admitted, 0
    events = [(t, 1, n) for t, n in zip(times, route)]
    k = 1
    while k * sync < duration:
        events.extend((k * sync - sync * i / nodes, 0, i) for i in range(nodes))
        k += 1
    events.sort()
    shared = {}
    known, since, window = [0] * nodes, [0] * nodes, [0] * nodes
    round_trips = 0
    for t, is_request, n in events:
        w = int(t)
        if window[n] != w or not is_request:
            shared[window[n]] = shared.get(window[n], 0) + since[n]
            window[n], since[n] = w, 0
            known[n] = shared.get(w, 0)
            round_trips += 1
        if is_request and known[n] + since[n] < limit:
            since[n] += 1
            admitted[w] += 1
    return admitted, round_trips


def accuracy_table(limit=100, window=1.0, seed=1):
    """Max admitted in any sliding window (as a multiple of the limit) for each limiter on four
    traces, plus disagreement with the exact sliding log on the bursty trace."""
    rng = random.Random(seed)
    traces = {
        "boundary attack": boundary_attack(limit, window),
        "ramp attack": ramp_attack(limit, window),
        "bursty": bursty_trace(60, 30.0, rng),
        "poisson 2x": poisson_trace(2 * limit / window, 30.0, rng),
    }
    rows = []
    exact = set(run(SlidingLog(limit, window), traces["bursty"]))
    for name in LIMITERS:
        row = {"limiter": name}
        for label, times in traces.items():
            admitted = run(make_limiter(name, limit, window), times)
            row[label] = max_in_window(admitted, window) / limit
        got = set(run(make_limiter(name, limit, window), traces["bursty"]))
        n = len(traces["bursty"])
        row["false allow %"] = 100 * len(got - exact) / n
        row["false deny %"] = 100 * len(exact - got) / n
        rows.append(row)
    return rows


# (strategy, sync interval s, skew, client demand req/s)
DISTRIBUTED_CASES = [("central", 0, 0.0, 300), ("split", 0, 0.0, 300), ("split", 0, 0.0, 150),
                     ("split", 0, 0.5, 150), ("sync", 0.01, 0.0, 300), ("sync", 0.1, 0.0, 300),
                     ("sync", 0.5, 0.0, 300), ("sync", 1.0, 0.0, 300)]


def main():
    print("Max admitted in any sliding 1-s window, as a multiple of the limit (100 req/s):\n")
    rows = accuracy_table()
    cols = ["boundary attack", "ramp attack", "bursty", "poisson 2x", "false allow %",
            "false deny %"]
    print(f"  {'limiter':<16}" + "".join(f"{c:>16}" for c in cols))
    for r in rows:
        print(f"  {r['limiter']:<16}" + "".join(f"{r[c]:>16.3f}" for c in cols))
    print("\n  (false allow/deny: decisions that differ from the exact sliding log, bursty trace)")

    print("\nDistributed limit of 100 req/s over 10 nodes, 60 s of Poisson traffic:\n")
    print(f"  {'strategy':<22}{'demand':>8}{'mean/limit':>12}{'max/limit':>11}{'round trips':>13}")
    for strategy, sync, skew, demand in DISTRIBUTED_CASES:
        adm, rt = simulate_distributed(strategy, 10, 100, demand, 60.0, random.Random(7), sync,
                                       skew)
        label = strategy + (f" S={sync}s" if strategy == "sync" else "")
        label += f" skew={skew}" if skew else ""
        print(f"  {label:<22}{demand:>8}{sum(adm) / len(adm) / 100:>12.2f}"
              f"{max(adm) / 100:>11.2f}{rt:>13,}")


if __name__ == "__main__":
    main()
