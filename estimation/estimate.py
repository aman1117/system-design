"""
Back-of-the-envelope estimation with units, so the arithmetic can't quietly lie.

What it builds: unit constants and human-readable formatters (bytes, counts, rates, times,
bits/s), a parser for quantities like "1.5 TB" or "250 us", the classic and modern latency
tables, a `Calc` that records every step of an estimate (name, value, unit, the arithmetic),
a capacity helper (`servers_needed`: utilization target, zone loss, N+2 spares) and three
worked examples that follow the same recipe:

    DAU -> requests/day -> average QPS -> peak QPS -> storage/day, /year (with replicas)
        -> bandwidth in/out -> cache size -> number of machines

Key idea: an estimate is a chain of multiplications. Write every factor down with its unit,
round aggressively (1 day ~ 10^5 s, 2^10 ~ 10^3), and keep the arithmetic visible so the
interviewer can check it and you can change one assumption and redo the chain in seconds.

Run:
    python estimation/estimate.py
"""
from __future__ import annotations

import math
import re

SECONDS_PER_DAY = 86_400
SECONDS_PER_MONTH = 30 * SECONDS_PER_DAY
SECONDS_PER_YEAR = 365 * SECONDS_PER_DAY

KB, MB, GB, TB, PB, EB = (10 ** (3 * i) for i in range(1, 7))
KiB, MiB, GiB, TiB, PiB, EiB = (2 ** (10 * i) for i in range(1, 7))

# The classic table, as popularised by Jeff Dean and Peter Norvig around 2010 (values in ns).
LATENCY_CLASSIC = [
    ("L1 cache reference", 0.5),
    ("Branch mispredict", 5),
    ("L2 cache reference", 7),
    ("Mutex lock/unlock", 25),
    ("Main memory reference", 100),
    ("Compress 1 KB (Snappy-class)", 3_000),
    ("Send 1 KB over 1 Gb/s network", 10_000),
    ("Read 4 KB randomly from SSD", 150_000),
    ("Read 1 MB sequentially from memory", 250_000),
    ("Round trip within same datacenter", 500_000),
    ("Read 1 MB sequentially from SSD", 1_000_000),
    ("Disk seek", 10_000_000),
    ("Read 1 MB sequentially from disk", 20_000_000),
    ("Packet California -> Netherlands -> California", 150_000_000),
]

# Order-of-magnitude values for 2020s commodity hardware (ns). These are deliberately rough:
# they are derived from bandwidths (NVMe ~3-7 GB/s, DRAM ~10-25 GB/s per core, 100 Gb/s NICs)
# and typical published device latencies. Measure your own hardware before you rely on them.
LATENCY_MODERN = [
    ("L1 cache reference", 1),
    ("Main memory reference", 100),
    ("Send 1 KB over 100 Gb/s network (serialization)", 80),
    ("Read 4 KB randomly from NVMe SSD", 80_000),
    ("Read 1 MB sequentially from memory", 50_000),
    ("Round trip within an availability zone", 200_000),
    ("Read 1 MB sequentially from NVMe SSD", 200_000),
    ("Round trip between availability zones", 1_000_000),
    ("Disk seek (HDD, unchanged)", 5_000_000),
    ("Read 1 MB sequentially from HDD (~200 MB/s)", 5_000_000),
    ("Round trip US East <-> US West", 65_000_000),
    ("Round trip US East <-> Europe", 80_000_000),
    ("Round trip US <-> Asia/Australia", 150_000_000),
]

FIBER_KM_PER_MS = 200  # light in glass travels at ~2/3 c: ~200 km per millisecond


def min_rtt_ms(distance_km: float) -> float:
    """Physics floor for a round trip over fiber; real routes add 30-100% for detours."""
    return 2 * distance_km / FIBER_KM_PER_MS


def _scaled(value: float, units, base: float) -> str:
    sign = "-" if value < 0 else ""
    value = abs(value)
    for i in range(len(units) - 1, -1, -1):
        if value >= base ** i or i == 0:
            v = value / base ** i
            digits = 0 if v >= 100 else (1 if v >= 10 else 2)
            return f"{sign}{v:.{digits}f} {units[i]}".rstrip()


def human_bytes(n: float, binary: bool = False) -> str:
    if binary:
        return _scaled(n, ["B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"], 1024)
    return _scaled(n, ["B", "KB", "MB", "GB", "TB", "PB", "EB", "ZB"], 1000)


def human_count(n: float) -> str:
    if abs(n) < 1000 and n == int(n):
        return str(int(n))
    return _scaled(n, ["", "k", "M", "B", "T"], 1000)


def human_rate(per_second: float) -> str:
    return human_count(per_second) + "/s"


def human_bits(bytes_per_second: float) -> str:
    return _scaled(8 * bytes_per_second, ["b/s", "kb/s", "Mb/s", "Gb/s", "Tb/s", "Pb/s"], 1000)


def human_time(seconds: float) -> str:
    if seconds < 1e-6:
        return f"{seconds * 1e9:.3g} ns"
    if seconds < 1e-3:
        return f"{seconds * 1e6:.3g} us"
    if seconds < 1:
        return f"{seconds * 1e3:.3g} ms"
    if seconds < 120:
        return f"{seconds:.3g} s"
    if seconds < 2 * 3600:
        return f"{seconds / 60:.3g} min"
    if seconds < 2 * SECONDS_PER_DAY:
        return f"{seconds / 3600:.3g} h"
    if seconds < 2 * SECONDS_PER_YEAR:
        return f"{seconds / SECONDS_PER_DAY:.3g} days"
    return f"{seconds / SECONDS_PER_YEAR:.3g} years"


_UNITS = {
    "B": 1, "KB": KB, "MB": MB, "GB": GB, "TB": TB, "PB": PB, "EB": EB, "ZB": 10 ** 21,
    "KiB": KiB, "MiB": MiB, "GiB": GiB, "TiB": TiB, "PiB": PiB, "EiB": EiB,
    "ns": 1e-9, "us": 1e-6, "ms": 1e-3, "s": 1, "min": 60, "h": 3600,
    "days": SECONDS_PER_DAY, "years": SECONDS_PER_YEAR,
}
_COUNTS = {"": 1, "k": 1e3, "M": 1e6, "B": 1e9, "T": 1e12}


def parse_quantity(text: str, count: bool = False) -> float:
    """'1.5 TB' -> 1.5e12 bytes, '250 us' -> 2.5e-4 s; with count=True, '3.2 B' -> 3.2e9.
    The inverse of the human_* formatters (used by the check to prove they round-trip)."""
    units = _COUNTS if count else _UNITS
    m = re.fullmatch(r"\s*(-?[\d.]+(?:e[-+]?\d+)?)\s*([A-Za-z]*)\s*", text)
    if not m or m.group(2) not in units:
        raise ValueError(f"cannot parse quantity {text!r}")
    return float(m.group(1)) * units[m.group(2)]


def servers_needed(peak: float, per_server: float, target_util: float = 0.7,
                   zones: int = 1, spares: int = 2, emergency_util: float = None) -> int:
    """Machines to serve `peak` load at most `target_util` busy, plus `spares` (N+2), surviving
    the loss of a whole zone when zones > 1. Two zone-loss policies (section 12):
      A (emergency_util=None): the survivors still run at target_util -> x z/(z-1), then + spares.
      B (emergency_util=u): the survivors may run at u (e.g. 0.85) during the zone loss; the fleet
        is the larger of (headroom + spares) and the zone-loss need, spread evenly across zones.
    50k QPS, 1k QPS/server, 60%, 3 zones, N+2: policy A -> 128, policy B at 85% -> 90."""
    base = math.ceil(peak / (per_server * target_util))
    if zones <= 1:
        return base + spares
    if emergency_util is None:
        return zones * math.ceil(base / (zones - 1)) + spares
    per_zone = max(math.ceil((base + spares) / zones),
                   math.ceil(peak / ((zones - 1) * per_server * emergency_util)))
    return zones * per_zone


def usl(n: float, sigma: float, kappa: float) -> float:
    """Universal Scalability Law (Gunther): throughput of n nodes relative to one node.
    sigma = contention (the serialized fraction, Amdahl), kappa = coherence (pairwise
    coordination, which grows as n(n-1)). kappa = 0 is Amdahl's law, capped at 1/sigma."""
    return n / (1 + sigma * (n - 1) + kappa * n * (n - 1))


def usl_peak(sigma: float, kappa: float) -> float:
    """The node count where USL throughput peaks (d usl / dn = 0); beyond it, adding nodes
    *lowers* throughput. Infinite when kappa = 0."""
    return math.sqrt((1 - sigma) / kappa) if kappa > 0 else math.inf


def print_usl() -> None:
    sigma, kappa = 0.05, 0.001
    print(f"\nScaling is not linear: USL with sigma = {sigma} (contention), kappa = {kappa}"
          f" (coherence)")
    for n in (1, 8, 16, 32, 64, 128):
        print(f"  {n:>4} nodes: throughput {usl(n, sigma, kappa):5.1f}x one node"
              f"   (Amdahl alone: {usl(n, sigma, 0):5.1f}x, linear: {n}x)")
    print(f"  peak at n* = sqrt((1 - sigma) / kappa) = {usl_peak(sigma, kappa):.1f} nodes")


def print_capacity_policies() -> None:
    peak, per, util = 50_000, 1_000, 0.6
    print(f"\nCapacity after a zone loss: {peak:,} QPS peak, {per:,} QPS/server, {util:.0%} target,"
          f" N+2")
    for zones in (3, 2):
        a = servers_needed(peak, per, util, zones)
        b = servers_needed(peak, per, util, zones, emergency_util=0.85)
        print(f"  {zones} zones: policy A (survivors stay at {util:.0%})  {a:>4} servers, "
              f"{peak / ((a - a // zones) * per):.0%} busy after a zone loss")
        print(f"           policy B (survivors may reach 85%) {b:>4} servers, "
              f"{peak / ((b - b // zones) * per):.0%} busy after a zone loss")


class Calc:
    """A recorded estimate: every row keeps its arithmetic so the table can be audited."""

    def __init__(self, title: str):
        self.title = title
        self.rows = []
        self.values = {}

    def add(self, name: str, value: float, fmt: str, how: str) -> float:
        self.rows.append((name, value, fmt, how))
        self.values[name] = value
        return value

    def __getitem__(self, name: str) -> float:
        return self.values[name]

    @staticmethod
    def show(value: float, fmt: str) -> str:
        if fmt == "bytes":
            return human_bytes(value)
        if fmt == "bits":
            return human_bits(value)
        if fmt == "rate":
            return human_rate(value)
        if fmt == "time":
            return human_time(value)
        return human_count(value)

    def table(self) -> str:
        w = max(len(r[0]) for r in self.rows)
        lines = [self.title, "-" * len(self.title)]
        for name, value, fmt, how in self.rows:
            lines.append(f"  {name:<{w}}  {self.show(value, fmt):>11}   {how}")
        return "\n".join(lines)


def twitter_like() -> Calc:
    """A Twitter-like service: posting is rare, reading is constant, fan-out multiplies writes."""
    c = Calc("Example 1: a Twitter-like timeline service")
    dau = c.add("DAU", 200e6, "count", "assumption")
    posts = c.add("posts/day", dau * 0.5, "count", "0.5 posts per user per day")
    loads = c.add("timeline loads/day", dau * 10, "count", "10 timeline loads per user per day")
    w_avg = c.add("avg write QPS", posts / SECONDS_PER_DAY, "rate", "posts/day / 86,400")
    r_avg = c.add("avg read QPS", loads / SECONDS_PER_DAY, "rate", "loads/day / 86,400")
    c.add("peak write QPS", w_avg * 3, "rate", "x3 daily peak (events: x10-30)")
    r_peak = c.add("peak read QPS", r_avg * 3, "rate", "x3 daily peak")
    c.add("fan-out inserts/s", w_avg * 200, "rate", "avg write QPS x 200 followers (push model)")
    text = c.add("text bytes/day", posts * 300, "bytes", "300 B per post incl. metadata")
    media = c.add("media bytes/day", posts * 0.2 * 1 * MB, "bytes", "20% of posts carry 1 MB")
    c.add("storage/year (x3 replicas)", (text + media) * 365 * 3, "bytes",
          "(text + media) x 365 x 3")
    c.add("API egress", r_avg * 20 * 300, "bits", "avg read QPS x 20 posts x 300 B")
    c.add("media egress (CDN)", r_avg * 10 * 200 * KB, "bits",
          "avg read QPS x 10 images x 200 KB")
    c.add("timeline cache", dau * 800 * 8, "bytes", "DAU x 800 post ids x 8 B")
    c.add("read servers", servers_needed(r_peak, 2_000, 0.6, zones=3), "count",
          "peak / (2k QPS x 0.6), 3 zones, N+2")
    return c


def chat_app() -> Calc:
    """A WhatsApp-like chat service: long-lived connections and many small messages."""
    c = Calc("Example 2: a chat app")
    dau = c.add("DAU", 500e6, "count", "assumption")
    msgs = c.add("messages/day", dau * 40, "count", "40 messages sent per user per day")
    avg = c.add("avg message QPS", msgs / SECONDS_PER_DAY, "rate", "messages/day / 86,400")
    peak = c.add("peak message QPS", avg * 2, "rate", "x2 evening peak")
    c.add("deliveries/s at peak", peak * 1.5, "rate", "x1.5 recipients on average (groups)")
    per_day = c.add("message bytes/day", msgs * 200, "bytes", "200 B (100 B text + metadata)")
    c.add("storage/year (x3 replicas)", per_day * 365 * 3, "bytes", "x 365 x 3")
    conns = c.add("concurrent connections", dau * 0.3, "count", "30% of DAU online at peak")
    c.add("connection memory", conns * 64 * KB, "bytes", "64 KB per connection (buffers, TLS)")
    c.add("connection servers", servers_needed(conns, 500_000, 0.6, zones=3), "count",
          "500k conns/server x 0.6, 3 zones, N+2")
    c.add("bandwidth in at peak", peak * 200, "bits", "peak QPS x 200 B (+ TLS/framing)")
    c.add("message servers", servers_needed(peak * 2.5, 20_000, 0.6, zones=3), "count",
          "(1 write + 1.5 deliveries) x peak / (20k ops x 0.6), 3 zones, N+2")
    return c


def video_site() -> Calc:
    """A YouTube-like site: storage is dominated by uploads, cost by egress bandwidth."""
    c = Calc("Example 3: a video-sharing site")
    up = c.add("hours uploaded/day", 500 * 60 * 24, "count", "500 hours per minute")
    store_rate = (5 + 2.5 + 1 + 0.6 + 0.3) * 1e6 / 8 * 3600 + 2.25 * GB
    c.add("bytes per uploaded hour", store_rate, "bytes",
          "ladder 5+2.5+1+0.6+0.3 Mb/s x 3,600 s + 2.25 GB original")
    per_day = c.add("new storage/day", up * store_rate, "bytes", "hours/day x bytes/hour")
    c.add("storage/year (x1.4 erasure coded)", per_day * 365 * 1.4, "bytes",
          "x 365 x 1.4 (RS-style overhead)")
    watch = c.add("hours watched/day", 1e9, "count", "assumption: ~1 billion hours/day")
    streams = c.add("avg concurrent streams", watch * 3600 / SECONDS_PER_DAY, "count",
                    "watch-seconds/day / 86,400 (Little's law)")
    egress = c.add("avg egress", streams * 2.5e6 / 8, "bits", "streams x 2.5 Mb/s")
    c.add("peak egress", egress * 2, "bits", "x2 evening peak")
    c.add("edge servers (100 Gb/s each)",
          servers_needed(egress * 2 * 8, 100e9, 0.7, spares=0), "count",
          "peak / (100 Gb/s x 0.7), before zone redundancy")
    c.add("transcode CPU-hours/day", up * 4 * 5, "count",
          "5 renditions x 4 CPU-hours per video hour")
    return c


def print_latency_tables() -> None:
    print("Latency numbers (classic, ~2010)                        value"
          "   if L1 = 1 second")
    for name, ns in LATENCY_CLASSIC:
        print(f"  {name:<48} {human_time(ns * 1e-9):>9}  {human_time(ns / 0.5):>12}")
    print("\nLatency numbers (2020s, order of magnitude)")
    for name, ns in LATENCY_MODERN:
        print(f"  {name:<52} {human_time(ns * 1e-9):>9}")
    print(f"\n  Speed-of-light floor, New York <-> London (5,570 km): "
          f"{min_rtt_ms(5_570):.0f} ms RTT")


def rules_of_thumb():
    return [
        ("1 day ~ 10^5 s", 1e5, SECONDS_PER_DAY),
        ("1 year ~ 3 x 10^7 s", 3e7, SECONDS_PER_YEAR),
        ("2^10 ~ 10^3", 1e3, 2 ** 10),
        ("2^30 ~ 10^9 (GiB vs GB)", 1e9, 2 ** 30),
        ("2^40 ~ 10^12 (TiB vs TB)", 1e12, 2 ** 40),
        ("1 M req/day ~ 12 QPS", 12, 1e6 / SECONDS_PER_DAY),
    ]


def print_rules_of_thumb() -> None:
    print("\nRules of thumb and their error")
    for name, approx, exact in rules_of_thumb():
        print(f"  {name:<28} exact {exact:>18,.2f}   error {100 * (approx - exact) / exact:+6.1f}%")


def main() -> None:
    print_latency_tables()
    print_rules_of_thumb()
    print_usl()
    print_capacity_policies()
    for example in (twitter_like, chat_app, video_site):
        print()
        print(example().table())


if __name__ == "__main__":
    main()
