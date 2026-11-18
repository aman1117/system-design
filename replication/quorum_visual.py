"""
Step-by-step walkthrough of a Dynamo-style quorum, message by message: a write with W=2 while a
home node is down (sloppy quorum + hint), the hinted handoff when it comes back, a replica
that misses a write, and a read with R=2 that repairs it.

Every line is a real message in leaderless.Cluster's simulated network (times in ms), so what
you see is exactly what replication_check.py tests.

Run:
    python replication/quorum_visual.py              press Enter between steps
    python replication/quorum_visual.py --no-pause   print everything at once
"""
from __future__ import annotations

import sys

from leaderless import Cluster, context_of

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv
KEY = "cart:alice"


def pause():
    if PAUSE:
        input("  [Enter] ")


def step(n: int, title: str):
    print()
    print("━" * 78)
    print(f" Step {n}. {title}")
    print("━" * 78)


def trace(now: float, msg: str):
    print(f"  t={now:7.2f} ms  {msg}")


def table(c: Cluster):
    home = c.home(KEY)
    print("  ┌──────┬──────┬──────────┬──────────────────────────────┬─────────────────┐")
    print("  │ node │ up?  │ role     │ data for cart:alice          │ hints held      │")
    print("  ├──────┼──────┼──────────┼──────────────────────────────┼─────────────────┤")
    for n in c.nodes:
        role = f"home #{home.index(n) + 1}" if n in home else "-"
        data = ", ".join(repr(v) for v in n.data.get(KEY, [])) or "-"
        hints = ", ".join(f"for {i.name}" for i, _ in n.hints) or "-"
        print(f"  │  {n.name:<3} │ {'yes' if n.up else 'DOWN':<4} │ {role:<8} │ {data:<28} │ "
              f"{hints:<15} │")
    print("  └──────┴──────┴──────────┴──────────────────────────────┴─────────────────┘")


def main():
    c = Cluster(n_nodes=5, N=3, R=2, W=2, seed=2, trace=trace)
    home = c.home(KEY)
    a, b, x = home
    step(1, "The ring: where does cart:alice live?")
    print(f"  5 nodes, 16 virtual nodes each. hash('{KEY}') lands on the ring; walking")
    print(f"  clockwise, the first N=3 distinct nodes are its home: {home}.")
    print(f"  Quorums: W=2 acks for a write, R=2 replies for a read, R + W = 4 > N = 3,")
    print(f"  so every read quorum overlaps every write quorum in at least one node.")
    walk = c.ring_walk(KEY)
    print(f"  Full clockwise order: {walk}  (the nodes after the home set are the fallbacks)")
    table(c)
    pause()

    step(2, f"Node {x.name} crashes; a client writes ['book'] with W=2 (sloppy quorum)")
    x.up = False
    print(f"  The coordinator knows {x.name} is down, so it sends {x.name}'s copy to the next")
    print(f"  healthy node clockwise, tagged with a hint. The write returns after 2 acks;")
    print(f"  the third message is still in flight when the client hears OK.\n")
    ok, v1 = c.put(KEY, ["book"])
    c.sim.run_for(10.0)
    table(c)
    pause()

    step(3, f"{x.name} recovers: hinted handoff")
    x.up = True
    print(f"  Every 50 ms each node checks its hints. The holder sends the data to {x.name},")
    print(f"  waits for the ack, then deletes its own temporary copy.\n")
    c.sim.run_for(60.0)
    table(c)
    pause()

    step(4, f"{b.name} is down while the client adds a pen (strict quorum this time)")
    b.up = False
    print(f"  W=2 is still reachable ({a.name} and {x.name}), so the write succeeds. No hint is")
    print(f"  kept (sloppy=False), so when {b.name} comes back it is silently stale.\n")
    c.put(KEY, ["book", "pen"], context_of([v1]), sloppy=False)
    c.sim.run_for(10.0)
    b.up = True
    table(c)
    pause()

    step(5, "A read with R=2 and read repair")
    print("  The coordinator asks all 3 home nodes and answers after the first 2 replies.")
    print("  It merges what it got (newer vector clocks dominate older ones) and sends the")
    print("  newest version to any replica that replied with something older, even late.\n")
    _, got = c.get(KEY)
    c.sim.run_for(10.0)
    print(f"\n  The client sees: {got}")
    table(c)
    print(f"\n  {c.messages} messages in total. Every replica converged without a leader:")
    print("  hinted handoff fixed the short outage, read repair fixed the missed write, and")
    print("  Merkle anti-entropy (merkle.py) would catch keys that nobody reads.")


if __name__ == "__main__":
    main()
