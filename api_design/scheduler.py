"""
A tiny deterministic scheduler for interleaving concurrent requests, so races are reproducible.

Real servers run handlers on threads; a race happens when two handlers interleave between a
read and a write. Threads make that non-deterministic, so tests either miss the race or flake.
Here every "concurrent" actor is a Python generator, and every `yield` is a point where the
scheduler may switch to another actor. A seeded RNG picks who runs next, so a seed IS an
interleaving: the same seed reproduces the same race, a different seed explores another.

    def client(server):
        resp = yield from server.handle(request)   # may be preempted at each yield inside
        ...

    sched = Scheduler(seed=7)
    sched.spawn(client(server)); sched.spawn(client(server))
    sched.run()

`sched.now` counts steps, which we use as simulated time (lock timeouts, TTLs, backoff).

Run:
    python api_design/scheduler.py
"""
from __future__ import annotations

import random
from typing import Generator, List


class Scheduler:
    """Run generators one step at a time in a seeded random order."""

    def __init__(self, seed: int = 0):
        self.rng = random.Random(seed)
        self.tasks: List[Generator] = []
        self.now = 0

    def spawn(self, gen: Generator) -> None:
        self.tasks.append(gen)

    def run(self, max_steps: int = 1_000_000) -> int:
        while self.tasks and self.now < max_steps:
            i = self.rng.randrange(len(self.tasks))
            self.now += 1
            try:
                next(self.tasks[i])
            except StopIteration:
                self.tasks.pop(i)
        return self.now


def sleep(steps: int):
    """`yield from sleep(n)`: give up the CPU n times (simulated waiting)."""
    for _ in range(steps):
        yield


if __name__ == "__main__":
    log = []

    def worker(name, n):
        for i in range(n):
            log.append(f"{name}{i}")
            yield

    for seed in (1, 2):
        log.clear()
        s = Scheduler(seed)
        s.spawn(worker("a", 4))
        s.spawn(worker("b", 4))
        s.run()
        print(f"seed {seed}: interleaving {' '.join(log)}")
