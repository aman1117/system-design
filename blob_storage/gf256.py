"""
GF(256): the finite field that every Reed-Solomon storage code (S3, Azure, HDFS, Backblaze,
Ceph, ISA-L) does its arithmetic in.

What it builds:
  - field arithmetic on bytes: add (XOR), mul/div/inv/pow via log/exp tables
  - mul_slow(): the textbook definition (carry-less multiply, reduce mod the polynomial),
    used by the check as the reference for the fast table version
  - matrices over GF(256): multiply, Gauss-Jordan inverse, rank, Vandermonde and Cauchy
  - mul_bytes()/xor_bytes(): whole-shard operations at C speed via bytes.translate and
    big-integer XOR (the trick that makes pure-Python erasure coding usable)

Key idea: a byte is a polynomial of degree < 8 with bits as coefficients. Adding is XOR (no
carries, every element is its own negative). Multiplying is polynomial multiplication reduced
modulo an irreducible degree-8 polynomial, here x^8 + x^4 + x^3 + x^2 + 1 (0x11d). Because 0x11d
is primitive, the element 2 (the polynomial "x") generates all 255 non-zero bytes:
2^0, 2^1, ..., 2^254. So every non-zero a = 2^log(a), and a * b = 2^(log a + log b): two table
lookups and an add. Division and inverse follow, which is what makes "solve a linear system of
bytes" (= decode an erasure code) possible.

Run:
    python blob_storage/gf256.py
"""
from __future__ import annotations

from typing import List, Sequence

POLY = 0x11D          # x^8 + x^4 + x^3 + x^2 + 1, primitive over GF(2)
GENERATOR = 2

EXP = [0] * 512       # EXP[i] = 2^i; doubled so EXP[log a + log b] needs no "mod 255"
LOG = [0] * 256       # LOG[a] = i such that 2^i = a (LOG[0] is undefined, never used)


def _build_tables() -> None:
    x = 1
    for i in range(255):
        EXP[i] = x
        LOG[x] = i
        x <<= 1                    # multiply by the generator "x"
        if x & 0x100:              # degree 8 appeared: reduce modulo the polynomial
            x ^= POLY
    for i in range(255, 512):
        EXP[i] = EXP[i - 255]


_build_tables()


def add(a: int, b: int) -> int:
    """Addition and subtraction are the same operation: XOR."""
    return a ^ b


def mul(a: int, b: int) -> int:
    if a == 0 or b == 0:
        return 0
    return EXP[LOG[a] + LOG[b]]


def mul_slow(a: int, b: int) -> int:
    """Reference multiply straight from the definition: shift-and-XOR, reduce on overflow."""
    result = 0
    while b:
        if b & 1:
            result ^= a
        a <<= 1
        if a & 0x100:
            a ^= POLY
        b >>= 1
    return result


def inv(a: int) -> int:
    if a == 0:
        raise ZeroDivisionError("0 has no inverse in GF(256)")
    return EXP[255 - LOG[a]]


def div(a: int, b: int) -> int:
    if b == 0:
        raise ZeroDivisionError("division by zero in GF(256)")
    if a == 0:
        return 0
    return EXP[LOG[a] + 255 - LOG[b]]


def power(a: int, n: int) -> int:
    if n == 0:
        return 1
    if a == 0:
        return 0
    return EXP[(LOG[a] * n) % 255]


# ---------------------------------------------------------------- whole-shard operations

# MUL_TABLE[c] is a 256-byte translation table: byte x -> c * x. bytes.translate() applies it
# to a whole shard in C, so "multiply a 1 MB shard by a constant" is one call, not a loop.
MUL_TABLE = [bytes(mul(c, x) for x in range(256)) for c in range(256)]


def mul_bytes(c: int, data: bytes) -> bytes:
    """Every byte of data multiplied by the constant c."""
    if c == 0:
        return bytes(len(data))
    if c == 1:
        return bytes(data)
    return data.translate(MUL_TABLE[c])


def xor_bytes(a: bytes, b: bytes) -> bytes:
    """Bytewise XOR (= GF(256) addition of two vectors) via one big-integer XOR."""
    n = len(a)
    return (int.from_bytes(a, "little") ^ int.from_bytes(b, "little")).to_bytes(n, "little")


def dot_shards(coefs: Sequence[int], shards: Sequence[bytes]) -> bytes:
    """sum_j coefs[j] * shards[j]: one row of a matrix times a column of shards."""
    size = len(shards[0])
    acc = 0
    for c, s in zip(coefs, shards):
        if c:
            acc ^= int.from_bytes(mul_bytes(c, s), "little")
    return acc.to_bytes(size, "little")


# ---------------------------------------------------------------- matrices over GF(256)

Matrix = List[List[int]]


def identity(n: int) -> Matrix:
    return [[1 if i == j else 0 for j in range(n)] for i in range(n)]


def mat_mul(a: Matrix, b: Matrix) -> Matrix:
    rows, inner, cols = len(a), len(b), len(b[0])
    out = [[0] * cols for _ in range(rows)]
    for i in range(rows):
        for t in range(inner):
            ait = a[i][t]
            if ait == 0:
                continue
            row_b, row_o = b[t], out[i]
            for j in range(cols):
                if row_b[j]:
                    row_o[j] ^= mul(ait, row_b[j])
    return out


def mat_inv(m: Matrix) -> Matrix:
    """Inverse of a square matrix over GF(256) (lists of byte ints) by Gauss-Jordan on [M | I];
    raises ValueError if M is singular. Field ops only: add/subtract = XOR, scale with mul/inv.
    Must not mutate M. README sections 4-5 (decode = invert k surviving rows); graded by
    blob_check.py section 1 "M * inv(M) == I" and every RS/LRC decode in section 2."""
    n = len(m)
    aug = [list(row) + [1 if i == j else 0 for j in range(n)] for i, row in enumerate(m)]
    for col in range(n):
        pivot = next((r for r in range(col, n) if aug[r][col]), None)
        if pivot is None:
            raise ValueError("singular matrix")
        aug[col], aug[pivot] = aug[pivot], aug[col]
        scale = inv(aug[col][col])
        aug[col] = [mul(scale, x) for x in aug[col]]
        for r in range(n):
            if r != col and aug[r][col]:
                f = aug[r][col]
                aug[r] = [x ^ mul(f, y) for x, y in zip(aug[r], aug[col])]
    return [row[n:] for row in aug]


def rank(m: Matrix) -> int:
    """Row rank by Gaussian elimination (works for any shape)."""
    rows = [list(r) for r in m]
    if not rows:
        return 0
    r = 0
    for col in range(len(rows[0])):
        pivot = next((i for i in range(r, len(rows)) if rows[i][col]), None)
        if pivot is None:
            continue
        rows[r], rows[pivot] = rows[pivot], rows[r]
        scale = inv(rows[r][col])
        rows[r] = [mul(scale, x) for x in rows[r]]
        for i in range(len(rows)):
            if i != r and rows[i][col]:
                f = rows[i][col]
                rows[i] = [x ^ mul(f, y) for x, y in zip(rows[i], rows[r])]
        r += 1
        if r == len(rows):
            break
    return r


def vandermonde(rows: int, cols: int) -> Matrix:
    """V[i][j] = i^j over GF(256) (with 0^0 = 1). Any `cols` rows are linearly independent
    because the evaluation points 0, 1, ..., rows-1 are distinct field elements."""
    return [[power(i, j) for j in range(cols)] for i in range(rows)]


def cauchy(xs: Sequence[int], ys: Sequence[int]) -> Matrix:
    """C[i][j] = 1 / (x_i + y_j). Needs all x's and y's distinct; then EVERY square
    submatrix of C is invertible, which is exactly the MDS property an erasure code needs."""
    return [[inv(x ^ y) for y in ys] for x in xs]


def show(m: Matrix) -> str:
    return "\n".join(" ".join(f"{x:3d}" for x in row) for row in m)


def main() -> None:
    print("GF(256) with polynomial 0x11d, generator 2")
    print("  first powers of 2:", [EXP[i] for i in range(12)])
    print("  2^8 = 0x100 reduced by 0x11d -> 0x1d =", EXP[8])
    a, b = 0x57, 0x83
    print(f"  0x{a:02x} * 0x{b:02x} = 0x{mul(a, b):02x} (tables) = 0x{mul_slow(a, b):02x} (shift-and-xor)")
    print(f"  inv(0x{a:02x}) = 0x{inv(a):02x};  0x{a:02x} * inv = {mul(a, inv(a))}")
    print(f"  0x{a:02x} + 0x{a:02x} = {add(a, a)}  (every element is its own negative)")
    v = vandermonde(4, 4)
    print("\nVandermonde 4x4 (rows = points 0..3, columns = powers 0..3):")
    print(show(v))
    print("its inverse:")
    print(show(mat_inv(v)))
    print("V * V^-1 == I:", mat_mul(v, mat_inv(v)) == identity(4))
    shard = bytes(range(16))
    print("\nmul_bytes(3, 00..0f) =", mul_bytes(3, shard).hex(" "))


if __name__ == "__main__":
    main()
