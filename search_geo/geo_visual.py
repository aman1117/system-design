"""
Step-by-step terminal walkthrough of geohash: how one (lat, lng) becomes a string, bit by
bit, and how a "what is within 500 m of me?" query uses the 3x3 cell neighbourhood.

  Step 1  binary search on longitude and latitude, alternating, one bit per halving
  Step 2  group the bits by 5 and map them to base-32 characters
  Step 3  the cell and its error bound at each precision
  Step 4  the 3x3 neighbourhood drawn as a grid, with places dropped into their cells
  Step 5  the query: scan 9 key ranges, filter by exact distance; and what a single-cell
          search would have missed

Run:
    python search_geo/geo_visual.py              (press Enter between steps)
    python search_geo/geo_visual.py --no-pause
"""
from __future__ import annotations

import math
import sys

from geohash import (BASE32, GeohashIndex, cell_size_m, choose_precision, decode, encode,
                     encode_trace, haversine_m, neighbors)

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv
LAT, LNG = 48.8584, 2.2945            # the Eiffel Tower


def pause() -> None:
    if PAUSE:
        input("  [Enter] ")


def offset(lat: float, lng: float, north_m: float, east_m: float):
    return (lat + north_m / 111_320.0,
            lng + east_m / (111_320.0 * math.cos(math.radians(lat))))


# Synthetic places at fixed offsets (metres north, east) from the query point.
PLACES = {
    "cafe": (120, -80), "bakery": (-260, 310), "museum": (390, 150), "pharmacy": (-90, -430),
    "bookshop": (480, -150), "gym": (-610, 40), "cinema": (700, 650), "market": (-350, -800),
    "station": (950, -200), "park": (60, 1500),
}


def step1() -> str:
    print("\nStep 1. Encode (48.8584, 2.2945) - each bit halves one interval")
    print("        even bits split LONGITUDE, odd bits split LATITUDE\n")
    gh, steps = encode_trace(LAT, LNG, 6)
    print("   bit  axis   interval                    mid        value >= mid?  bit")
    for i, s in enumerate(steps[:15]):
        val = LNG if s["axis"] == "lng" else LAT
        print(f"   {i:>3}  {s['axis']}    [{s['lo']:>10.5f}, {s['hi']:>10.5f})   "
              f"{s['mid']:>10.5f}   {val:.4f} -> {'yes' if s['bit'] else 'no '}       "
              f"{s['bit']}")
    print("   ... (30 bits for 6 characters)")
    pause()
    return gh


def step2(gh: str) -> None:
    print("\nStep 2. Group the bits by 5 and look each group up in the base-32 alphabet")
    print(f"        alphabet: {BASE32}  (no a, i, l, o)\n")
    _, steps = encode_trace(LAT, LNG, 6)
    bits = "".join(str(s["bit"]) for s in steps)
    for i in range(6):
        chunk = bits[5 * i: 5 * i + 5]
        print(f"   bits {chunk} = {int(chunk, 2):>2} -> '{BASE32[int(chunk, 2)]}'")
    print(f"\n   geohash = {gh}")
    pause()


def step3() -> None:
    print("\nStep 3. Longer hash = smaller cell. The centre is within +- half a cell")
    for p in range(1, 9):
        gh = encode(LAT, LNG, p)
        clat, clng, elat, elng = decode(gh)
        w, h = cell_size_m(p, LAT)
        size = f"{w / 1000:.1f} km x {h / 1000:.1f} km" if w > 2000 else f"{w:.0f} m x {h:.0f} m"
        print(f"   {gh:<8} cell {size:<22} centre off by "
              f"{haversine_m(LAT, LNG, clat, clng):>9,.0f} m")
    pause()


def step4(radius: float):
    p = choose_precision(LAT, radius)
    center = encode(LAT, LNG, p)
    nb = neighbors(center)
    w, h = cell_size_m(p, LAT)
    print(f"\nStep 4. Radius {radius:.0f} m -> precision {p} (cells {w:.0f} m x {h:.0f} m): "
          f"a {radius:.0f} m circle around ANY point of the centre cell stays inside 3x3")
    grid = [[nb["nw"], nb["n"], nb["ne"]], [nb["w"], center, nb["e"]],
            [nb["sw"], nb["s"], nb["se"]]]
    places = {name: offset(LAT, LNG, n, e) for name, (n, e) in PLACES.items()}
    cell_of = {name: encode(la, lo, p) for name, (la, lo) in places.items()}
    print("   " + "+" + "-" * 20 + "+" + "-" * 20 + "+" + "-" * 20 + "+")
    for row in grid:
        print("   |" + "|".join(f" {gh:<18} " for gh in row) + "|")
        inside = [[n for n, c in cell_of.items() if c == gh] for gh in row]
        for k in range(max(1, max(len(c) for c in inside))):
            print("   |" + "|".join(f"  {(cells[k] if k < len(cells) else ''):<18}"
                                    for cells in inside) + "|")
        print("   " + "+" + "-" * 20 + "+" + "-" * 20 + "+" + "-" * 20 + "+")
    nine = set(c for row in grid for c in row)
    outside = [n for n, c in cell_of.items() if c not in nine]
    print(f"   you are in the middle cell {center}; outside all nine cells: {outside}")
    pause()
    return p, center, places


def step5(radius: float, p: int, center: str, places) -> None:
    print("\nStep 5. The query: 9 prefix range scans in a sorted index, then exact distance")
    ids = {i: name for i, name in enumerate(places)}
    index = GeohashIndex({i: places[name] for i, name in ids.items()})
    hits, cells, cand = index.radius(LAT, LNG, radius)
    for i, name in ids.items():
        la, lo = places[name]
        d = haversine_m(LAT, LNG, la, lo)
        key = encode(la, lo, 12)
        print(f"   {name:<9} key {key}  {d:>6.0f} m  "
              f"{'HIT' if i in hits else ('candidate, too far' if key[:p] in neighbors(center).values() or key[:p] == center else 'not scanned')}")
    single, _ = index.query_cells(LAT, LNG, radius, [center])
    print(f"\n   3x3 search: scanned {cells} cells, {cand} candidates, {len(hits)} within "
          f"{radius:.0f} m: {[ids[i] for i in hits]}")
    print(f"   single-cell search ({center} only): {len(single)} hits: "
          f"{[ids[i] for i in single]}")
    missed = sorted(set(ids[i] for i in hits) - set(ids[i] for i in single))
    print(f"   -> it MISSES {missed}: close to you, but across a cell edge")


def main() -> None:
    print("Geohash walkthrough: where is the Eiffel Tower, and what is within 500 m?")
    pause()
    gh = step1()
    step2(gh)
    step3()
    p, center, places = step4(500.0)
    step5(500.0, p, center, places)


if __name__ == "__main__":
    main()
