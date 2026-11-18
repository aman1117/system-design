"""
HyperLogLog: count a billion distinct items with 12 KB and ~0.8% error.

Builds HyperLogLog (Flajolet, Fusy, Gandouet, Meunier 2007) from scratch, with the pieces
production versions add:

  - registers: m = 2^p of them. Hash each item to 64 bits; the first p bits pick a register,
    the rest is a random bit string whose position of the first 1-bit, rho, is kept as
    max(register, rho). Seeing rho = r is a 1-in-2^r event, so max rho ~ log2(n/m).
  - raw estimate: alpha_m * m^2 / sum_j 2^-M[j], a HARMONIC mean of the per-register
    estimates 2^M[j] (the arithmetic mean is ruined by one lucky register; see the check)
  - small-range correction: linear counting m ln(m / V) when V registers are still empty
  - Ertl's improved estimator (2017): the whole register histogram, no empirical bias tables,
    accurate from n = 0 to n = 2^64 (what Redis uses in PFCOUNT)
  - merge: register-wise max, which equals the sketch of the union EXACTLY
  - a sparse mode (a dict of non-zero registers) for small cardinalities, so a million
    mostly-empty sketches don't each cost m bytes
  - intersection |A n B| ~ |A| + |B| - |A u B| (inclusion-exclusion; its error grows with |A u B|)

Key idea: standard error 1.04 / sqrt(m). With p = 14 (16,384 registers of 6 bits = 12 KiB),
1.04 / 128 = 0.81% whether you count a thousand or a billion items.

Run:
    python probabilistic/hll.py       error vs cardinality, estimators compared, merge
"""
from __future__ import annotations

import math

from hashing import GOLDEN64, MASK64, hash64, seed_mix

C1, C2 = 0xBF58476D1CE4E5B9, 0x94D049BB133111EB


def alpha(m: int) -> float:
    """Bias-correction constant of the raw estimator (from the 2007 paper)."""
    if m == 16:
        return 0.673
    if m == 32:
        return 0.697
    if m == 64:
        return 0.709
    return 0.7213 / (1.0 + 1.079 / m)


def _sigma(x: float) -> float:
    """sigma(x) = x + sum_{k>=1} x^(2^k) 2^(k-1)   (Ertl 2017), for the empty registers."""
    if x == 1.0:
        return float("inf")
    y, z = 1.0, x
    while True:
        x *= x
        z_old = z
        z += x * y
        y += y
        if z == z_old:
            return z


def _tau(x: float) -> float:
    """tau(x) = (1 - x - sum_{k>=1} (1 - x^(2^-k))^2 2^-k) / 3   (Ertl 2017), for the
    registers that hit the maximum value q + 1."""
    if x == 0.0 or x == 1.0:
        return 0.0
    y, z = 1.0, 1.0 - x
    while True:
        x = math.sqrt(x)
        z_old = z
        y *= 0.5
        z -= (1.0 - x) ** 2 * y
        if z == z_old:
            return z / 3.0


class HyperLogLog:
    def __init__(self, p: int = 14, seed: int = 0, sparse: bool = False):
        if not 4 <= p <= 18:
            raise ValueError("precision p must be in [4, 18]")
        self.p, self.m, self.q = p, 1 << p, 64 - p
        self.seed = seed
        self.sparse = {} if sparse else None   # register index -> value, while small
        self.registers = None if sparse else bytearray(self.m)

    # ---- updates -------------------------------------------------------------------------
    def add_hash(self, h: int) -> None:
        idx = h >> self.q
        rho = self.q - (h & ((1 << self.q) - 1)).bit_length() + 1
        if self.sparse is not None:
            if rho > self.sparse.get(idx, 0):
                self.sparse[idx] = rho
                if len(self.sparse) > self.m // 4:  # dense is now smaller: 6 bits/register
                    self._densify()
        elif rho > self.registers[idx]:
            self.registers[idx] = rho

    def add(self, item) -> None:
        self.add_hash(hash64(item, self.seed))

    def add_ints(self, xs) -> None:
        """Fast path for non-negative int keys: hash64(x, seed) inlined (same registers)."""
        if self.sparse is not None:
            for x in xs:
                self.add(x)
            return
        reg, q = self.registers, self.q
        qmask, s = (1 << q) - 1, seed_mix(self.seed)
        for x in xs:
            z = ((x ^ s) + GOLDEN64) & MASK64
            z = ((z ^ (z >> 30)) * C1) & MASK64
            z = ((z ^ (z >> 27)) * C2) & MASK64
            z ^= z >> 31
            rho = q - (z & qmask).bit_length() + 1
            idx = z >> q
            if rho > reg[idx]:
                reg[idx] = rho

    def _densify(self) -> None:
        self.registers = bytearray(self.m)
        for idx, v in self.sparse.items():
            self.registers[idx] = v
        self.sparse = None

    # ---- estimates -----------------------------------------------------------------------
    def histogram(self):
        """C[k] = number of registers equal to k, for k = 0 .. q + 1."""
        c = [0] * (self.q + 2)
        if self.sparse is not None:
            c[0] = self.m - len(self.sparse)
            for v in self.sparse.values():
                c[v] += 1
        else:
            for v in self.registers:
                c[v] += 1
        return c

    def raw_estimate(self) -> float:
        c = self.histogram()
        z = sum(ck * 2.0 ** -k for k, ck in enumerate(c))
        return alpha(self.m) * self.m * self.m / z

    def linear_counting(self) -> float:
        zeros = self.histogram()[0]
        return self.m * math.log(self.m / zeros) if zeros else float("inf")

    def classic_estimate(self) -> float:
        """The 2007 paper's rule: raw estimate, switching to linear counting below 2.5 m
        when some register is still 0. (A 64-bit hash needs no large-range correction.)"""
        e = self.raw_estimate()
        if e <= 2.5 * self.m:
            zeros = self.histogram()[0]
            if zeros:
                return self.m * math.log(self.m / zeros)
        return e

    def estimate(self) -> float:
        """Cardinality estimate from the register histogram with Ertl's improved estimator
        (arXiv:1702.01284): uses every register value, no linear-counting switch, no bias
        tables. Input: self.histogram() (c[0..q+1]); returns a float; no side effects.
        README section 8. Graded by probabilistic_check.py section 6: "relative std error ~
        1.04 / sqrt(m)", "Ertl estimator within 4 sigma from n = 10 to 10^6", "... Ertl's is not".
        """
        c, m, q = self.histogram(), self.m, self.q
        z = m * _tau(1.0 - c[q + 1] / m)
        for k in range(q, 0, -1):
            z = 0.5 * (z + c[k])
        z += m * _sigma(c[0] / m)
        return m * m / (2.0 * math.log(2.0)) / z

    def __len__(self) -> int:
        return int(round(self.estimate()))

    # ---- set operations ------------------------------------------------------------------
    def _dense_registers(self) -> bytearray:
        if self.registers is not None:
            return self.registers
        reg = bytearray(self.m)
        for idx, v in self.sparse.items():
            reg[idx] = v
        return reg

    def merge(self, other: "HyperLogLog") -> "HyperLogLog":
        if (self.p, self.seed) != (other.p, other.seed):
            raise ValueError("can only merge sketches with identical precision and seed")
        out = HyperLogLog(self.p, self.seed)
        a, b = self._dense_registers(), other._dense_registers()
        out.registers = bytearray(x if x > y else y for x, y in zip(a, b))
        return out

    def size_bytes(self) -> int:
        """6 bits per dense register (values <= 51 for p = 14, as in Redis); ~4 bytes per
        sparse entry."""
        if self.sparse is not None:
            return 4 * len(self.sparse)
        return self.m * 6 // 8


def intersection_estimate(a: HyperLogLog, b: HyperLogLog) -> float:
    return a.estimate() + b.estimate() - a.merge(b).estimate()


def standard_error(p: int) -> float:
    return 1.04 / math.sqrt(1 << p)


def main():
    p = 14
    print(f"HyperLogLog p = {p}: m = {1 << p:,} registers, {HyperLogLog(p).size_bytes():,} bytes,"
          f" standard error 1.04/sqrt(m) = {standard_error(p):.2%}")
    print(f"  {'n':>10} {'raw':>9} {'classic':>9} {'Ertl':>9}   (relative error)")
    h = HyperLogLog(p, seed=1)
    done = 0
    for n in (10, 100, 1_000, 10_000, 20_000, 40_000, 100_000, 1_000_000):
        h.add_ints(range(done, n))
        done = n
        rel = [(e - n) / n for e in (h.raw_estimate(), h.classic_estimate(), h.estimate())]
        print(f"  {n:>10,} {rel[0]:>+9.2%} {rel[1]:>+9.2%} {rel[2]:>+9.2%}")
    a, b = HyperLogLog(p, seed=1), HyperLogLog(p, seed=1)
    a.add_ints(range(0, 600_000))
    b.add_ints(range(400_000, 1_000_000))
    u = a.merge(b)
    print(f"\nMerge: |A| = 600,000, |B| = 600,000, |A u B| = 1,000,000 -> {u.estimate():,.0f};"
          f" |A n B| = 200,000 -> {intersection_estimate(a, b):,.0f} (inclusion-exclusion)")
    s = HyperLogLog(p, seed=1, sparse=True)
    for x in range(1000):
        s.add(x)
    print(f"Sparse mode with 1,000 items: {s.size_bytes():,} bytes instead of "
          f"{HyperLogLog(p).size_bytes():,}; estimate {s.estimate():,.1f}")


if __name__ == "__main__":
    main()
