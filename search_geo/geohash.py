"""
Geohash from scratch: turn (latitude, longitude) into a short string whose shared prefix
means "nearby", so a plain sorted key-value store (B-tree, LSM, Redis sorted set) can answer
"what is near me?".

Builds:
  - encode() / encode_trace(): binary search on longitude and latitude alternately, one bit
    per halving, bits interleaved (lng first), 5 bits per base-32 character
  - decode() / bbox(): the cell a geohash names, and the error bound of its centre
  - cell_size_m(): the precision table (length 5 ~ 4.9 x 4.9 km, length 6 ~ 1.2 x 0.61 km)
  - neighbor() / neighbors(): the 8 surrounding cells, with longitude wrap-around (+-180)
  - cover_circle(): every cell at a precision that intersects a circle (exact superset)
  - nearby_3x3(): pick the finest precision where a circle fits in 3x3 cells, return them
  - GeohashIndex: points stored under 12-char geohash keys in a SORTED list; a prefix becomes
    a key range scanned with bisect, exactly how a geohash column in a database works

Key idea: interleaving the bits of lat and lng is a Z-order curve. Points with a long common
prefix are close, but close points can have NO common prefix (they straddle a cell edge),
which is why every geohash query must also look at the neighbours.

Run:
    python search_geo/geohash.py
"""
from __future__ import annotations

import bisect
import math
from typing import Dict, Iterable, List, Optional, Tuple

BASE32 = "0123456789bcdefghjkmnpqrstuvwxyz"      # no a, i, l, o
DECODE = {c: i for i, c in enumerate(BASE32)}
EARTH_RADIUS_M = 6_371_008.8                     # mean radius (IUGG)
M_PER_DEG = 111_320.0                            # metres per degree at the equator (40,075 km / 360)


def haversine_m(lat1: float, lng1: float, lat2: float, lng2: float) -> float:
    """Great-circle distance on a sphere. Error vs the WGS84 ellipsoid is below 0.5%."""
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dp, dl = p2 - p1, math.radians(lng2 - lng1)
    a = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2 * EARTH_RADIUS_M * math.asin(min(1.0, math.sqrt(a)))


def bits_split(precision: int) -> Tuple[int, int]:
    """(latitude bits, longitude bits): 5 bits per char, longitude gets the extra odd bit."""
    total = 5 * precision
    return total // 2, (total + 1) // 2


def cell_size_deg(precision: int) -> Tuple[float, float]:
    lat_bits, lng_bits = bits_split(precision)
    return 180.0 / 2 ** lat_bits, 360.0 / 2 ** lng_bits


def cell_size_m(precision: int, lat: float = 0.0) -> Tuple[float, float]:
    """(width east-west, height north-south) in metres at a given latitude."""
    h_deg, w_deg = cell_size_deg(precision)
    return w_deg * M_PER_DEG * math.cos(math.radians(lat)), h_deg * M_PER_DEG


def encode_trace(lat: float, lng: float, precision: int = 9) -> Tuple[str, List[dict]]:
    """Encode and record every halving step (used by geo_visual.py)."""
    lat_lo, lat_hi, lng_lo, lng_hi = -90.0, 90.0, -180.0, 180.0
    steps, chars, value = [], [], 0
    for i in range(5 * precision):
        if i % 2 == 0:                   # even bits: longitude
            mid = (lng_lo + lng_hi) / 2
            bit = 1 if lng >= mid else 0
            steps.append({"axis": "lng", "lo": lng_lo, "hi": lng_hi, "mid": mid, "bit": bit})
            lng_lo, lng_hi = (mid, lng_hi) if bit else (lng_lo, mid)
        else:                            # odd bits: latitude
            mid = (lat_lo + lat_hi) / 2
            bit = 1 if lat >= mid else 0
            steps.append({"axis": "lat", "lo": lat_lo, "hi": lat_hi, "mid": mid, "bit": bit})
            lat_lo, lat_hi = (mid, lat_hi) if bit else (lat_lo, mid)
        value = (value << 1) | bit
        if i % 5 == 4:
            chars.append(BASE32[value])
            value = 0
    return "".join(chars), steps


def encode(lat: float, lng: float, precision: int = 9) -> str:
    """(lat, lng) in degrees -> a geohash of `precision` base-32 chars; ValueError if out of range.
    Interleave 5 * precision bisection bits, longitude first (bit 1 = upper half, ties go up),
    then map each 5 bits to BASE32: a prefix of the hash is the enclosing coarser cell.
    Standard geohash (test vectors u4pruydqqvj, ezs42). README section 11; graded by
    search_check.py section 4: "geohash test vectors", "decode within the cell error bound"."""
    if not (-90.0 <= lat <= 90.0 and -180.0 <= lng <= 180.0):
        raise ValueError("lat must be in [-90, 90] and lng in [-180, 180]")
    lat_lo, lat_hi, lng_lo, lng_hi = -90.0, 90.0, -180.0, 180.0
    chars, value = [], 0
    for i in range(5 * precision):
        if i % 2 == 0:
            mid = (lng_lo + lng_hi) / 2
            if lng >= mid:
                value, lng_lo = (value << 1) | 1, mid
            else:
                value, lng_hi = value << 1, mid
        else:
            mid = (lat_lo + lat_hi) / 2
            if lat >= mid:
                value, lat_lo = (value << 1) | 1, mid
            else:
                value, lat_hi = value << 1, mid
        if i % 5 == 4:
            chars.append(BASE32[value])
            value = 0
    return "".join(chars)


def bbox(gh: str) -> Tuple[float, float, float, float]:
    """(lat_lo, lat_hi, lng_lo, lng_hi) of the cell."""
    lat_lo, lat_hi, lng_lo, lng_hi = -90.0, 90.0, -180.0, 180.0
    even = True
    for c in gh:
        v = DECODE[c]
        for shift in range(4, -1, -1):
            bit = (v >> shift) & 1
            if even:
                mid = (lng_lo + lng_hi) / 2
                lng_lo, lng_hi = (mid, lng_hi) if bit else (lng_lo, mid)
            else:
                mid = (lat_lo + lat_hi) / 2
                lat_lo, lat_hi = (mid, lat_hi) if bit else (lat_lo, mid)
            even = not even
    return lat_lo, lat_hi, lng_lo, lng_hi


def decode(gh: str) -> Tuple[float, float, float, float]:
    """(lat, lng, lat_err, lng_err): the cell centre and half the cell size."""
    lat_lo, lat_hi, lng_lo, lng_hi = bbox(gh)
    return ((lat_lo + lat_hi) / 2, (lng_lo + lng_hi) / 2,
            (lat_hi - lat_lo) / 2, (lng_hi - lng_lo) / 2)


def wrap_lng(lng: float) -> float:
    return (lng + 180.0) % 360.0 - 180.0


def neighbor(gh: str, dlat: int, dlng: int) -> Optional[str]:
    """The cell dlat rows north and dlng columns east. Longitude wraps around the
    antimeridian; there is nothing north of the north pole (None)."""
    lat, lng, lat_err, lng_err = decode(gh)
    nlat = lat + dlat * 2 * lat_err
    if nlat > 90.0 or nlat < -90.0:
        return None
    return encode(nlat, wrap_lng(lng + dlng * 2 * lng_err), len(gh))


def neighbors(gh: str) -> Dict[str, Optional[str]]:
    names = {"n": (1, 0), "ne": (1, 1), "e": (0, 1), "se": (-1, 1),
             "s": (-1, 0), "sw": (-1, -1), "w": (0, -1), "nw": (1, -1)}
    return {name: neighbor(gh, a, b) for name, (a, b) in names.items()}


def _cell_from_rc(row: int, col: int, precision: int) -> str:
    h, w = cell_size_deg(precision)
    return encode(-90.0 + (row + 0.5) * h, -180.0 + (col + 0.5) * w, precision)


def _min_dist_to_cell_m(lat: float, lng: float, gh: str) -> float:
    """Distance from a point to the nearest point of a cell (clamp, then haversine; in
    longitude we clamp on the shorter way around the globe)."""
    lat_lo, lat_hi, lng_lo, lng_hi = bbox(gh)
    clat = min(max(lat, lat_lo), lat_hi)
    if lng_lo <= lng <= lng_hi:
        clng = lng
    else:
        d_lo = abs(wrap_lng(lng - lng_lo))
        d_hi = abs(wrap_lng(lng - lng_hi))
        clng = lng_lo if d_lo < d_hi else lng_hi
    return haversine_m(lat, lng, clat, clng)


def cover_circle(lat: float, lng: float, radius_m: float, precision: int,
                 prune: bool = True) -> List[str]:
    """All cells at `precision` that intersect the circle. First enumerate every cell in the
    exact lat/lng bounding box of the spherical cap, then (optionally) drop cells whose
    nearest point is farther than the radius (with a small safety margin)."""
    h, w = cell_size_deg(precision)
    lat_bits, lng_bits = bits_split(precision)
    n_rows, n_cols = 2 ** lat_bits, 2 ** lng_bits
    ang = radius_m / EARTH_RADIUS_M
    dlat = math.degrees(ang)
    lat_lo, lat_hi = lat - dlat, lat + dlat
    if lat_hi >= 90.0 or lat_lo <= -90.0 or ang >= math.pi / 2:
        cols: Iterable[int] = range(n_cols)              # cap contains a pole: all longitudes
    else:
        dlng = math.degrees(math.asin(min(1.0, math.sin(ang) / math.cos(math.radians(lat)))))
        c0 = math.floor((lng - dlng + 180.0) / w)
        c1 = math.floor((lng + dlng + 180.0) / w)
        cols = sorted({c % n_cols for c in range(c0, c1 + 1)})
    r0 = max(0, math.floor((max(lat_lo, -90.0) + 90.0) / h))
    r1 = min(n_rows - 1, math.floor((min(lat_hi, 90.0) + 90.0) / h))
    cells = []
    margin = 1.0 + 1e-3 * radius_m
    for r in range(r0, r1 + 1):
        for c in cols:
            gh = _cell_from_rc(r, c, precision)
            if not prune or _min_dist_to_cell_m(lat, lng, gh) <= radius_m + margin:
                cells.append(gh)
    return cells


def choose_precision(lat: float, radius_m: float, max_precision: int = 12) -> int:
    """The finest precision whose cells are at least as tall and wide (in degrees, at this
    latitude) as the circle's half-extent: then the circle fits in the 3x3 block around the
    centre cell. Returns 0 if not even precision 1 works (huge radius or near a pole)."""
    ang = radius_m / EARTH_RADIUS_M
    dlat = math.degrees(ang)
    if abs(lat) + dlat >= 90.0:
        return 0
    dlng = math.degrees(math.asin(min(1.0, math.sin(ang) / math.cos(math.radians(lat)))))
    best = 0
    for p in range(1, max_precision + 1):
        h, w = cell_size_deg(p)
        if h >= dlat and w >= dlng:
            best = p
    return best


def nearby_3x3(lat: float, lng: float, radius_m: float) -> List[str]:
    """The textbook geohash query: the cell containing the point plus its 8 neighbours,
    at the finest precision where the circle cannot reach beyond them."""
    p = choose_precision(lat, radius_m)
    if p == 0:
        return cover_circle(lat, lng, radius_m, 1)
    center = encode(lat, lng, p)
    cells = [center] + [n for n in neighbors(center).values() if n]
    return sorted(set(cells))


class GeohashIndex:
    """Points keyed by a 12-character geohash in a sorted array (a stand-in for a B-tree
    index, an LSM table or a Redis sorted set). A cell query = one contiguous key range."""

    def __init__(self, points: Dict[int, Tuple[float, float]], key_len: int = 12):
        self.points = points
        self.keys = sorted((encode(lat, lng, key_len), pid) for pid, (lat, lng) in points.items())
        self.hashes = [k for k, _ in self.keys]

    def prefix_scan(self, prefix: str) -> List[int]:
        lo = bisect.bisect_left(self.hashes, prefix)
        hi = bisect.bisect_left(self.hashes, prefix + "~")     # '~' sorts after base-32 chars
        return [pid for _, pid in self.keys[lo:hi]]

    def query_cells(self, lat: float, lng: float, radius_m: float,
                    cells: List[str]) -> Tuple[List[int], int]:
        """Scan each cell's key range, then filter by exact distance.
        Returns (matching ids, candidates examined)."""
        candidates = [pid for c in cells for pid in self.prefix_scan(c)]
        hits = [pid for pid in candidates
                if haversine_m(lat, lng, *self.points[pid]) <= radius_m]
        return sorted(hits), len(candidates)

    def radius(self, lat: float, lng: float, radius_m: float,
               precision: Optional[int] = None) -> Tuple[List[int], int, int]:
        """Radius search. precision=None uses the 3x3 neighbourhood; otherwise an exact cover
        at that precision. Returns (ids, cells scanned, candidates examined)."""
        cells = (nearby_3x3(lat, lng, radius_m) if precision is None
                 else cover_circle(lat, lng, radius_m, precision))
        hits, cand = self.query_cells(lat, lng, radius_m, cells)
        return hits, len(cells), cand


def main() -> None:
    print("1. Precision table (cell width x height at the equator)")
    print("   len  bits(lat,lng)        width          height    cells on Earth")
    for p in range(1, 13):
        lb, gb = bits_split(p)
        w, h = cell_size_m(p)
        fmt = (lambda m: f"{m / 1000:,.1f} km" if m >= 1000 else
               (f"{m:,.1f} m" if m >= 1 else f"{m * 100:.1f} cm"))
        print(f"   {p:>3}  ({lb:>2},{gb:>2})  {fmt(w):>14} {fmt(h):>14}    {32 ** p:.2e}")

    print("\n2. Encode / decode")
    lat, lng = 48.8584, 2.2945          # the Eiffel Tower
    for p in (1, 3, 5, 7, 9):
        gh = encode(lat, lng, p)
        clat, clng, elat, elng = decode(gh)
        print(f"   precision {p}: {gh:<10} centre ({clat:.5f}, {clng:.5f}) +- ({elat:.5f}, "
              f"{elng:.5f}) deg")
    gh6 = encode(lat, lng, 6)
    print(f"   neighbours of {gh6}: {neighbors(gh6)}")

    print("\n3. The edge problem: two points either side of the prime meridian (Greenwich)")
    a, b = encode(51.4779, -0.00001, 8), encode(51.4779, 0.00001, 8)
    common = next(i for i in range(len(a), -1, -1) if a[:i] == b[:i])
    print(f"   {a} vs {b}: {haversine_m(51.4779, -0.00001, 51.4779, 0.00001):.1f} m apart, "
          f"common prefix length {common}")

    print("\n4. Radius 1 km around the Eiffel Tower")
    p = choose_precision(lat, 1000)
    print(f"   choose_precision -> {p} (cell {cell_size_m(p, lat)[0]:.0f} m x "
          f"{cell_size_m(p, lat)[1]:.0f} m at this latitude)")
    print(f"   3x3 cells: {nearby_3x3(lat, lng, 1000)}")
    print(f"   exact cover at precision 6: {len(cover_circle(lat, lng, 1000, 6))} cells, "
          f"at 7: {len(cover_circle(lat, lng, 1000, 7))} cells")


if __name__ == "__main__":
    main()
