"""
Hashing: the raw material of every sketch in this folder.

Every probabilistic data structure assumes a hash function that behaves like a random
function: each key maps to a uniform, independent-looking 64-bit number. This file builds
the two hashes the rest of the folder uses and the trick that turns one 128-bit hash into
k "independent" positions:

  splitmix64(x)        a fast, well-mixed 64-bit integer hash (the finalizer of SplitMix64);
                       used for integer keys, where speed matters (HLL over 10^6 items)
  hash64(item, seed)   blake2b-based 64-bit hash for str/bytes (and splitmix64 for ints);
                       deterministic across runs, unlike Python's salted built-in hash()
  hash_pair(item)      two 64-bit hashes (h1, h2) from ONE hash call
  kirsch_mitzenmacher  positions g_i = h1 + i*h2 mod m: k positions from two hashes
                       (Kirsch & Mitzenmacher 2006) with no asymptotic loss in Bloom FPR

Key idea: never use Python's hash() for a sketch. It is salted per process for str and
bytes (PYTHONHASHSEED), so a sketch built in one process is garbage in another, and it is
the identity for ints, which is the opposite of "random-looking" on structured keys.

Run:
    python probabilistic/hashing.py      uniformity of each hash + the birthday bound
"""
from __future__ import annotations

import hashlib
import math
import struct

MASK64 = (1 << 64) - 1
GOLDEN64 = 0x9E3779B97F4A7C15


def splitmix64(x: int) -> int:
    """Finalizer of SplitMix64 (Steele, Lea, Flood 2014): a bijection on 64-bit ints whose
    output bits each depend on every input bit."""
    x = (x + GOLDEN64) & MASK64
    x = ((x ^ (x >> 30)) * 0xBF58476D1CE4E5B9) & MASK64
    x = ((x ^ (x >> 27)) * 0x94D049BB133111EB) & MASK64
    return x ^ (x >> 31)


def _to_bytes(item) -> bytes:
    if isinstance(item, bytes):
        return item
    if isinstance(item, str):
        return item.encode("utf-8")
    return repr(item).encode("utf-8")


_SEED_MIX = {}


def seed_mix(seed: int) -> int:
    """splitmix64(seed), cached: the per-seed constant XORed into integer keys."""
    v = _SEED_MIX.get(seed)
    if v is None:
        v = _SEED_MIX[seed] = splitmix64(seed & MASK64)
    return v


def hash64(item, seed: int = 0) -> int:
    """A 64-bit hash of an int, str or bytes, deterministic across processes."""
    if isinstance(item, int):
        return splitmix64((item & MASK64) ^ seed_mix(seed))
    digest = hashlib.blake2b(_to_bytes(item), digest_size=8,
                             salt=struct.pack("<Q", seed & MASK64)).digest()
    return int.from_bytes(digest, "little")


def hash_pair(item, seed: int = 0):
    """Two 64-bit hashes from one call: (h1, h2). h2 is forced odd so that, modulo a power
    of two, h1 + i*h2 visits distinct positions.

    Note: h2 must be independent of h1 modulo m. An earlier version derived h2 by rotating h1
    by 32 bits (one mix instead of two); the measured FPR of an 11,028-bit filter rose from
    the 0.46% its fill ratio predicts to 0.62%, because h1 mod m and h2 mod m become linear
    functions of the same two 32-bit halves."""
    if isinstance(item, int):
        h1 = splitmix64((item & MASK64) ^ seed_mix(seed))
        h2 = splitmix64(h1 ^ GOLDEN64)  # a second, independent mix (see the note above)
    else:
        digest = hashlib.blake2b(_to_bytes(item), digest_size=16,
                                 salt=struct.pack("<Q", seed & MASK64)).digest()
        h1 = int.from_bytes(digest[:8], "little")
        h2 = int.from_bytes(digest[8:], "little")
    return h1, h2 | 1


def kirsch_mitzenmacher(h1: int, h2: int, k: int, m: int):
    """k bit positions in [0, m) from two hashes: g_i = (h1 + i*h2) mod m."""
    return [(h1 + i * h2) % m for i in range(k)]


def birthday_collision_probability(n: int, bits: int) -> float:
    """P(at least one collision among n random `bits`-bit hashes) ~ 1 - exp(-n^2 / 2^(bits+1))."""
    return -math.expm1(-n * (n - 1) / 2.0 / 2.0 ** bits)


def chi_square_uniform(counts) -> float:
    """Pearson chi-square statistic of observed counts against a uniform expectation."""
    expected = sum(counts) / len(counts)
    return sum((c - expected) ** 2 / expected for c in counts)


def chi_square_critical(df: int, z: float = 3.09) -> float:
    """Upper critical value of chi-square with df degrees of freedom (Wilson-Hilferty);
    z = 3.09 is the 0.1% tail, so a correct implementation fails 1 time in 1,000."""
    a = 2.0 / (9.0 * df)
    return df * (1.0 - a + z * math.sqrt(a)) ** 3


def bucket_counts(hashes, buckets: int):
    counts = [0] * buckets
    for h in hashes:
        counts[h % buckets] += 1
    return counts


def main():
    n, buckets = 100_000, 256
    print(f"{n:,} keys into {buckets} buckets; chi-square vs uniform (df = {buckets - 1}; "
          f"a good hash stays below {chi_square_critical(buckets - 1):.0f}):")
    rows = [
        ("hash(i), keys 0, 1, 2, ...         ", [hash(i) for i in range(n)]),
        ("hash(i), keys 0, 256, 512, ...     ", [hash(i * 256) for i in range(n)]),
        ("splitmix64(i), keys 0, 256, 512 ...", [splitmix64(i * 256) for i in range(n)]),
        ("hash64(f'user-{i}') (blake2b)      ", [hash64(f"user-{i}") for i in range(n)]),
    ]
    for name, hs in rows:
        chi = chi_square_uniform(bucket_counts(hs, buckets))
        print(f"  {name}  chi-square = {chi:>12,.0f}")
    print("  (the first row is 'too perfect': identity hashing only works on friendly keys)")
    print("\nBirthday bound: P(any collision) among n random hashes")
    for bits in (32, 64):
        for n_items in (10_000, 100_000, 1_000_000, 1_000_000_000):
            p = birthday_collision_probability(n_items, bits)
            print(f"  {bits}-bit, n = {n_items:>13,}: {p:.3g}")


if __name__ == "__main__":
    main()
