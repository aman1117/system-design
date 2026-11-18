"""
A consistent-hash ring, step by step in the terminal: nodes become points (tokens) on a circle,
keys walk clockwise to the next token, a node joins and steals only the keys just before its
tokens, a node leaves and hands its keys to its successors. Then the same events under mod-N,
where almost every key moves.

What to watch: the set of keys that changes owner. On the ring it is exactly the keys that sit
on the arcs the new node took over; with mod-N it is nearly everything.

Run:
    python partitioning/ring_visual.py             (press Enter between steps)
    python partitioning/ring_visual.py --no-pause
"""
from __future__ import annotations

import math
import sys
from typing import Dict, List, Sequence, Tuple

from hashing import HashRing, ModN, h64

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv
KEYS = ["alice", "bob", "carol", "dave", "erin", "frank", "grace", "heidi", "ivan", "judy",
        "mallory", "niaj", "olivia", "peggy"]
VNODES = 2


def pause() -> None:
    if PAUSE:
        input("  [Enter] ")


def angle(h: int) -> float:
    return h / float(1 << 64) * 360.0


def draw_ring(ring: HashRing, keys: Sequence[str]) -> None:
    """Tokens (A1, B2, ...) on the outer circle, keys (a, b, ...) on the inner circle;
    0 degrees is at the top and positions increase clockwise."""
    rows, cols, r_out, r_in = 21, 61, 9.0, 5.5
    grid = [[" "] * cols for _ in range(rows)]
    cy, cx = rows // 2, cols // 2

    def put(deg: float, radius: float, text: str) -> None:
        rad = math.radians(deg)
        y = int(round(cy - radius * math.cos(rad)))
        x = int(round(cx + 2.0 * radius * math.sin(rad)))
        for i, ch in enumerate(text):
            if 0 <= x + i < cols:
                grid[y][x + i] = ch

    for d in range(0, 360, 4):
        put(d, r_out, ".")
    for t, o in zip(ring.tokens, ring.owners):
        idx = sorted(tt for tt, oo in zip(ring.tokens, ring.owners) if oo == o).index(t) + 1
        put(angle(t), r_out, f"{o}{idx}")
    for i, k in enumerate(keys):
        put(angle(h64(k)), r_in, chr(ord("a") + i))
    put(0, 0, "+")
    for line in grid:
        print("    " + "".join(line).rstrip())


def owner_table(ring: HashRing, keys: Sequence[str]) -> Dict[str, str]:
    return {k: ring.lookup(k) for k in keys}


def print_tokens(ring: HashRing) -> None:
    parts = []
    for t, o in zip(ring.tokens, ring.owners):
        parts.append(f"{o}@{angle(t):5.1f}")
    print("  tokens clockwise: " + "  ".join(parts))


def print_keys(owners: Dict[str, str], before: Dict[str, str] = None) -> None:
    for i, (k, o) in enumerate(owners.items()):
        mark = ""
        if before is not None and before[k] != o:
            mark = f"   <- moved from {before[k]}"
        print(f"    ({chr(ord('a') + i)}) {k:<8} at {angle(h64(k)):5.1f} deg -> node {o}{mark}")


def step(n: int, title: str) -> None:
    print(f"\n{'=' * 78}\nStep {n}. {title}\n{'=' * 78}")


def moved(a: Dict[str, str], b: Dict[str, str]) -> List[Tuple[str, str, str]]:
    return [(k, a[k], b[k]) for k in a if a[k] != b[k]]


def main() -> None:
    ring = HashRing(["A", "B", "C"], vnodes=VNODES)
    step(1, f"Three nodes, {VNODES} virtual nodes (tokens) each, hashed onto a 0-360 deg circle")
    print("  token position = blake2b(node + '#vn' + i) scaled to degrees")
    print_tokens(ring)
    draw_ring(ring, [])
    pause()

    step(2, "Place the keys: hash each key, walk clockwise to the next token")
    owners = owner_table(ring, KEYS)
    draw_ring(ring, KEYS)
    print_keys(owners)
    counts = {n: list(owners.values()).count(n) for n in "ABC"}
    print(f"  keys per node: {counts}  (only {VNODES} tokens each: lumpy; more vnodes -> even)")
    pause()

    step(3, "Node D joins: it inserts its tokens and takes the arcs just before them")
    ring.add("D")
    print_tokens(ring)
    after = owner_table(ring, KEYS)
    draw_ring(ring, KEYS)
    print_keys(after, owners)
    mv = moved(owners, after)
    print(f"  {len(mv)} of {len(KEYS)} keys moved, every one of them TO D "
          f"(ideal share 1/4 = {len(KEYS) / 4:.1f} keys)")
    pause()

    step(4, "The same join under mod-N: owner = hash(key) mod N, N goes 3 -> 4")
    m3, m4 = ModN(["A", "B", "C"]), ModN(["A", "B", "C", "D"])
    a3 = {k: m3.lookup(k) for k in KEYS}
    a4 = {k: m4.lookup(k) for k in KEYS}
    for k in KEYS:
        flag = "   <- moved" if a3[k] != a4[k] else ""
        print(f"    {k:<8} h mod 3 = {h64(k) % 3} -> {a3[k]}   h mod 4 = {h64(k) % 4} -> "
              f"{a4[k]}{flag}")
    big = [f"user:{i}" for i in range(10000)]
    frac = sum(1 for k in big if m3.lookup(k) != m4.lookup(k)) / len(big)
    print(f"  {len(moved(a3, a4))} of {len(KEYS)} moved here; over 10,000 keys {frac:.1%} moved "
          f"(theory 3/4 = 75%), and most moves are between OLD nodes: pure waste")
    pause()

    step(5, "Node B leaves: its tokens disappear, each of its keys goes to the next token")
    before = owner_table(ring, KEYS)
    ring.remove("B")
    print_tokens(ring)
    after = owner_table(ring, KEYS)
    draw_ring(ring, KEYS)
    print_keys(after, before)
    mv = moved(before, after)
    receivers = sorted(set(b for _, _, b in mv))
    print(f"  {len(mv)} keys moved, all of them B's, to {receivers}. With only {VNODES} tokens "
          f"per node a leaving node can dump ALL its load on one neighbour.")
    big = [f"user:{i}" for i in range(10000)]
    names = [f"n{i}" for i in range(10)]
    for v in (2, 100):
        r = HashRing(names, v)
        b = {k: r.lookup(k) for k in big}
        r.remove("n3")
        got: Dict[str, int] = {}
        for k in big:
            if b[k] == "n3":
                got[r.lookup(k)] = got.get(r.lookup(k), 0) + 1
        top = max(got.values()) / sum(got.values())
        print(f"    10 nodes, vnodes={v:<3}: n3's {sum(got.values()):,} keys go to {len(got)} "
              f"nodes; the biggest receiver gets {top:.0%} of them")
    pause()

    step(6, "Why virtual nodes: share of the circle per node (4 nodes, averaged over 50 rings)")
    for v in (1, 8, 64, 512):
        sq, worst = [], []
        for s in range(50):
            share = HashRing([f"r{s}-{x}" for x in "ACDE"], v).ownership().values()
            sq.extend((x - 0.25) ** 2 for x in share)
            worst.append(max(share) * 4)
        cv = math.sqrt(sum(sq) / len(sq)) / 0.25
        print(f"    vnodes={v:<4} std/mean = {cv:.3f} (theory sqrt(3/(4v+1)) = "
              f"{math.sqrt(3 / (4 * v + 1)):.3f}), average max/mean = {sum(worst) / 50:.2f}")
    print("  8x more tokens per step cuts the spread by sqrt(8) = 2.8x per step")


if __name__ == "__main__":
    main()
