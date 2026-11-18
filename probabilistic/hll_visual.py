"""
HyperLogLog, step by step: watch items become register updates and the estimate move.

Walks through a tiny HLL with p = 4 (16 registers) so every register fits on one line:

  1. the empty sketch
  2. eight items, one at a time: the 64-bit hash, the 4 index bits, the position of the first
     1-bit (rho) in the rest, the register update, and the estimate after each item
  3. a duplicate: the sketch does not change (HLL counts DISTINCT items for free)
  4. 1,000 and 100,000 items: the register histogram and why max rho ~ log2(n / m)
  5. merging two sketches by register-wise max = the sketch of the union

Key idea: you never store the items, only the longest run of leading zeros seen per
register. A run of r zeros is a 1-in-2^(r+1) event, so it is evidence of ~2^r distinct items.

Run:
    python probabilistic/hll_visual.py              press Enter between steps
    python probabilistic/hll_visual.py --no-pause   print everything at once
"""
from __future__ import annotations

import math
import statistics
import sys

from hashing import hash64
from hll import HyperLogLog

P = 4
PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv


def pause():
    if PAUSE:
        input("  [Enter] ")


def draw_registers(h: HyperLogLog, highlight: int = -1) -> str:
    cells = []
    for i, v in enumerate(h.registers):
        cells.append(f"[{v:>2}]" if i != highlight else f">{v:>2}<")
    idx = "".join(f" {i:>2} " for i in range(h.m))
    return "  index " + idx + "\n  reg   " + "".join(cells)


def explain_item(h: HyperLogLog, item: str, true_n: int) -> None:
    x = hash64(item, h.seed)
    bits = f"{x:064b}"
    idx = x >> h.q
    rest = bits[P:]
    rho = h.q - (x & ((1 << h.q) - 1)).bit_length() + 1
    old = h.registers[idx]
    h.add(item)
    new = h.registers[idx]
    change = f"{old} -> {new}" if new != old else f"stays {old} (rho {rho} <= {old})"
    print(f"\n  add {item!r}")
    print(f"    hash  = {bits[:P]} | {rest[:24]}...   (first {P} bits = register {idx})")
    print(f"    rest starts with {rho - 1} zero(s) -> rho = {rho}; register {idx}: {change}")
    print(draw_registers(h, idx))
    print(f"    estimate {h.estimate():6.2f}   (true distinct count {true_n})")


def histogram_line(h: HyperLogLog) -> str:
    c = h.histogram()
    top = max(k for k, v in enumerate(c) if v)
    return "  ".join(f"{k}:{c[k]}" for k in range(top + 1))


def main():
    print("=" * 78)
    print(f"HyperLogLog with p = {P}: m = {1 << P} registers, standard error "
          f"1.04/sqrt(16) = 26% (a real one uses p = 14: 0.81%)")
    print("=" * 78)
    h = HyperLogLog(P, seed=7)
    print("\nStep 1. The empty sketch: every register is 0.")
    print(draw_registers(h))
    print(f"  estimate {h.estimate():.2f}")
    pause()

    print("\nStep 2. Add items one by one.")
    items = [f"user-{i}" for i in (17, 42, 99, 7, 314, 2718, 1, 1618)]
    for n, item in enumerate(items, 1):
        explain_item(h, item, n)
        pause()

    print("\nStep 3. Add a duplicate: the same hash, the same register, the same rho.")
    before = bytes(h.registers)
    explain_item(h, "user-42", len(items))
    print(f"  registers unchanged: {bytes(h.registers) == before}")
    pause()

    print("\nStep 4. Many items. Histogram of register values (value:count):")
    for n in (1_000, 100_000):
        big = HyperLogLog(P, seed=7)
        big.add_ints(range(n))
        print(f"  n = {n:>7,}: {histogram_line(big)}")
        print(f"             median register {statistics.median(big.registers):.0f} vs "
              f"log2(n/m) = {math.log2(n / big.m):.1f};  estimate "
              f"{big.estimate():,.0f} ({big.estimate() / n - 1:+.1%})")
    pause()

    print("\nStep 5. Merge: register-wise max of two sketches = sketch of the union.")
    a, b, u = HyperLogLog(P, seed=7), HyperLogLog(P, seed=7), HyperLogLog(P, seed=7)
    a.add_ints(range(0, 600))
    b.add_ints(range(400, 1000))
    u.add_ints(range(0, 1000))
    m = a.merge(b)
    print("  A = items 0..599")
    print(draw_registers(a))
    print("  B = items 400..999")
    print(draw_registers(b))
    print("  max(A, B)")
    print(draw_registers(m))
    print(f"  identical to the sketch of items 0..999: {m.registers == u.registers};"
          f" estimate {m.estimate():,.0f} (true 1,000)")
    print("\nDone. 16 registers x 6 bits = 12 bytes held the whole story.")


if __name__ == "__main__":
    main()
