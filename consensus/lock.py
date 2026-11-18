"""
Leases, locks and fencing tokens: why a lock with a timeout is not enough.

A lock service (in real life etcd, ZooKeeper or Chubby, backed by consensus) grants a *lease*:
the lock is yours until it expires, so a crashed holder cannot block everyone forever. But a
holder can be paused (GC, VM migration, page faults, a slow disk) for longer than its lease
without knowing it. It wakes up, still believes it holds the lock, and writes, while someone
else holds the lock too. Checking "is my lease still valid?" right before the write does not
help: the pause can hit between the check and the write.

The fix (Chubby's sequencers, Kleppmann's fencing tokens): every grant carries a number that
increases with every grant, and the *storage* remembers the highest token it has seen and
rejects anything older. The resource protects itself; the lock is only an optimization.

Fencing must cover the whole critical section: if only writes are fenced, a stale holder can
still read, sleep, and then write *before* the new holder's first write raises the bar.

Run:
    python consensus/lock.py
"""
from __future__ import annotations

import random
from typing import List, Optional

from raft import Sim


class LockService:
    """One lock with a lease and a fencing token (think: a key in etcd with a lease and its
    revision number, or a ZooKeeper ephemeral node and its zxid)."""

    def __init__(self, lease_ms: float):
        self.lease_ms = lease_ms
        self.holder: Optional[str] = None
        self.expires = float("-inf")
        self.token = 0

    def acquire(self, client: str, now: float) -> Optional[int]:
        if self.holder is None or now >= self.expires:
            self.token += 1            # monotonically increasing: the fencing token
            self.holder, self.expires = client, now + self.lease_ms
            return self.token
        return None

    def release(self, client: str, token: int) -> None:
        if self.holder == client and self.token == token:
            self.holder = None


class Storage:
    """A shared counter. fencing = "none" | "writes" (check tokens on writes only) | "all"
    (reads and writes both register and check the token)."""

    def __init__(self, fencing: str = "all"):
        self.fencing = fencing
        self.value = 0
        self.max_token = 0
        self.rejected = 0
        self.log: List[str] = []

    def _admit(self, token: int) -> bool:
        if token < self.max_token:
            self.rejected += 1
            return False
        self.max_token = token
        return True

    def read(self, token: int) -> Optional[int]:
        if self.fencing == "all" and not self._admit(token):
            return None
        return self.value

    def write(self, token: int, value: int) -> bool:
        if self.fencing in ("writes", "all") and not self._admit(token):
            return False
        self.value = value
        return True


class Worker:
    """acquire -> read counter -> check lease -> write counter + 1 -> release. Any step may be
    followed by a stop-the-world pause."""

    def __init__(self, name: str, sim: Sim, svc: LockService, store: Storage,
                 rng: random.Random, pause_prob: float, max_pause: float, stats: dict):
        self.name, self.sim, self.svc, self.store, self.rng = name, sim, svc, store, rng
        self.pause_prob, self.max_pause, self.stats = pause_prob, max_pause, stats
        self.token, self.lease_end, self.seen = 0, 0.0, 0

    def start(self) -> None:
        self.sim.after(self.rng.uniform(0, 10), self.acquire)

    def _then(self, fn) -> None:
        delay = self.rng.uniform(1.0, 5.0)   # one network round trip
        if self.rng.random() < self.pause_prob:
            delay += self.rng.uniform(0, self.max_pause)
            self.stats["pauses"] += 1
        self.sim.after(delay, fn)

    def acquire(self) -> None:
        sent = self.sim.now
        token = self.svc.acquire(self.name, sent)
        if token is None:
            self.sim.after(self.rng.uniform(5, 20), self.acquire)
            return
        self.token, self.lease_end = token, sent + self.svc.lease_ms
        self._then(self.read)

    def read(self) -> None:
        value = self.store.read(self.token)
        if value is None:
            return self._finish(fenced=True)
        self.seen = value
        self._then(self.check_lease)

    def check_lease(self) -> None:
        if self.sim.now >= self.lease_end:
            self.stats["expired_before_write"] += 1
            return self._finish()
        self._then(self.write)   # the pause can land right here, after the check

    def write(self) -> None:
        if self.store.write(self.token, self.seen + 1):
            self.stats["acked"] += 1
            self._finish()
        else:
            self._finish(fenced=True)

    def _finish(self, fenced=False) -> None:
        if fenced:
            self.stats["fenced"] += 1
        self.svc.release(self.name, self.token)
        self.sim.after(self.rng.uniform(1, 10), self.acquire)


def simulate(fencing: str, max_pause: float, seed=0, workers=4, lease_ms=1000.0,
             pause_prob=0.05, duration=60_000.0) -> dict:
    """Run workers incrementing a shared counter under a lease lock. Lost updates =
    acknowledged increments that are missing from the final counter."""
    rng = random.Random(seed)
    sim = Sim()
    svc, store = LockService(lease_ms), Storage(fencing)
    stats = {"acked": 0, "fenced": 0, "pauses": 0, "expired_before_write": 0}
    for i in range(workers):
        Worker(f"w{i + 1}", sim, svc, store, random.Random(rng.random()), pause_prob,
               max_pause, stats).start()
    sim.run_until(duration)
    stats["final"] = store.value
    stats["lost"] = stats["acked"] - store.value
    return stats


def gc_pause_story(fencing: str, new_holder_pauses=False) -> List[str]:
    """Kleppmann's scenario, scripted: client1 gets the lock (token 33), reads, and pauses past
    its lease; client2 gets the lock (token 34). In the basic story client2 writes first; with
    new_holder_pauses client2 is itself paused between its read and its write, so the stale
    client1 writes first (the case that fencing only writes misses)."""
    svc, store = LockService(lease_ms=1000.0), Storage(fencing)
    svc.token = 32
    out = []
    t1 = svc.acquire("client1", now=0.0)
    out.append(f"t=   0 ms  client1 acquires the lock: token {t1}, lease until t=1000")
    v1 = store.read(t1)
    out.append(f"t=  10 ms  client1 reads counter = {v1}, then a 1,500 ms GC pause starts")
    t2 = svc.acquire("client2", now=1000.0)
    out.append(f"t=1000 ms  lease expired; client2 acquires the lock: token {t2}")
    v2 = store.read(t2)
    if v2 is None:
        out.append(f"t=1010 ms  client2's read with token {t2} was rejected?!")
        return out

    def client1_writes():
        ok = store.write(t1, v1 + 1)
        outcome = "ACCEPTED" if ok else f"rejected (token {t1} < {store.max_token})"
        out.append(f"t=1510 ms  client1 wakes up, still 'holds' the lock, writes {v1 + 1} "
                   f"with token {t1}: {outcome}")
        return ok

    if new_holder_pauses:
        out.append(f"t=1010 ms  client2 reads {v2}, then pauses for 600 ms before writing")
        ok1 = client1_writes()
        ok2 = store.write(t2, v2 + 1)
        out.append(f"t=1610 ms  client2 writes {v2 + 1} with token {t2}: "
                   f"{'accepted' if ok2 else 'rejected'}")
    else:
        ok2 = store.write(t2, v2 + 1)
        out.append(f"t=1010 ms  client2 reads {v2}, writes {v2 + 1} with token {t2}: "
                   f"{'accepted' if ok2 else 'rejected'}")
        ok1 = client1_writes()
    acked = int(ok1) + int(ok2)
    verdict = "one acknowledged update LOST" if store.value != acked else \
        "correct: client1 learns it lost the lock and retries"
    out.append(f"           final counter = {store.value}, acknowledged increments = {acked} "
               f"-> {verdict}")
    return out


def main():
    stories = [("none", False), ("all", False), ("writes", True), ("all", True)]
    for fencing, second in stories:
        title = " (client2 also pauses)" if second else ""
        print(f"GC-pause story, fencing={fencing}{title}:")
        for line in gc_pause_story(fencing, second):
            print("  " + line)
        print()
    print("4 workers, 60 s, lease 1,000 ms, 10% of steps followed by a pause of U(0, max) ms:")
    print(f"  {'max pause':>10s} {'fencing':>8s} {'acked':>6s} {'final':>6s} {'lost':>5s} "
          f"{'fenced':>7s}")
    for max_pause in (500.0, 1500.0, 3000.0):
        for fencing in ("none", "writes", "all"):
            s = simulate(fencing, max_pause, pause_prob=0.1)
            print(f"  {max_pause:10.0f} {fencing:>8s} {s['acked']:6d} {s['final']:6d} "
                  f"{s['lost']:5d} {s['fenced']:7d}")


if __name__ == "__main__":
    main()
