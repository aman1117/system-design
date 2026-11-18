"""
Point quadtree from scratch: a spatial index that adapts to density. Cells split only where
there are many points, so Manhattan gets tiny cells and the desert one big one.

Builds:
  - QuadTree(bounds, capacity, max_depth): insert(), remove(), split on overflow
  - range_rect() and range_circle(): descend only into children that intersect the query
  - knn(): best-first search with a priority queue keyed by the minimum possible distance
    from the query to each node's rectangle (an exact k-nearest-neighbour search)
  - stats(): node count, depth and leaf occupancy, to compare with a fixed grid/geohash

Coordinates are planar (x, y) in km, e.g. a city projected onto a local tangent plane: for
radii of a few km the curvature error is negligible, and it keeps the geometry readable.

Key idea: a geohash is a quadtree of FIXED depth (every cell splits whether or not it holds
points); a quadtree splits on demand, so every leaf holds at most `capacity` points.

Run:
    python search_geo/quadtree.py
"""
from __future__ import annotations

import heapq
import math
import random
from typing import Dict, List, Optional, Tuple

Rect = Tuple[float, float, float, float]          # (x0, y0, x1, y1), half-open [x0, x1)


def min_dist_to_rect(x: float, y: float, r: Rect) -> float:
    dx = max(r[0] - x, 0.0, x - r[2])
    dy = max(r[1] - y, 0.0, y - r[3])
    return math.hypot(dx, dy)


def rects_intersect(a: Rect, b: Rect) -> bool:
    return a[0] <= b[2] and b[0] <= a[2] and a[1] <= b[3] and b[1] <= a[3]


class QNode:
    __slots__ = ("rect", "depth", "points", "children")

    def __init__(self, rect: Rect, depth: int):
        self.rect, self.depth = rect, depth
        self.points: Optional[Dict[int, Tuple[float, float]]] = {}
        self.children: Optional[List["QNode"]] = None

    def child_for(self, x: float, y: float) -> "QNode":
        x0, y0, x1, y1 = self.rect
        mx, my = (x0 + x1) / 2, (y0 + y1) / 2
        return self.children[(1 if x >= mx else 0) + (2 if y >= my else 0)]


class QuadTree:
    def __init__(self, rect: Rect, capacity: int = 8, max_depth: int = 16):
        self.root = QNode(rect, 0)
        self.capacity, self.max_depth = capacity, max_depth
        self.where: Dict[int, Tuple[float, float]] = {}

    def insert(self, pid: int, x: float, y: float) -> None:
        if pid in self.where:
            self.remove(pid)
        node = self.root
        while node.children is not None:
            node = node.child_for(x, y)
        node.points[pid] = (x, y)
        self.where[pid] = (x, y)
        if len(node.points) > self.capacity and node.depth < self.max_depth:
            self._split(node)

    def _split(self, node: QNode) -> None:
        x0, y0, x1, y1 = node.rect
        mx, my = (x0 + x1) / 2, (y0 + y1) / 2
        d = node.depth + 1
        node.children = [QNode((x0, y0, mx, my), d), QNode((mx, y0, x1, my), d),
                         QNode((x0, my, mx, y1), d), QNode((mx, my, x1, y1), d)]
        pts, node.points = node.points, None
        for pid, (x, y) in pts.items():
            child = node.child_for(x, y)
            child.points[pid] = (x, y)
        for child in node.children:            # all points may land in one child: recurse
            if len(child.points) > self.capacity and child.depth < self.max_depth:
                self._split(child)

    def remove(self, pid: int) -> None:
        """Delete a point. (Real implementations also merge 4 near-empty siblings back;
        we leave the leaves split, which keeps queries correct.)"""
        x, y = self.where.pop(pid)
        node = self.root
        while node.children is not None:
            node = node.child_for(x, y)
        del node.points[pid]

    def range_rect(self, q: Rect) -> Tuple[List[int], int]:
        """Ids of points inside q (inclusive). Returns (ids, nodes visited)."""
        out, visited, stack = [], 0, [self.root]
        while stack:
            node = stack.pop()
            visited += 1
            if not rects_intersect(node.rect, q):
                continue
            if node.children is not None:
                stack.extend(node.children)
            else:
                out.extend(pid for pid, (x, y) in node.points.items()
                           if q[0] <= x <= q[2] and q[1] <= y <= q[3])
        return sorted(out), visited

    def range_circle(self, cx: float, cy: float, r: float) -> Tuple[List[int], int]:
        out, visited, stack = [], 0, [self.root]
        while stack:
            node = stack.pop()
            visited += 1
            if min_dist_to_rect(cx, cy, node.rect) > r:
                continue
            if node.children is not None:
                stack.extend(node.children)
            else:
                out.extend(pid for pid, (x, y) in node.points.items()
                           if math.hypot(x - cx, y - cy) <= r)
        return sorted(out), visited

    def knn(self, qx: float, qy: float, k: int) -> Tuple[List[Tuple[int, float]], int]:
        """Best-first search. The heap holds nodes (keyed by the closest their rectangle can
        be) and points (keyed by their true distance). A point popped before any node with a
        smaller key is provably one of the nearest: nothing unexplored can be closer.
        Ties: nodes before points at equal distance, points by id. Returns (hits, pops)."""
        heap: list = [(0.0, 0, 0, self.root)]
        out: List[Tuple[int, float]] = []
        counter, pops = 1, 0
        while heap and len(out) < k:
            dist, kind, key, item = heapq.heappop(heap)
            pops += 1
            if kind == 1:
                out.append((key, dist))
            elif item.children is not None:
                for child in item.children:
                    heapq.heappush(heap, (min_dist_to_rect(qx, qy, child.rect), 0, counter,
                                          child))
                    counter += 1
            else:
                for pid, (x, y) in item.points.items():
                    heapq.heappush(heap, (math.hypot(x - qx, y - qy), 1, pid, None))
        return out, pops

    def leaves(self) -> List[QNode]:
        out, stack = [], [self.root]
        while stack:
            n = stack.pop()
            if n.children is None:
                out.append(n)
            else:
                stack.extend(n.children)
        return out

    def stats(self) -> Tuple[int, int, int]:
        """(total nodes, leaves, max depth)."""
        leaves = self.leaves()
        nodes = 0
        stack = [self.root]
        while stack:
            n = stack.pop()
            nodes += 1
            if n.children is not None:
                stack.extend(n.children)
        return nodes, len(leaves), max(l.depth for l in leaves)


def clustered_points(n: int, size: float = 100.0, seed: int = 0,
                     n_clusters: int = 6) -> Dict[int, Tuple[float, float]]:
    """A 'city': 80% of points in Gaussian clusters (downtowns), 20% uniform (suburbs)."""
    rng = random.Random(seed)
    centers = [(rng.uniform(15, size - 15), rng.uniform(15, size - 15), rng.uniform(1.5, 6))
               for _ in range(n_clusters)]
    pts = {}
    for pid in range(n):
        if rng.random() < 0.8:
            cx, cy, s = rng.choice(centers)
            x, y = rng.gauss(cx, s), rng.gauss(cy, s)
        else:
            x, y = rng.uniform(0, size), rng.uniform(0, size)
        pts[pid] = (min(max(x, 0.0), size - 1e-9), min(max(y, 0.0), size - 1e-9))
    return pts


def main() -> None:
    pts = clustered_points(20000, seed=1)
    tree = QuadTree((0.0, 0.0, 100.0, 100.0), capacity=16)
    for pid, (x, y) in pts.items():
        tree.insert(pid, x, y)
    nodes, leaves, depth = tree.stats()
    print("1. 20,000 clustered points in a 100 x 100 km city, capacity 16")
    print(f"   {nodes:,} nodes, {leaves:,} leaves, max depth {depth} "
          f"(smallest cell {100 / 2 ** depth * 1000:.0f} m wide)")
    occ = [len(l.points) for l in tree.leaves()]
    print(f"   leaf occupancy: mean {sum(occ) / len(occ):.1f}, empty leaves "
          f"{sum(1 for o in occ if o == 0):,}")
    side = 100 / 2 ** 6
    grid_counts: Dict[Tuple[int, int], int] = {}
    for x, y in pts.values():
        key = (int(x / side), int(y / side))
        grid_counts[key] = grid_counts.get(key, 0) + 1
    print(f"   a fixed 64 x 64 grid instead: {4096 - len(grid_counts):,} empty cells, fullest "
          f"cell {max(grid_counts.values())} points")

    print("\n2. Queries")
    ids, visited = tree.range_circle(50.0, 50.0, 3.0)
    print(f"   circle r=3 km at (50, 50): {len(ids)} points, {visited} nodes visited")
    cx, cy = pts[0]
    hits, pops = tree.knn(cx, cy, 5)
    print(f"   5 nearest to point 0 at ({cx:.2f}, {cy:.2f}): "
          f"{[(pid, round(d, 3)) for pid, d in hits]}, {pops} heap pops")


if __name__ == "__main__":
    main()
