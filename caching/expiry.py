"""
How expired keys actually leave memory: Redis-style lazy + active expiry, simulated.

Key idea. A TTL does not delete anything by itself. Redis removes an expired key in two ways:

    lazy (passive)  a command that touches the key finds it expired and deletes it
    active          10 times a second (hz = 10) a "slow cycle" tests 20 keys among the keys that
                    have a TTL, deletes the expired ones, and repeats while more than 10% of the
                    tested keys were expired (Redis >= 6; older docs say 25%), but stops after 25%
                    of the cycle's time (25 ms of every 100 ms) whatever is left

Consequences you can compute:

  * a key that is never read again is removed only when the sampler finds it. Sampling k keys
    hz times a second out of N, each stale key is found at rate hz*k/N, so with E keys expiring
    per second the stale (expired but resident) fraction settles at

        stale fraction ~= E / (hz * k)          while that is below the 10% threshold

    and a never-read key lingers N / (hz * k) seconds on average (10,000 keys -> ~50 s)
  * above that rate the cycle loops until a sample is <= 10% expired, yet the stale share
    settles well above 10%: main() prints 30.7% with the slow cycle alone and 14.4% with fast
    cycles (2,000 expiries/s), and the CPU spent is ~ E * cost / stale fraction
  * many keys with the same TTL (a cache warm-up, a batch job) expire together: the slow cycle
    hits its 25 ms budget every 100 ms until the backlog is gone (an expiry storm that adds up
    to 25 ms to command latency); TTL jitter spreads the same deletions over many seconds

Simplifications: random sampling. Redis 6+ instead scans the expires table incrementally with a
cursor, visiting every key once per pass of N / (hz*k) seconds, so at low rates an expired key
waits about half a pass rather than a geometric N / (hz*k): expect a stale fraction nearer
E / (2*hz*k), and a never-read key gone within one pass. Also a simplified fast cycle (1 ms, run
when the last slow cycle ran out of time or the stale estimate is above the threshold), one
database, a fixed cost per tested key.

Run:
    python caching/expiry.py
"""
from __future__ import annotations

import random
from collections import deque


class ExpiringStore:
    def __init__(self, hz: int = 10, keys_per_loop: int = 20, stale_threshold: float = 0.10,
                 cpu_budget: float = 0.25, us_per_key: float = 1.0, active: bool = True,
                 fast_cycles: bool = True, seed: int = 0):
        self.hz, self.k, self.threshold = hz, keys_per_loop, stale_threshold
        self.budget_us = cpu_budget * 1e6 / hz        # 25 ms per 100 ms cycle by default
        self.fast_us = 1000.0                         # a fast cycle: 1 ms, at most every 2 ms
        self.us_per_key, self.active, self.fast = us_per_key, active, fast_cycles
        self.timelimit_exit = False                   # did the last cycle run out of time?
        self.stale_estimate = 0.0                     # moving average of sampled expired %
        self.rng = random.Random(seed)
        self.expire_at = {}            # key -> absolute expiry time (s)
        self.keys = []                 # keys with a TTL, for O(1) random sampling
        self.pos = {}                  # key -> index in self.keys
        self.deleted_lazy = self.deleted_active = 0

    def _remove(self, key) -> None:
        i = self.pos.pop(key)
        last = self.keys.pop()
        if last != key:
            self.keys[i] = last
            self.pos[last] = i
        del self.expire_at[key]

    def set(self, key, now: float, ttl: float) -> None:
        if key not in self.pos:
            self.pos[key] = len(self.keys)
            self.keys.append(key)
        self.expire_at[key] = now + ttl

    def get(self, key, now: float) -> bool:
        """True on a hit. Lazy expiry: an expired key found by a command is deleted."""
        exp = self.expire_at.get(key)
        if exp is None:
            return False
        if exp <= now:
            self._remove(key)
            self.deleted_lazy += 1
            return False
        return True

    def fast_cycle_due(self) -> bool:
        """Redis runs a fast cycle before sleeping only if the last cycle ran out of time or
        the estimated stale share is at least the threshold."""
        return (self.active and self.fast and
                (self.timelimit_exit or self.stale_estimate >= self.threshold))

    def active_cycle(self, now: float, fast: bool = False) -> float:
        """One active-expiry cycle at time `now` (slow: budget_us; fast: fast_us); returns the
        simulated microseconds used (us_per_key per sampled key). Loop: sample k random TTL
        keys, delete the expired ones; stop when a sample is <= threshold expired or the budget
        is spent (then set timelimit_exit). Never deletes a live key; updates stale_estimate
        (EWMA, 0.05). README section 8 "What a TTL costs"; graded by cache_check section 10."""
        if not self.active:
            return 0.0
        budget = self.fast_us if fast else self.budget_us
        used, total_sampled, total_expired = 0.0, 0, 0
        self.timelimit_exit = False
        while self.keys:
            sampled = expired = 0
            for _ in range(min(self.k, len(self.keys))):
                key = self.keys[self.rng.randrange(len(self.keys))]
                sampled += 1
                used += self.us_per_key
                if self.expire_at[key] <= now:
                    self._remove(key)
                    self.deleted_active += 1
                    expired += 1
            total_sampled += sampled
            total_expired += expired
            if used >= budget:
                self.timelimit_exit = True
                break                                   # out of time: resume next cycle
            if expired <= self.threshold * sampled:
                break                                   # few enough stale keys in this sample
        if total_sampled:
            self.stale_estimate = (0.05 * total_expired / total_sampled +
                                   0.95 * self.stale_estimate)
        return used

    def stale(self, now: float) -> int:
        return sum(1 for e in self.expire_at.values() if e <= now)


def expected_stale_fraction(expire_rate: float, hz: int = 10, keys_per_loop: int = 20) -> float:
    """Low-rate regime of the random-sampling model: each stale key is found at rate hz*k/N,
    so stale/N = E/(hz*k). Redis 6+'s cursor scan finds it after ~half a pass: ~E/(2*hz*k)."""
    return expire_rate / (hz * keys_per_loop)


def simulate(duration: float, write_rate: float, ttl, read_rate: float = 1000.0,
             recent: int = 1000, preload=None, measure_from: float = 0.0, measure_every: float = 1.0,
             seed: int = 1, **store_kw) -> dict:
    """Writes of new keys at `write_rate`/s with TTL `ttl(rng)`; reads hit only the `recent`
    most recently written keys (old keys are never read again, like abandoned sessions);
    `preload` = (n, ttl) writes n keys with one TTL at t = 0. One step per active cycle."""
    rng = random.Random(seed)
    st = ExpiringStore(seed=seed, **store_kw)
    dt = 1.0 / st.hz
    hot = deque(maxlen=recent)
    nxt = 0
    if preload:
        n, pttl = preload
        for _ in range(n):
            st.set(nxt, 0.0, pttl(rng) if callable(pttl) else pttl)
            nxt += 1
    out = {"t": [], "stale_frac": [], "keys": [], "cycle_ms": [], "slow_ms": [], "cycle_t": []}
    w_acc = r_acc = 0.0
    now, next_measure = 0.0, measure_from
    while now < duration:
        w_acc += write_rate * dt
        while w_acc >= 1:
            w_acc -= 1
            st.set(nxt, now, ttl(rng))
            hot.append(nxt)
            nxt += 1
        r_acc += read_rate * dt
        while r_acc >= 1 and hot:
            r_acc -= 1
            st.get(hot[rng.randrange(len(hot))], now)
        used = st.active_cycle(now)
        slow = used
        fast_slot = 0.002                       # event-loop iterations of a busy server
        t = now + max(slow / 1e6, fast_slot)
        while t < now + dt - 1e-12 and st.fast_cycle_due():  # state changes only in cycles
            used += st.active_cycle(t, fast=True)
            t += fast_slot
        out["cycle_ms"].append(used / 1000.0)
        out["slow_ms"].append(slow / 1000.0)
        out["cycle_t"].append(now)
        if now >= next_measure:
            n = len(st.keys)
            out["t"].append(now)
            out["keys"].append(n)
            out["stale_frac"].append(st.stale(now) / n if n else 0.0)
            next_measure += measure_every
        now = round(now + dt, 9)
    out["deleted_lazy"], out["deleted_active"] = st.deleted_lazy, st.deleted_active
    out["budget_ms"] = st.budget_us / 1000.0
    return out


def mean(xs) -> float:
    return sum(xs) / len(xs) if xs else 0.0


def storm(n: int, ttl, seed: int = 1) -> dict:
    """n keys written at t = 0 with `ttl`, plus 200 writes/s of ordinary keys."""
    s = simulate(90, 200.0, lambda r: r.uniform(30, 90), preload=(n, ttl), measure_every=10.0,
                 seed=seed)
    at_budget = sum(1 for c in s["slow_ms"] if c >= s["budget_ms"] - 1e-9)
    return {"worst_block_ms": max(s["slow_ms"]), "peak_cpu": max(s["cycle_ms"]) / 100.0,
            "cycles_at_budget": at_budget, "budget_ms": s["budget_ms"]}


def main() -> None:
    print("Redis-style expiry: hz 10, 20 keys per loop, repeat while > 10% expired, a 25 ms "
          "budget per 100 ms slow cycle, 1 ms fast cycles, 1 us per tested key")
    low = simulate(3000, 5.0, lambda r: r.uniform(500, 1500), measure_from=1600)
    n = mean(low["keys"])
    print(f"\n1. Low expiry rate: 5 keys/s expire out of ~{n:,.0f} keys with a TTL")
    print(f"   stale fraction {mean(low['stale_frac']):.2%} vs E/(hz*k) = "
          f"{expected_stale_fraction(5.0):.2%}; a never-read key lingers ~{n / 200:.0f} s "
          f"(N / (hz*k)) after its TTL")
    print("\n2. High expiry rate: 2,000 keys/s expire (TTL 30-90 s)")
    for fast in (False, True):
        h = simulate(300, 2000.0, lambda r: r.uniform(30, 90), measure_from=150,
                     fast_cycles=fast)
        s, cpu = mean(h["stale_frac"]), mean(h["cycle_ms"][1500:]) / 100
        print(f"   {'slow + fast cycles' if fast else 'slow cycle only   '}: ~{mean(h['keys']):,.0f} "
              f"keys, stale fraction {s:.1%}, expiry CPU {cpu:.2%} (E x 1 us / stale = "
              f"{2000 * 1e-6 / s:.2%})")
    lazy = simulate(300, 2000.0, lambda r: r.uniform(30, 90), measure_from=150, active=False)
    print(f"\n3. Lazy expiry only (negative control): stale fraction {lazy['stale_frac'][-1]:.0%} "
          f"at t = 300 s, {lazy['keys'][-1]:,} keys resident: expired keys nobody reads stay "
          f"in memory until something touches them")
    print("\n4. Expiry storm: 500,000 keys written at t = 0 (plus 200 writes/s of other keys)")
    for label, pttl in (("same 60 s TTL     ", 60.0),
                        ("TTL x U(0.8, 1.2) ", lambda r: r.uniform(48, 72))):
        x = storm(500_000, pttl)
        print(f"   {label}: longest single block {x['worst_block_ms']:.1f} ms, "
              f"{x['cycles_at_budget']} slow cycles at the {x['budget_ms']:.0f} ms budget, peak "
              f"main-thread share spent expiring {x['peak_cpu']:.0%} of a 100 ms window")


if __name__ == "__main__":
    main()
