"""
Row store vs column store, and the encodings that make column stores small and fast (the ideas
inside Parquet, ORC, Dremel/BigQuery, Snowflake, ClickHouse, DuckDB and Redshift).

Key idea: an analytical query touches few columns of many rows, e.g.

    SELECT SUM(amount) FROM events WHERE country = 'IN'

A row store reads every byte of every row; a column store reads two columns. Then, because a
column holds values of ONE type that are often repetitive or sorted, it compresses far better:

    dictionary   'United States' -> 3            (+ a 20-entry dictionary per column chunk)
    bit-packing  codes 0..19 need 5 bits, not 8, 32 or 128
    RLE          runs (value, count): a sorted column of 20 distinct values = 20 runs
    delta+varint sorted timestamps 1700000000, 1700000003, ... -> deltas 3, 1, 4 -> 1 byte each
    zone maps    min/max per row group: skip groups that cannot match (Parquet statistics)

and the predicate can run on the *encoded* data (compare the code 7, not the string 'IN'),
one tight loop per column ("vectorized execution") instead of one interpreted step per row.

Run:
    python storage_engines/columnar.py
"""
from __future__ import annotations

import random
import struct
import time

COUNTRIES = ["US", "IN", "BR", "GB", "DE", "FR", "JP", "ID", "MX", "CA", "NG", "PH", "VN", "TR",
             "IT", "ES", "KR", "AR", "EG", "PL"]
DEVICES = ["android", "ios", "web"]
ROW = struct.Struct("<qqi16s8si")  # event_id, ts, user_id, country, device, amount = 48 B


def make_events(n: int, seed: int = 0) -> list:
    """Rows sorted by time, country skewed (Zipf-like), like a real clickstream."""
    rng = random.Random(seed)
    weights = [1.0 / (i + 1) for i in range(len(COUNTRIES))]
    ts = 1_700_000_000
    rows = []
    countries = rng.choices(COUNTRIES, weights, k=n)
    for i in range(n):
        ts += rng.choice((0, 1, 1, 2, 3, 5))
        rows.append((i, ts, rng.randrange(1, 100_000), countries[i],
                     DEVICES[rng.randrange(3)], rng.randrange(100, 100_000)))
    return rows


# ---------------------------------------------------------------- encodings

def rle_encode(values: list) -> list:
    out = []
    for v in values:
        if out and out[-1][0] == v:
            out[-1][1] += 1
        else:
            out.append([v, 1])
    return [(v, n) for v, n in out]


def rle_decode(runs: list) -> list:
    out = []
    for v, n in runs:
        out.extend([v] * n)
    return out


def dict_encode(values: list) -> tuple:
    dictionary, codes, index = [], [], {}
    for v in values:
        if v not in index:
            index[v] = len(dictionary)
            dictionary.append(v)
        codes.append(index[v])
    return dictionary, codes


def bitpack(codes: list, bits: int) -> bytes:
    acc, nacc, out = 0, 0, bytearray()
    for c in codes:
        acc |= c << nacc
        nacc += bits
        while nacc >= 8:
            out.append(acc & 0xFF)
            acc >>= 8
            nacc -= 8
    if nacc:
        out.append(acc & 0xFF)
    return bytes(out)


def bitunpack(data: bytes, bits: int, n: int) -> list:
    out, acc, nacc, mask, pos = [], 0, 0, (1 << bits) - 1, 0
    while len(out) < n:
        while nacc < bits:
            acc |= data[pos] << nacc
            pos += 1
            nacc += 8
        out.append(acc & mask)
        acc >>= bits
        nacc -= bits
    return out


def varint(n: int) -> bytes:
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def delta_varint_encode(ints: list) -> bytes:
    """For sorted integers: store the first value, then the (small) deltas as varints."""
    out, prev = bytearray(), 0
    for x in ints:
        d = x - prev
        out += varint((d << 1) ^ (d >> 63))  # zig-zag so negative deltas stay small
        prev = x
    return bytes(out)


def delta_varint_decode(data: bytes) -> list:
    out, prev, pos = [], 0, 0
    while pos < len(data):
        shift = result = 0
        while True:
            b = data[pos]
            pos += 1
            result |= (b & 0x7F) << shift
            shift += 7
            if not b & 0x80:
                break
        d = (result >> 1) ^ -(result & 1)
        prev += d
        out.append(prev)
    return out


# ------------------------------------------------------------- the layouts

class RowStore:
    def __init__(self, rows: list):
        self.data = b"".join(ROW.pack(r[0], r[1], r[2], r[3].encode(), r[4].encode(), r[5])
                             for r in rows)
        self.n = len(rows)

    def sum_where_country(self, country: str) -> tuple:
        """Every byte of every row is read and every row is decoded."""
        c = country.encode().ljust(16, b"\0")
        total = sum(r[5] for r in ROW.iter_unpack(self.data) if r[3] == c)
        return total, len(self.data)


class ColumnStore:
    """Each column stored separately; optionally encoded; row groups with min/max zone maps."""

    def __init__(self, rows: list, encoded: bool = True, group: int = 10_000):
        self.n, self.encoded, self.group = len(rows), encoded, group
        cols = list(zip(*rows))
        self.raw_sizes = {"event_id": 8 * self.n, "ts": 8 * self.n, "user_id": 4 * self.n,
                          "country": 16 * self.n, "device": 8 * self.n, "amount": 4 * self.n}
        self.amount = list(cols[5])
        self.ts = list(cols[1])
        self.country_dict, codes = dict_encode(list(cols[3]))
        self.country_bits = max(1, (len(self.country_dict) - 1).bit_length())
        self.country_codes = bytes(codes)  # one byte per code: scanned with C-speed methods
        self.zone = [(self.ts[i], self.ts[min(i + group, self.n) - 1])
                     for i in range(0, self.n, group)]
        dev_dict, dev_codes = dict_encode(list(cols[4]))
        self.sizes = dict(self.raw_sizes)
        if encoded:
            self.sizes = {
                "event_id": len(delta_varint_encode(list(cols[0]))),
                "ts": len(delta_varint_encode(self.ts)),
                "user_id": 4 * self.n,
                "country": len(bitpack(codes, self.country_bits)) + sum(
                    len(s) for s in self.country_dict),
                "device": len(bitpack(dev_codes, 2)) + sum(len(s) for s in dev_dict),
                "amount": 4 * self.n,
            }

    def total_bytes(self) -> int:
        return sum(self.sizes.values())

    def sum_where_country(self, country: str) -> tuple:
        """Read 2 columns; compare 1-byte codes, not 16-byte strings."""
        if country not in self.country_dict:
            return 0, self.sizes["country"]
        code = self.country_dict.index(country)
        codes, amount = self.country_codes, self.amount
        total = sum(amount[i] for i in range(self.n) if codes[i] == code)
        return total, self.sizes["country"] + self.sizes["amount"]

    def count_where_country_vectorized(self, country: str) -> int:
        """The predicate as one call into C over the whole column: a stand-in for SIMD."""
        return self.country_codes.count(self.country_dict.index(country))

    def sum_where_ts(self, lo: int, hi: int) -> tuple:
        """Zone maps: only row groups whose [min, max] overlaps [lo, hi] are read."""
        total, groups = 0, 0
        for g, (mn, mx) in enumerate(self.zone):
            if mx < lo or mn > hi:
                continue
            groups += 1
            start = g * self.group
            for i in range(start, min(start + self.group, self.n)):
                if lo <= self.ts[i] <= hi:
                    total += self.amount[i]
        per_row = (self.sizes["ts"] + self.sizes["amount"]) / self.n
        return total, int(groups * self.group * per_row), groups


def main() -> None:
    n = 200_000
    rows = make_events(n)
    rs, cs_raw, cs = RowStore(rows), ColumnStore(rows, encoded=False), ColumnStore(rows)
    print(f"{n:,} events, 6 columns. Query: SELECT SUM(amount) WHERE country = 'IN'\n")
    t0 = time.perf_counter()
    a, b_row = rs.sum_where_country("IN")
    t_row = time.perf_counter() - t0
    _, b_raw = cs_raw.sum_where_country("IN")
    t0 = time.perf_counter()
    c, b_col = cs.sum_where_country("IN")
    t_col = time.perf_counter() - t0
    assert a == c
    print(f"  row store              {b_row / 1e6:6.2f} MB scanned   {t_row * 1e3:6.0f} ms")
    print(f"  column store, raw      {b_raw / 1e6:6.2f} MB scanned")
    print(f"  column store, encoded  {b_col / 1e6:6.2f} MB scanned   {t_col * 1e3:6.0f} ms"
          f"   ({b_row / b_col:.0f}x fewer bytes)")
    t0 = time.perf_counter()
    loop = sum(1 for r in rows if r[3] == "IN")
    t_loop = time.perf_counter() - t0
    t0 = time.perf_counter()
    vec = cs.count_where_country_vectorized("IN")
    t_vec = time.perf_counter() - t0
    assert loop == vec
    print(f"\nCOUNT(*) WHERE country='IN': row-at-a-time loop {t_loop * 1e3:.1f} ms, "
          f"one C call over the code column {t_vec * 1e3:.2f} ms ({t_loop / t_vec:.0f}x)")
    print("\nColumn sizes (bytes)     raw    encoded   encoding")
    how = {"event_id": "delta + varint", "ts": "delta + varint", "user_id": "plain",
           "country": f"dictionary + {cs.country_bits}-bit packing", "device": "dictionary + 2-bit",
           "amount": "plain"}
    for col in cs.sizes:
        print(f"  {col:<10} {cs.raw_sizes[col]:>12,} {cs.sizes[col]:>10,}   {how[col]}")
    print(f"  {'total':<10} {sum(cs.raw_sizes.values()):>12,} {cs.total_bytes():>10,}   "
          f"({sum(cs.raw_sizes.values()) / cs.total_bytes():.1f}x smaller)")
    by_country = sorted(rows, key=lambda r: (r[3], r[1]))
    runs = rle_encode([r[3] for r in by_country])
    print(f"\nRLE of the country column: {len(rle_encode([r[3] for r in rows])):,} runs in "
          f"time order, {len(runs)} runs once the table is sorted by country")
    lo, hi = rows[n // 2][1], rows[n // 2 + 5000][1]
    _, scanned, groups = cs.sum_where_ts(lo, hi)
    print(f"Zone maps: WHERE ts in a 5,000-row window reads {groups} of {len(cs.zone)} row groups"
          f" ({scanned / 1e3:.0f} KB)")


if __name__ == "__main__":
    main()
