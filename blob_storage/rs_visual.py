"""
Watch Reed-Solomon work byte by byte: encode 4 data shards into 6, lose 2, rebuild them.

Step by step in your terminal:
  1. a 24-byte message cut into k = 4 data shards of 6 bytes
  2. the 6 x 4 systematic generator matrix [I ; Cauchy]
  3. one parity byte computed by hand: products via the log/exp tables, sums via XOR
  4. the 6 shards on 6 "nodes"
  5. two nodes die (a data shard and a parity shard)
  6. pick 4 survivors, take their 4 rows of the generator, invert that 4 x 4 matrix
  7. rebuild the lost data byte by byte and re-encode the lost parity
  8. lose a third shard: RS(4,2) refuses cleanly instead of returning garbage

Run:
    python blob_storage/rs_visual.py              (press Enter for the next step)
    python blob_storage/rs_visual.py --no-pause
    python blob_storage/rs_visual.py --message "any text you like" --lose 0 5
"""
from __future__ import annotations

import argparse
import sys
from typing import List, Sequence

import gf256
from reed_solomon import DecodeError, ReedSolomon, join, split

PAUSE = True
TTY = sys.stdout.isatty()


def bold(s: str) -> str:
    return f"\033[1m{s}\033[0m" if TTY else s


def pause() -> None:
    if PAUSE and sys.stdin.isatty():
        input("  [Enter] ")


def step(n: int, title: str) -> None:
    print()
    print(bold(f"── Step {n}: {title} " + "─" * max(0, 60 - len(title))))


def ascii_of(b: bytes) -> str:
    return "".join(chr(x) if 32 <= x < 127 else "·" for x in b)


def shard_box(label: str, shard: bytes, lost: bool = False) -> List[str]:
    body = "  ✗ LOST ✗   " if lost else " ".join(f"{x:02x}" for x in shard)
    text = " " * 6 if lost else ascii_of(shard)
    width = max(len(body), 17) + 2
    return [f"┌{'─' * width}┐",
            f"│ {label:<{width - 2}} │",
            f"│ {body:<{width - 2}} │",
            f"│ {text:<{width - 2}} │",
            f"└{'─' * width}┘"]


def print_boxes(boxes: Sequence[List[str]]) -> None:
    per_row = 3 if len(boxes) > 4 else len(boxes)       # keep lines under ~70 columns
    for start in range(0, len(boxes), per_row):
        group = boxes[start:start + per_row]
        for row in range(len(group[0])):
            print("  " + " ".join(b[row] for b in group))


def print_matrix(m: Sequence[Sequence[int]], labels: Sequence[str], indent: str = "    ") -> None:
    for lab, row in zip(labels, m):
        print(f"{indent}{lab:>4} │ " + " ".join(f"{x:3d}" for x in row) + " │")


def show_product(coefs: Sequence[int], values: Sequence[int], names: Sequence[str]) -> int:
    """Print sum_j c_j * v_j with each GF(256) product spelled out via the log tables."""
    acc = 0
    for c, v, name in zip(coefs, values, names):
        p = gf256.mul(c, v)
        if c and v:
            how = (f"EXP[LOG[{c}] + LOG[{v}]] = EXP[{gf256.LOG[c]} + {gf256.LOG[v]}] "
                   f"= EXP[{gf256.LOG[c] + gf256.LOG[v]}]")
        else:
            how = "0 (a factor is 0)"
        print(f"      {c:3d} * {name}={v:3d}  ->  {how} = {p:3d}")
        acc ^= p
    terms = " ^ ".join(f"{gf256.mul(c, v)}" for c, v in zip(coefs, values))
    print(f"      sum (XOR): {terms} = {acc}")
    return acc


def main() -> None:
    global PAUSE
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-pause", action="store_true")
    ap.add_argument("--message", default="Erasure codes save $$$!")
    ap.add_argument("--lose", type=int, nargs=2, default=[1, 4])
    args = ap.parse_args()
    PAUSE = not args.no_pause
    k, m = 4, 2
    code = ReedSolomon(k, m)
    message = args.message.encode()
    data_shards, length = split(message, k)
    names = [f"D{i}" for i in range(k)] + [f"P{i}" for i in range(m)]

    step(1, f"cut the {length}-byte message into k = {k} data shards")
    print(f"  message: {message!r}")
    print_boxes([shard_box(f"{names[i]} ({len(s)} bytes)", s) for i, s in enumerate(data_shards)])
    print("  RS(4,2) will add m = 2 parity shards: 6 shards, any 4 of which rebuild everything.")
    print(f"  Storage overhead 6/4 = {code.overhead:.2f}x (3x replication: 3.00x for 2 losses).")
    pause()

    step(2, "the generator matrix G = [ I ; Cauchy ] (6 x 4)")
    print("  shard_i = sum_j G[i][j] * D_j   (in GF(256): * is a table lookup, + is XOR)")
    print_matrix(code.generator, names)
    print("  Top 4 rows = identity: the data shards are stored as-is (a 'systematic' code),")
    print("  so healthy reads never decode. Bottom rows: 1 / (x_i + y_j), Cauchy. Every square")
    print("  submatrix of a Cauchy matrix is invertible, hence ANY 4 rows of G are invertible.")
    pause()

    shards = code.encode(data_shards)
    step(3, "compute parity byte P0[0] by hand")
    col = [s[0] for s in data_shards]
    print(f"  byte 0 of each data shard: {col}  ({ascii_of(bytes(col))!r})")
    print(f"  P0[0] = G[4] · column = {code.generator[k]} · {col}")
    p00 = show_product(code.generator[k], col, [f"D{j}[0]" for j in range(k)])
    assert p00 == shards[k][0]
    print("  The encoder does exactly this for every byte column, 6 bytes x 2 parity rows,")
    print("  using bytes.translate(MUL_TABLE[c]) to multiply a whole shard in one C call.")
    pause()

    step(4, "six shards on six nodes (different racks / zones in real life)")
    print_boxes([shard_box(f"node {i}: {names[i]}", s) for i, s in enumerate(shards)])
    pause()

    lost = sorted(set(args.lose))
    step(5, f"nodes {lost[0]} and {lost[1]} die: {names[lost[0]]} and {names[lost[1]]} are gone")
    print_boxes([shard_box(f"node {i}: {names[i]}", s, lost=i in lost)
                 for i, s in enumerate(shards)])
    pause()

    survivors = {i: s for i, s in enumerate(shards) if i not in lost}
    rows = code.choose_rows(list(survivors))
    assert rows is not None
    sub = [code.generator[i] for i in rows]
    inv = gf256.mat_inv(sub)
    step(6, "take 4 surviving rows of G and invert that 4 x 4 matrix")
    print(f"  survivors used: {[names[i] for i in rows]}  (data rows first: they cost nothing)")
    print("  G restricted to those rows (survivors = G_sub · data):")
    print_matrix(sub, [names[i] for i in rows])
    print("  Gauss-Jordan over GF(256) gives G_sub^-1 (so data = G_sub^-1 · survivors):")
    print_matrix(inv, names[:k])
    print("  check: G_sub · G_sub^-1 == I ->", gf256.mat_mul(sub, inv) == gf256.identity(k))
    pause()

    step(7, "rebuild the lost shards")
    inputs = [survivors[i] for i in rows]
    rebuilt = {}
    for j in range(k):
        if j in survivors:
            continue
        col = [s[0] for s in inputs]
        print(f"  {names[j]}[0] = row {names[j]} of G_sub^-1 · byte 0 of "
              f"{[names[i] for i in rows]} = {inv[j]} · {col}")
        show_product(inv[j], col, [f"{names[i]}[0]" for i in rows])
        rebuilt[j] = gf256.dot_shards(inv[j], inputs)
        print(f"  all 6 bytes of {names[j]}: {rebuilt[j].hex(' ')}  ({ascii_of(rebuilt[j])!r})"
              f"  original: {shards[j].hex(' ')}  match: {rebuilt[j] == shards[j]}")
    full = code.reconstruct(survivors)
    for i in lost:
        if i >= k:
            print(f"  {names[i]} is re-encoded from the (now complete) data: {full[i].hex(' ')}"
                  f"  match: {full[i] == shards[i]}")
    print_boxes([shard_box(f"node {i}: {names[i]}" + (" (new)" if i in lost else ""), s)
                 for i, s in enumerate(full)])
    print(f"  message: {join(full[:k], length)!r}")
    print(f"  Repair read {k} shards ({k * len(shards[0])} bytes) to rebuild {len(lost)} "
          f"({len(lost) * len(shards[0])} bytes): the k-fold repair read that LRC reduces.")
    pause()

    step(8, "lose a third shard: more than m = 2 losses")
    third = next(i for i in range(code.n) if i not in lost)
    try:
        code.decode({i: s for i, s in survivors.items() if i != third})
        print("  decoded (should not happen)")
    except DecodeError as e:
        print(f"  also lose {names[third]}: DecodeError: {e}")
    print("  3 equations, 4 unknowns: no field arithmetic can recover the data. RS(4,2)")
    print("  survives ANY 2 losses and NO 3-loss pattern: an MDS code is all-or-nothing.")


if __name__ == "__main__":
    main()
