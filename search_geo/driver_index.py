"""
Moving objects from scratch: an in-memory grid index of driver locations that absorbs a
location update every few seconds per driver and still answers "nearest drivers" fast.

Builds:
  - GridIndex(cell_km): cell -> set of driver ids, plus driver -> (x, y, cell). update()
    moves a driver between cell sets only when it crosses a cell edge; most updates just
    overwrite a position in place.
  - radius(): scan only the cells that intersect the circle, then filter by exact distance
  - knn(): ring search: look at the driver's own cell, then the ring of cells around it,
    then the next ring..., and stop as soon as the k-th best distance found is no larger than
    the closest any unvisited ring could be
  - simulate(): drivers moving at speed v with an update every dt seconds on a wrap-around
    (torus) city; counts how many updates change cell vs the closed form
        P(cross) = 4s / (pi c) - s^2 / (pi c^2),   s = v * dt = step length, c = cell size

Key idea: for points that move constantly, index structure churn is the cost. A fixed grid
(or geohash/H3 cells) makes an update O(1) and a cell change a remove + add of one id; a
tree that rebalances on every move would be far more expensive.

Run:
    python search_geo/driver_index.py
"""
from __future__ import annotations

import math
import random
from typing import Dict, List, Set, Tuple

Cell = Tuple[int, int]


class GridIndex:
    def __init__(self, cell_km: float):
        self.c = cell_km
        self.cells: Dict[Cell, Set[int]] = {}
        self.pos: Dict[int, Tuple[float, float, Cell]] = {}
        self.updates = 0
        self.cell_changes = 0

    def cell_of(self, x: float, y: float) -> Cell:
        return (math.floor(x / self.c), math.floor(y / self.c))

    def update(self, did: int, x: float, y: float) -> None:
        cell = self.cell_of(x, y)
        old = self.pos.get(did)
        self.updates += 1
        if old is not None and old[2] != cell:
            self.cell_changes += 1
            bucket = self.cells[old[2]]
            bucket.discard(did)
            if not bucket:
                del self.cells[old[2]]
        if old is None or old[2] != cell:
            self.cells.setdefault(cell, set()).add(did)
        self.pos[did] = (x, y, cell)

    def remove(self, did: int) -> None:
        x, y, cell = self.pos.pop(did)
        self.cells[cell].discard(did)
        if not self.cells[cell]:
            del self.cells[cell]

    def _cell_min_dist(self, x: float, y: float, cell: Cell) -> float:
        x0, y0 = cell[0] * self.c, cell[1] * self.c
        dx = max(x0 - x, 0.0, x - (x0 + self.c))
        dy = max(y0 - y, 0.0, y - (y0 + self.c))
        return math.hypot(dx, dy)

    def radius(self, x: float, y: float, r: float) -> Tuple[List[int], int]:
        """Returns (ids within r, drivers examined)."""
        i0, j0 = self.cell_of(x - r, y - r)
        i1, j1 = self.cell_of(x + r, y + r)
        out, examined = [], 0
        for i in range(i0, i1 + 1):
            for j in range(j0, j1 + 1):
                bucket = self.cells.get((i, j))
                if not bucket or self._cell_min_dist(x, y, (i, j)) > r:
                    continue
                for did in bucket:
                    examined += 1
                    px, py, _ = self.pos[did]
                    if math.hypot(px - x, py - y) <= r:
                        out.append(did)
        return sorted(out), examined

    def knn(self, x: float, y: float, k: int, max_ring: int = 10_000) -> Tuple[List[Tuple[int, float]], int]:
        """Ring search. After rings 0..R, every unvisited driver lies outside the
        (2R+1) x (2R+1) block of cells, so it is at least `edge` away (distance from the query
        to the block's nearest side). Stop when the k-th best is within that bound.
        Returns (hits sorted by (distance, id), rings scanned)."""
        ci, cj = self.cell_of(x, y)
        found: List[Tuple[float, int]] = []
        total = len(self.pos)
        seen = 0
        for ring in range(max_ring + 1):
            for i in range(ci - ring, ci + ring + 1):
                for j in range(cj - ring, cj + ring + 1):
                    if max(abs(i - ci), abs(j - cj)) != ring:
                        continue
                    for did in self.cells.get((i, j), ()):
                        px, py, _ = self.pos[did]
                        found.append((math.hypot(px - x, py - y), did))
                        seen += 1
            found.sort()
            edge = min(x - (ci - ring) * self.c, (ci + ring + 1) * self.c - x,
                       y - (cj - ring) * self.c, (cj + ring + 1) * self.c - y)
            if (len(found) >= k and found[k - 1][0] < edge) or seen == total:
                return [(did, d) for d, did in found[:k]], ring + 1
        return [(did, d) for d, did in found[:k]], max_ring + 1


def p_cross_formula(step: float, cell: float) -> float:
    """Probability that a step of length s in a uniformly random direction, from a uniformly
    random point of a c x c cell, ends in another cell (valid for s <= c):
    P(cross x) = s|cos t|/c, P(cross y) = s|sin t|/c, minus the overlap; average over t."""
    return 4 * step / (math.pi * cell) - step ** 2 / (math.pi * cell ** 2)


def simulate(n_drivers: int, cell_km: float, speed_mps: float = 10.0, dt_s: float = 4.0,
             ticks: int = 20, city_km: float = 50.0, seed: int = 0) -> GridIndex:
    """Each driver keeps a heading (with a little random turning) and reports its position
    every dt seconds; the city wraps around (a torus) so density stays uniform."""
    rng = random.Random(seed)
    grid = GridIndex(cell_km)
    state = {}
    for d in range(n_drivers):
        x, y, h = rng.uniform(0, city_km), rng.uniform(0, city_km), rng.uniform(0, 2 * math.pi)
        state[d] = [x, y, h]
        grid.update(d, x, y)
    grid.updates = grid.cell_changes = 0
    step = speed_mps * dt_s / 1000.0
    for _ in range(ticks):
        for d, s in state.items():
            s[2] += rng.gauss(0.0, 0.3)
            s[0] = (s[0] + step * math.cos(s[2])) % city_km
            s[1] = (s[1] + step * math.sin(s[2])) % city_km
            grid.update(d, s[0], s[1])
    return grid


def main() -> None:
    print("1. Update churn: 5,000 drivers, 10 m/s, one update every 4 s (step 40 m)")
    print("   cell size   cell changes / update   formula")
    for c in (0.1, 0.25, 0.5, 1.0, 2.0):
        g = simulate(5000, c, ticks=10, city_km=50.0, seed=1)
        print(f"   {c * 1000:>6.0f} m   {g.cell_changes / g.updates:>16.3f}   "
              f"{p_cross_formula(0.04, c):>12.3f}")

    print("\n2. Fleet-scale arithmetic")
    drivers, dt = 1_000_000, 4.0
    writes = drivers / dt
    p = p_cross_formula(0.04, 0.5)
    print(f"   {drivers:,} active drivers / {dt:.0f} s = {writes:,.0f} location writes/s; with "
          f"500 m cells only {p:.1%} move between cells = {writes * p:,.0f} set moves/s")
    print(f"   memory: {drivers:,} x ~64 B (id, x, y, cell, timestamp) = "
          f"{drivers * 64 / 1e6:.0f} MB: one machine holds a whole country's drivers")

    print("\n3. Queries on 20,000 drivers in a 50 x 50 km city, 500 m cells")
    g = simulate(20000, 0.5, ticks=3, city_km=50.0, seed=2)
    ids, examined = g.radius(25.0, 25.0, 1.0)
    print(f"   radius 1 km: {len(ids)} drivers, examined {examined} (all drivers: 20,000)")
    hits, rings = g.knn(25.0, 25.0, 5)
    print(f"   5 nearest: {[(d, round(dist, 3)) for d, dist in hits]} after {rings} ring(s)")


if __name__ == "__main__":
    main()
