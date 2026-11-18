"""
Erasure codes from scratch: systematic Reed-Solomon (any k of n shards rebuild the data) and
Azure-style Local Reconstruction Codes (cheap repair of one lost shard).

What it builds:
  - LinearCode: the general machinery. A code is an n x k generator matrix G over GF(256);
    shard i = row i of G times the k data shards. Decoding = pick k surviving rows that are
    linearly independent, invert that k x k matrix, multiply. recoverable(lost) is a rank test.
  - ReedSolomon(k, m, kind): G = [I_k ; P]. kind="cauchy" uses a Cauchy matrix P (every
    square submatrix invertible => MDS: ANY k of the n = k + m shards suffice). kind="vandermonde"
    uses V * inv(V_top), the classic construction. kind="naive" stacks I on top of raw
    Vandermonde rows: a famous mistake that is NOT MDS (the check's negative control).
  - LRC(k, l, r): k data shards in l local groups, one XOR parity per group, r global parities.
    Losing one shard costs k/l reads instead of k. Azure Storage uses LRC(12, 2, 2).
  - split()/join(): bytes <-> k equal shards (zero padding + the original length).
  - repair_reads(): how many shards you must read to rebuild one lost shard.

Key idea: an MDS code with k data and m parity shards survives ANY m losses at storage
overhead n/k. RS(10,4) stores 1.4 bytes per byte and survives 4 losses; 3x replication stores
3 bytes per byte and survives 2. The price is repair: rebuilding one lost RS shard reads k shards
(10x the lost data) over the network, which is exactly the cost LRC attacks.

Run:
    python blob_storage/reed_solomon.py
"""
from __future__ import annotations

import itertools
import random
import time
from typing import Dict, List, Optional, Sequence, Set, Tuple

import gf256
from gf256 import Matrix


class DecodeError(Exception):
    """Too many shards lost (or a bad combination): the data cannot be rebuilt."""


class LinearCode:
    """A systematic linear code: the first k rows of the generator are the identity."""

    name = "linear"

    def __init__(self, k: int, generator: Matrix):
        self.k = k
        self.n = len(generator)
        self.m = self.n - k
        self.generator = generator
        assert generator[:k] == gf256.identity(k), "code must be systematic"

    @property
    def overhead(self) -> float:
        return self.n / self.k

    # -------------------------------------------------------------- encode
    def encode(self, data_shards: Sequence[bytes]) -> List[bytes]:
        """k equal-size data shards -> n shards (the k data shards + n - k parity shards)."""
        assert len(data_shards) == self.k
        size = len(data_shards[0])
        assert all(len(s) == size for s in data_shards), "shards must have equal size"
        parity = [gf256.dot_shards(row, data_shards) for row in self.generator[self.k:]]
        return [bytes(s) for s in data_shards] + parity

    # -------------------------------------------------------------- decode
    def choose_rows(self, available: Sequence[int]) -> Optional[List[int]]:
        """k linearly independent surviving rows, data rows first (they are identity rows,
        so a survivor that is a data shard needs no arithmetic). None if impossible."""
        ordered = sorted(available, key=lambda i: (i >= self.k, i))
        chosen: List[int] = []
        for i in ordered:
            trial = chosen + [i]
            if gf256.rank([self.generator[j] for j in trial]) == len(trial):
                chosen = trial
                if len(chosen) == self.k:
                    return chosen
        return None

    def recoverable(self, lost: Set[int]) -> bool:
        survivors = [self.generator[i] for i in range(self.n) if i not in lost]
        return gf256.rank(survivors) == self.k

    def decode(self, shards: Dict[int, bytes]) -> List[bytes]:
        """Surviving shards {index: bytes} (equal lengths) -> the k data shards, in order.
        Pick k independent rows with choose_rows (data rows first, so healthy reads never decode),
        invert that k x k submatrix of the generator and rebuild only the missing data shards.
        Raises DecodeError when the survivors have rank < k: never returns garbage.
        README section 5; graded by blob_check.py section 2 ("every k-subset rebuilds the data",
        "every 4-loss pattern raises DecodeError") and the node-loss checks of section 4."""
        rows = self.choose_rows(list(shards))
        if rows is None:
            raise DecodeError(f"{self.n - len(shards)} shards lost, survivors have rank < {self.k}")
        data: List[Optional[bytes]] = [shards.get(i) for i in range(self.k)]
        missing = [j for j in range(self.k) if data[j] is None]
        if missing:
            decode_matrix = gf256.mat_inv([self.generator[i] for i in rows])
            inputs = [shards[i] for i in rows]
            for j in missing:
                data[j] = gf256.dot_shards(decode_matrix[j], inputs)
        return [d for d in data]  # type: ignore[misc]

    def reconstruct(self, shards: Dict[int, bytes]) -> List[bytes]:
        """Rebuild ALL n shards (what a repair job does after a disk dies)."""
        data = self.decode(shards)
        full = self.encode(data)
        return [shards.get(i, full[i]) for i in range(self.n)]

    # -------------------------------------------------------------- repair cost
    def repair_reads(self, lost_index: int) -> int:
        """Shards read to rebuild one lost shard when everything else is healthy."""
        return self.k


class ReedSolomon(LinearCode):
    def __init__(self, k: int, m: int, kind: str = "cauchy"):
        if k + m > 256:
            raise ValueError("GF(256) supports at most 256 shards")
        self.kind = kind
        self.name = f"RS({k},{m})"
        super().__init__(k, rs_generator(k, m, kind))


def rs_generator(k: int, m: int, kind: str = "cauchy") -> Matrix:
    n = k + m
    if kind == "cauchy":
        # x's for parity rows and y's for data columns must all be distinct.
        xs = list(range(k, n))
        ys = list(range(k))
        return gf256.identity(k) + gf256.cauchy(xs, ys)
    if kind == "vandermonde":
        # G = V * inv(V_top). Right-multiplying by an invertible matrix keeps "any k rows are
        # independent", and makes the top k rows the identity (systematic).
        v = gf256.vandermonde(n, k)
        return gf256.mat_mul(v, gf256.mat_inv(v[:k]))
    if kind == "naive":
        # The bug: identity on top of raw Vandermonde rows. Some k-subsets are singular.
        v = gf256.vandermonde(n, k)
        return gf256.identity(k) + v[k:]
    raise ValueError(kind)


class LRC(LinearCode):
    """Local Reconstruction Code LRC(k, l, r): l local XOR parities + r global parities."""

    def __init__(self, k: int, l: int, r: int):
        if k % l:
            raise ValueError("k must be divisible by l")
        self.l, self.r, self.group = l, r, k // l
        self.name = f"LRC({k},{l},{r})"
        local_rows = [[1 if j // self.group == g else 0 for j in range(k)] for g in range(l)]
        global_rows = lrc_global_rows(k, self.group, r)
        super().__init__(k, gf256.identity(k) + local_rows + global_rows)

    def group_of(self, i: int) -> Optional[int]:
        if i < self.k:
            return i // self.group
        if i < self.k + self.l:
            return i - self.k
        return None                      # global parity: belongs to no local group

    def group_members(self, g: int) -> List[int]:
        return list(range(g * self.group, (g + 1) * self.group)) + [self.k + g]

    def repair_reads(self, lost_index: int) -> int:
        g = self.group_of(lost_index)
        return self.group if g is not None else self.k

    def local_repair(self, lost_index: int, shards: Dict[int, bytes]) -> bytes:
        """Rebuild one data/local-parity shard by XOR of the rest of its group."""
        g = self.group_of(lost_index)
        assert g is not None, "global parities have no local group"
        others = [i for i in self.group_members(g) if i != lost_index]
        acc = shards[others[0]]
        for i in others[1:]:
            acc = gf256.xor_bytes(acc, shards[i])
        return acc


def lrc_global_rows(k: int, group: int, r: int) -> Matrix:
    """Global parity rows. Parity t gives data shard j the coefficient alpha_j^(t+1).

    Azure's trick (Huang et al. 2012) for two groups: draw group 0's alphas from bytes that only
    use the low 4 bits (1, 2, 3, ...) and group 1's from bytes that only use the high 4 bits
    (16, 32, 48, ...). Then a sum of two alphas from one group can never equal a sum from the
    other group, which is exactly what makes "2 lost in each group" decodable: the code becomes
    maximally recoverable (every loss pattern that is decodable in principle is decodable).
    Other shapes fall back to a search for coefficients that survive every 3-loss pattern."""
    l = k // group
    if r == 2 and l == 2 and group <= 15:
        alphas = list(range(1, group + 1)) + [16 * a for a in range(1, group + 1)]
        rows = [[gf256.power(a, t + 1) for a in alphas] for t in range(r)]
        assert _all_small_losses_ok(k, group, rows)
        return rows
    for start in range(1, 200):
        alphas = [gf256.EXP[(start + 7 * j) % 255] for j in range(k)]
        rows = [[gf256.power(a, t + 1) for a in alphas] for t in range(r)]
        if _all_small_losses_ok(k, group, rows):
            return rows
    raise RuntimeError("no global coefficients found")


def _all_small_losses_ok(k: int, group: int, global_rows: Matrix) -> bool:
    l = k // group
    local = [[1 if j // group == g else 0 for j in range(k)] for g in range(l)]
    gen = gf256.identity(k) + local + global_rows
    n = len(gen)
    for lost in itertools.combinations(range(n), 3):
        survivors = [gen[i] for i in range(n) if i not in lost]
        if gf256.rank(survivors) < k:
            return False
    return True


# ------------------------------------------------------------------ bytes <-> shards

def split(data: bytes, k: int) -> Tuple[List[bytes], int]:
    """Cut data into k equal shards (zero-padded). Returns (shards, original length)."""
    size = max(1, -(-len(data) // k))
    padded = data + bytes(size * k - len(data))
    return [padded[i * size:(i + 1) * size] for i in range(k)], len(data)


def join(shards: Sequence[bytes], length: int) -> bytes:
    return b"".join(shards)[:length]


# ------------------------------------------------------------------ analysis helpers

def recoverable_fraction(code: LinearCode, losses: int) -> Tuple[int, int]:
    """(recoverable patterns, total patterns) over every set of `losses` lost shards."""
    ok = total = 0
    for lost in itertools.combinations(range(code.n), losses):
        total += 1
        ok += code.recoverable(set(lost))
    return ok, total


def mean_repair_reads(code: LinearCode) -> float:
    return sum(code.repair_reads(i) for i in range(code.n)) / code.n


def main() -> None:
    rng = random.Random(7)
    data = rng.randbytes(1_000_000)
    print("Encode / lose / decode 1 MB with each code")
    print(f"  {'code':<14}{'overhead':>9}{'tolerates':>10}{'repair reads':>13}"
          f"{'encode':>9}{'decode':>9}")
    for code in (ReedSolomon(4, 2), ReedSolomon(6, 3), ReedSolomon(10, 4), LRC(12, 2, 2),
                 ReedSolomon(17, 3)):
        shards_in, length = split(data, code.k)
        t0 = time.perf_counter()
        shards = code.encode(shards_in)
        t_enc = time.perf_counter() - t0
        lost = set(rng.sample(range(code.n), code.m if code.name.startswith("RS") else 3))
        survivors = {i: s for i, s in enumerate(shards) if i not in lost}
        t0 = time.perf_counter()
        out = join(code.decode(survivors), length)
        t_dec = time.perf_counter() - t0
        assert out == data
        print(f"  {code.name:<14}{code.overhead:>8.2f}x{len(lost):>10}"
              f"{mean_repair_reads(code):>13.1f}{t_enc * 1e3:>7.0f}ms{t_dec * 1e3:>7.0f}ms")

    print("\nNaive [I ; Vandermonde] is not MDS: singular k-subsets out of all C(n, k)")
    for k, m in ((4, 2), (6, 3), (10, 4)):
        for kind in ("naive", "vandermonde", "cauchy"):
            code = ReedSolomon(k, m, kind)
            ok, total = recoverable_fraction(code, m)
            print(f"  RS({k},{m}) {kind:<12} {total - ok:>4} of {total} loss patterns of size {m}"
                  f" are unrecoverable")

    lrc = LRC(12, 2, 2)
    print(f"\n{lrc.name}: overhead {lrc.overhead:.3f}x (same as RS(12,4))")
    for losses in (1, 2, 3, 4):
        ok, total = recoverable_fraction(lrc, losses)
        print(f"  {losses} lost shards: {ok}/{total} patterns recoverable ({ok / total:.1%})")
    print(f"  repair reads: data shard {lrc.repair_reads(0)}, local parity "
          f"{lrc.repair_reads(12)}, global parity {lrc.repair_reads(14)}; "
          f"RS(12,4): {ReedSolomon(12, 4).repair_reads(0)}")


if __name__ == "__main__":
    main()
