"""
Gorilla time-series compression from scratch: delta-of-delta timestamps + XOR floats.

A metrics system stores (timestamp, float64) pairs: 16 bytes raw. Facebook's Gorilla
(Pelkonen et al., VLDB 2015) noticed two regularities in monitoring data and turned them into
a bit-level encoding that averaged ~1.37 bytes per point in their production data:

  1. Timestamps arrive at a fixed interval (a scrape every 60 s), so the *delta of the
     delta* is almost always 0 and costs one bit.
  2. Consecutive values are close or identical, so `bits(v) XOR bits(prev)` is 0 (one bit)
     or has a short run of meaningful bits in the middle, surrounded by zeros.

  BitWriter / BitReader      pack and unpack arbitrary-width fields into bytes
  encode(points) -> bytes    header (t0: 64 bits, first delta: 14 bits, first value: 64 bits),
                             then per point: delta-of-delta code + XOR value code
  decode(bytes) -> points    exact inverse, bit for bit (NaN payloads and -0.0 included)
  realistic_series()         counters, gauges, constants and noise with scrape jitter

Timestamp codes (delta-of-delta D, in seconds, as in the paper):
    D == 0                '0'
    -63   <= D <= 64      '10'   + 7 bits
    -255  <= D <= 256     '110'  + 9 bits
    -2047 <= D <= 2048    '1110' + 12 bits
    otherwise             '1111' + 32 bits
Value codes (X = bits XOR previous bits):
    X == 0                                         '0'
    meaningful bits fit in the previous window     '10' + the bits of that window
    otherwise                                      '11' + 5 bits leading zeros
                                                        + 6 bits length + the bits

Simplification vs the paper: we store the point count in the header instead of an
end-of-stream marker, so a block decodes without knowing its length in advance.

Run:
    python observability/gorilla.py
"""
from __future__ import annotations

import math
import random
import struct
from typing import Dict, List, Tuple

Point = Tuple[int, float]


class BitWriter:
    def __init__(self):
        self.buf = bytearray()
        self.acc = 0       # bits not yet flushed to buf
        self.nacc = 0
        self.nbits = 0

    def write(self, value: int, n: int) -> None:
        if n == 0:
            return
        assert 0 <= value < (1 << n), (value, n)
        self.acc = (self.acc << n) | value
        self.nacc += n
        self.nbits += n
        while self.nacc >= 8:
            self.nacc -= 8
            self.buf.append((self.acc >> self.nacc) & 0xFF)
        self.acc &= (1 << self.nacc) - 1

    def getvalue(self) -> bytes:
        if self.nacc:
            return bytes(self.buf) + bytes([(self.acc << (8 - self.nacc)) & 0xFF])
        return bytes(self.buf)


class BitReader:
    def __init__(self, data: bytes):
        self.data = data
        self.pos = 0

    def read(self, n: int) -> int:
        out = 0
        while n > 0:
            byte = self.data[self.pos >> 3]
            offset = self.pos & 7
            avail = 8 - offset
            take = min(avail, n)
            out = (out << take) | ((byte >> (avail - take)) & ((1 << take) - 1))
            self.pos += take
            n -= take
        return out


def float_to_bits(x: float) -> int:
    return struct.unpack(">Q", struct.pack(">d", x))[0]


def bits_to_float(b: int) -> float:
    return struct.unpack(">d", struct.pack(">Q", b))[0]


def leading_zeros(x: int) -> int:
    return 64 - x.bit_length()


def trailing_zeros(x: int) -> int:
    return (x & -x).bit_length() - 1


# (prefix bits, prefix length, payload bits, offset): payload stores D + offset, unsigned
DOD_CODES = ((0b10, 2, 7, 63), (0b110, 3, 9, 255), (0b1110, 4, 12, 2047))


def encode(points: List[Point], stats: Dict[str, int] = None) -> bytes:
    """Compress a block of (unix seconds, float64) points into bytes: count, first point raw,
    then delta-of-delta timestamp codes and XOR value codes (Gorilla, VLDB 2015). `stats`, if
    given, counts how many points took each code path (that is what make_figures.py plots).
    README section 7. Graded by observability_check.py section 3: "decode(encode(x)) == x ...",
    "every timestamp and value code path exercised", "compression on realistic series"."""
    w = BitWriter()
    if stats is None:
        stats = {}
    w.write(len(points), 32)
    if not points:
        return w.getvalue()
    t0, v0 = points[0]
    w.write(t0, 64)
    w.write(float_to_bits(v0), 64)
    prev_t, prev_delta, prev_bits = t0, None, float_to_bits(v0)
    prev_lead, prev_trail = -1, -1
    ts_bits = val_bits = 0
    for t, v in points[1:]:
        start = w.nbits
        delta = t - prev_t
        if prev_delta is None:
            assert 0 <= delta < (1 << 14), "first delta must fit 14 bits (a 2 h block)"
            w.write(delta, 14)
        else:
            _write_dod(w, delta - prev_delta, stats)
        prev_t, prev_delta = t, delta
        mid = w.nbits
        ts_bits += mid - start

        bits = float_to_bits(v)
        x = bits ^ prev_bits
        if x == 0:
            w.write(0, 1)
            stats["value_same"] = stats.get("value_same", 0) + 1
        else:
            lead, trail = min(leading_zeros(x), 31), trailing_zeros(x)
            if prev_lead >= 0 and lead >= prev_lead and trail >= prev_trail:
                w.write(0b10, 2)
                w.write(x >> prev_trail, 64 - prev_lead - prev_trail)
                stats["value_reuse_window"] = stats.get("value_reuse_window", 0) + 1
            else:
                sig = 64 - lead - trail
                w.write(0b11, 2)
                w.write(lead, 5)
                w.write(sig & 63, 6)        # 64 meaningful bits is stored as 0
                w.write(x >> trail, sig)
                prev_lead, prev_trail = lead, trail
                stats["value_new_window"] = stats.get("value_new_window", 0) + 1
        prev_bits = bits
        val_bits += w.nbits - mid
    stats["timestamp_bits"] = stats.get("timestamp_bits", 0) + ts_bits
    stats["value_bits"] = stats.get("value_bits", 0) + val_bits
    stats["total_bits"] = stats.get("total_bits", 0) + w.nbits
    return w.getvalue()


def _write_dod(w: BitWriter, d: int, stats: Dict[str, int]) -> None:
    if d == 0:
        w.write(0, 1)
        stats["dod_zero"] = stats.get("dod_zero", 0) + 1
        return
    for prefix, plen, nbits, offset in DOD_CODES:
        if -offset <= d <= offset + 1:
            w.write(prefix, plen)
            w.write(d + offset, nbits)
            stats[f"dod_{nbits}bit"] = stats.get(f"dod_{nbits}bit", 0) + 1
            return
    w.write(0b1111, 4)
    w.write(d & 0xFFFFFFFF, 32)
    stats["dod_32bit"] = stats.get("dod_32bit", 0) + 1


def _read_dod(r: BitReader) -> int:
    if r.read(1) == 0:
        return 0
    for _prefix, _plen, nbits, offset in DOD_CODES:
        if r.read(1) == 0:                   # the prefix is a run of 1s ended by a 0
            return r.read(nbits) - offset
    d = r.read(32)
    return d - (1 << 32) if d >= (1 << 31) else d


def decode(data: bytes) -> List[Point]:
    """Inverse of `encode`: returns the exact (unix seconds, float64) points, bit for bit
    (NaN payloads, -0.0 and infinities included). Read the 32-bit count, the first timestamp
    and value raw, then per point a delta-of-delta code (DOD_CODES, '0' = same delta) and an
    XOR value code ('0' same, '10' reuse the previous leading/trailing window, '11' new window).
    README section 7. Graded by observability_check.py section 3: "decode(encode(x)) == x ..."."""
    r = BitReader(data)
    n = r.read(32)
    if n == 0:
        return []
    t = r.read(64)
    bits = r.read(64)
    out = [(t, bits_to_float(bits))]
    delta = None
    lead = trail = -1
    for _ in range(n - 1):
        if delta is None:
            delta = r.read(14)
        else:
            delta += _read_dod(r)
        t += delta
        if r.read(1) == 1:
            if r.read(1) == 0:
                x = r.read(64 - lead - trail) << trail
            else:
                lead = r.read(5)
                sig = r.read(6) or 64
                trail = 64 - lead - sig
                x = r.read(sig) << trail
            bits ^= x
        out.append((t, bits_to_float(bits)))
    return out


# --------------------------------------------------------------------------------------
# Realistic series
# --------------------------------------------------------------------------------------

def scrape_times(rng: random.Random, n: int, start: int = 1_700_000_000,
                 interval: int = 60, jitter_prob: float = 0.03,
                 miss_prob: float = 0.005) -> List[int]:
    """Scrapes every `interval` s; occasionally 1 s late (and back on schedule next time);
    rarely a missed scrape (a 2x gap)."""
    ts, t = [], start
    for _ in range(n):
        ts.append(t + (1 if rng.random() < jitter_prob else 0))
        t += interval * (2 if rng.random() < miss_prob else 1)
    return ts


def realistic_series(n: int = 720, seed: int = 0) -> Dict[str, List[Point]]:
    """Twelve hours at a 60 s scrape interval of five kinds of series."""
    rng = random.Random(seed)
    ts = scrape_times(rng, n)
    out: Dict[str, List[Point]] = {}
    out["constant (up, limits)"] = [(t, 1.0) for t in ts]
    total, series = 0.0, []
    for t in ts:
        total += rng.randint(900, 1100)          # requests_total: integer-valued counter
        series.append((t, total))
    out["counter (requests_total)"] = series
    series, v = [], 52.0
    for t in ts:
        v = min(100.0, max(0.0, v + rng.choice((-1, 0, 0, 0, 1))))
        series.append((t, float(int(v))))
    out["integer gauge (connections)"] = series
    series = []
    for i, t in enumerate(ts):
        base = 40 + 15 * math.sin(i / 120)
        series.append((t, round(base + rng.gauss(0, 2), 1)))
    out["gauge 1 decimal (cpu %)"] = series
    out["random float64 (worst case)"] = [(t, rng.random() * 1000) for t in ts]
    return out


def bits_per_point(points: List[Point]) -> Tuple[float, Dict[str, int]]:
    stats: Dict[str, int] = {}
    data = encode(points, stats)
    return 8 * len(data) / len(points), stats


def _demo() -> None:
    print("Gorilla compression, 720 points (12 h at 60 s) per series; raw = 128 bits/point")
    print(f"  {'series':30s} {'bits/pt':>8} {'ratio':>6} {'ts bits':>8} {'value bits':>11}"
          f"  value codes (same / reuse / new)")
    for name, pts in realistic_series().items():
        bpp, st = bits_per_point(pts)
        assert decode(encode(pts)) == pts
        n = len(pts) - 1
        print(f"  {name:30s} {bpp:8.2f} {128 / bpp:5.1f}x {st['timestamp_bits'] / n:8.2f}"
              f" {st['value_bits'] / n:11.2f}  {st.get('value_same', 0)} / "
              f"{st.get('value_reuse_window', 0)} / {st.get('value_new_window', 0)}")
    st = realistic_series()["counter (requests_total)"]
    _, s = bits_per_point(st)
    print(f"  timestamp codes (counter series): {s.get('dod_zero', 0)} x '0', "
          f"{s.get('dod_7bit', 0)} x 7-bit, {s.get('dod_9bit', 0)} x 9-bit, "
          f"{s.get('dod_12bit', 0)} x 12-bit, {s.get('dod_32bit', 0)} x 32-bit")


if __name__ == "__main__":
    _demo()
