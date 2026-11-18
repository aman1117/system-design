"""
Sizing calculator: how much memory each structure needs for a given error, at any scale.

The interview question is never "what is a Bloom filter?", it is "you have 10 billion URLs,
how much RAM do you need to check whether you've seen one?". This file turns every formula
of the folder into a sizing function and prints the comparison table at 10^9 items:

  bloom_bits_per_item(p)          -ln p / (ln 2)^2 = 1.44 log2(1/p)
  cuckoo_bits_per_item(p, b, a)   ceil(log2(2b / p)) / a   (fingerprint bits / load factor)
  lower_bound_bits_per_item(p)    log2(1/p): no approximate-membership structure can do better
  hll_precision(rel_err)          smallest p with 1.04 / sqrt(2^p) <= rel_err
  cms_dimensions(eps, delta)      w = ceil(e / eps), d = ceil(ln(1 / delta))
  memory_table(n)                 rows (question, structure, bytes, what you give up)

Key idea: sketch size depends on the ERROR you accept, not on the data: an HLL with 0.81%
error is 12 KiB for a thousand items or a trillion. Exact answers grow linearly with n.

Run:
    python probabilistic/sizing.py      the memory table for 1e9 items
"""
from __future__ import annotations

import math

LN2 = math.log(2)


def bloom_bits_per_item(p: float) -> float:
    return -math.log(p) / (LN2 * LN2)


def bloom_hashes(p: float) -> int:
    return max(1, round(math.log2(1.0 / p)))


def cuckoo_bits_per_item(p: float, bucket_size: int = 4, load: float = 0.955) -> float:
    f = math.ceil(math.log2(2 * bucket_size / p))
    return f / load


def lower_bound_bits_per_item(p: float) -> float:
    return math.log2(1.0 / p)


def hll_precision(rel_err: float) -> int:
    return max(4, math.ceil(2 * math.log2(1.04 / rel_err)))


def hll_bytes(p: int) -> int:
    return (1 << p) * 6 // 8


def cms_dimensions(eps: float, delta: float):
    return math.ceil(math.e / eps), math.ceil(math.log(1.0 / delta))


def human(nbytes: float) -> str:
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if nbytes < 1024 or unit == "TiB":
            return f"{nbytes:,.1f} {unit}" if unit != "B" else f"{nbytes:,.0f} B"
        nbytes /= 1024.0
    return f"{nbytes:,.1f} TiB"


def memory_table(n: int = 10**9, distinct_keys: int = 10**8):
    """(question, structure, bytes, error/what you give up) at n items."""
    w, d = cms_dimensions(1e-6, 1e-3)
    rows = [
        ("membership", "exact set of 64-bit fingerprints (hash table, 50% load)",
         n * 8 * 2, "exact for keys; birthday collisions ~n^2/2^65"),
        ("membership", "Bloom filter, 1% FPR", n * bloom_bits_per_item(0.01) / 8,
         "1% false positives"),
        ("membership", "Bloom filter, 0.1% FPR", n * bloom_bits_per_item(0.001) / 8,
         "0.1% false positives"),
        ("membership", "cuckoo filter, ~0.1% FPR, deletes", n * cuckoo_bits_per_item(0.001) / 8,
         "0.1% FPR; inserts can fail near full"),
        ("membership", "information-theoretic floor, 0.1%",
         n * lower_bound_bits_per_item(0.001) / 8,
         "no structure can be smaller"),
        ("count distinct", "exact set of 64-bit hashes", n * 8 * 2, "exact"),
        ("count distinct", "HyperLogLog p=14 (Redis)", hll_bytes(14), "0.81% standard error"),
        ("count distinct", "HyperLogLog p=18", hll_bytes(18), "0.20% standard error"),
        ("frequency", f"exact hash map, {distinct_keys:,} keys x (8 B key + 8 B count)",
         distinct_keys * 16 * 2, "exact"),
        ("frequency", f"Count-Min eps=1e-6, delta=1e-3 ({w:,} x {d}, 4 B)", w * d * 4,
         f"overestimate <= {n * 1e-6:,.0f} events w.p. 99.9%"),
        ("top-k", "Space-Saving, 10,000 counters (~48 B each)", 10_000 * 48,
         "every item above N/10,000 found"),
        ("similarity", "exact 4-word shingle sets, 200 shingles x 8 B", n * 200 * 8, "exact"),
        ("similarity", "MinHash 128 x 4 B per doc", n * 128 * 4, "J +- 0.044"),
        ("similarity", "SimHash 64-bit per doc", n * 8, "cosine angle, coarse"),
    ]
    return rows


def main():
    n = 10**9
    print(f"Memory for n = {n:,} items")
    print(f"  {'question':<15} {'structure':<62} {'memory':>12}  error")
    for question, structure, nbytes, err in memory_table(n):
        print(f"  {question:<15} {structure:<62} {human(nbytes):>12}  {err}")
    print("\nBits per item for approximate membership:")
    print(f"  {'FPR':>8} {'floor':>7} {'Bloom':>7} {'cuckoo':>7}")
    for p in (0.1, 0.03, 0.01, 0.003, 0.001, 1e-4, 1e-6):
        print(f"  {p:>8g} {lower_bound_bits_per_item(p):>7.2f} {bloom_bits_per_item(p):>7.2f}"
              f" {cuckoo_bits_per_item(p):>7.2f}")
    print("\nHLL precision for a target error:")
    for err in (0.05, 0.02, 0.01, 0.005, 0.002):
        p = hll_precision(err)
        print(f"  {err:>6.1%} -> p = {p:>2} ({1 << p:>7,} registers, {human(hll_bytes(p)):>9})")


if __name__ == "__main__":
    main()
