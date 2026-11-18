"""
Space-filling curves from scratch: Z-order (what geohash is) vs Hilbert (what S2 uses).

Both map a 2^n x 2^n grid of cells to the numbers 0 .. 4^n - 1 so that a 2-D index becomes
a 1-D key a B-tree or LSM can sort. The difference is locality:
  - z_index(): interleave the bits of x and y. Simple, but the curve makes long jumps (from
    the end of one quadrant to the start of the next), so a small query box can be split
    into many separate key ranges.
  - hilbert_index() / hilbert_xy(): the Hilbert curve; consecutive numbers are ALWAYS
    adjacent cells, so query boxes break into fewer, longer key ranges.
  - ranges_for_rect(): how many contiguous 1-D key ranges a rectangle query needs on each
    curve (each range = one index seek).

Key idea: a spatial index on a 1-D store pays one seek per key range, so the curve with
better locality needs fewer seeks for the same area.

Run:
    python search_geo/space_curves.py
"""
from __future__ import annotations

import random
from typing import Callable, List, Tuple


def z_index(x: int, y: int, order: int) -> int:
    """Morton code: bit i of x goes to bit 2i, bit i of y to bit 2i+1."""
    d = 0
    for i in range(order):
        d |= ((x >> i) & 1) << (2 * i)
        d |= ((y >> i) & 1) << (2 * i + 1)
    return d


def z_xy(d: int, order: int) -> Tuple[int, int]:
    x = y = 0
    for i in range(order):
        x |= ((d >> (2 * i)) & 1) << i
        y |= ((d >> (2 * i + 1)) & 1) << i
    return x, y


def hilbert_index(x: int, y: int, order: int) -> int:
    """Classic iterative xy -> d: at each level pick the quadrant, add its offset, and
    rotate/flip the coordinates so the sub-curve has the canonical orientation."""
    n = 1 << order
    d = 0
    s = n >> 1
    while s > 0:
        rx = 1 if (x & s) else 0
        ry = 1 if (y & s) else 0
        d += s * s * ((3 * rx) ^ ry)
        if ry == 0:
            if rx == 1:
                x, y = n - 1 - x, n - 1 - y
            x, y = y, x
        s >>= 1
    return d


def hilbert_xy(d: int, order: int) -> Tuple[int, int]:
    """d -> (x, y), the inverse of hilbert_index."""
    x = y = 0
    t = d
    s = 1
    n = 1 << order
    while s < n:
        rx = 1 & (t // 2)
        ry = 1 & (t ^ rx)
        if ry == 0:
            if rx == 1:
                x, y = s - 1 - x, s - 1 - y
            x, y = y, x
        x += s * rx
        y += s * ry
        t //= 4
        s *= 2
    return x, y


def ranges_for_rect(index: Callable[[int, int, int], int], x0: int, y0: int, x1: int,
                    y1: int, order: int) -> int:
    """Number of maximal runs of consecutive curve positions covering the cells of the
    inclusive rectangle [x0, x1] x [y0, y1]."""
    ds = sorted(index(x, y, order) for x in range(x0, x1 + 1) for y in range(y0, y1 + 1))
    return 1 + sum(1 for a, b in zip(ds, ds[1:]) if b != a + 1)


def mean_ranges(index: Callable[[int, int, int], int], order: int, side: int,
                trials: int = 200, seed: int = 0) -> float:
    rng = random.Random(seed)
    n = 1 << order
    total = 0
    for _ in range(trials):
        x0, y0 = rng.randrange(0, n - side + 1), rng.randrange(0, n - side + 1)
        total += ranges_for_rect(index, x0, y0, x0 + side - 1, y0 + side - 1, order)
    return total / trials


def path(index_to_xy: Callable[[int, int], Tuple[int, int]], order: int) -> List[Tuple[int, int]]:
    return [index_to_xy(d, order) for d in range(4 ** order)]


def max_jump(order: int, xy: Callable[[int, int], Tuple[int, int]]) -> Tuple[int, int]:
    """(number of non-adjacent consecutive pairs, largest Manhattan jump) along a curve."""
    pts = path(xy, order)
    jumps = [abs(a[0] - b[0]) + abs(a[1] - b[1]) for a, b in zip(pts, pts[1:])]
    return sum(1 for j in jumps if j != 1), max(jumps)


def main() -> None:
    order = 3
    print(f"1. The two curves on an {1 << order} x {1 << order} grid (cell -> position)")
    for name, fn in (("Z-order", z_index), ("Hilbert", hilbert_index)):
        print(f"   {name}:")
        for y in range((1 << order) - 1, -1, -1):
            print("     " + " ".join(f"{fn(x, y, order):>2}" for x in range(1 << order)))
    for name, xy in (("Z-order", z_xy), ("Hilbert", hilbert_xy)):
        bad, worst = max_jump(6, xy)
        print(f"   {name} on 64 x 64: {bad} of 4,095 steps jump to a non-adjacent cell, "
              f"longest jump {worst} cells")

    print("\n2. Key ranges needed to cover a random square query on a 64 x 64 grid")
    print("   side   Z-order   Hilbert")
    for side in (2, 4, 8, 16):
        print(f"   {side:>4} {mean_ranges(z_index, 6, side):>9.1f} "
              f"{mean_ranges(hilbert_index, 6, side):>9.1f}")


if __name__ == "__main__":
    main()
