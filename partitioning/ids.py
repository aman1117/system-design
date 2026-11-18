"""
Unique ID generation without a central bottleneck: Snowflake, Instagram-style shard IDs,
ULID / UUIDv7, UUIDv4, a Flickr-style ticket server, and why ID choice matters to your B-tree.

Requirements an ID scheme trades off: unique (never collide, even across machines and clock
glitches), roughly time-ordered ("k-sorted": sortable by creation time, friendly to B-tree
inserts and range scans), compact (64 bits fits a BIGINT; 128 bits does not), coordination-
free (no network call per ID), and not leaking information you care about (count, rate).

  * Snowflake (Twitter, 2010): 1 unused sign bit | 41 bits ms since a custom epoch (~69.7
    years) | 10 bits worker id (1,024 workers) | 12 bits sequence (4,096 IDs per ms per
    worker). The hard parts are the sequence overflow (wait for the next ms) and the CLOCK
    GOING BACKWARDS (NTP step, VM migration): wait if it is a small step, refuse if large.
  * Instagram (2012): 41 bits ms | 13 bits logical shard id | 10 bits per-shard sequence,
    generated inside PostgreSQL so the ID embeds the shard that owns the row.
  * ULID / UUIDv7 (RFC 9562, 2024): 48 bits Unix ms + 74-80 random bits: 128-bit, sortable,
    no worker id to assign. Monotonic within a millisecond via a counter.
  * UUIDv4: 122 random bits. Unique by the birthday bound, but RANDOM inserts into a B-tree:
    pages ~69% full (ln 2) and every insert touches a random page (cache misses).
  * Ticket server (Flickr, 2010): a database AUTO_INCREMENT behind REPLACE INTO; two servers
    with increment 2 and offsets 1 and 2 for availability (odd and even IDs).

Run:
    python partitioning/ids.py
"""
from __future__ import annotations

import bisect
import math
import random
import uuid
from collections import OrderedDict
from typing import Dict, List, Optional, Sequence

TWITTER_EPOCH_MS = 1288834974657  # 2010-11-04, the epoch in Twitter's open-source Snowflake
TIMESTAMP_BITS, WORKER_BITS, SEQUENCE_BITS = 41, 10, 12
MAX_WORKER = (1 << WORKER_BITS) - 1
MAX_SEQUENCE = (1 << SEQUENCE_BITS) - 1


class ClockMovedBackwards(Exception):
    pass


class SimClock:
    """Simulated millisecond clock. Real time advances 1 ms every `calls_per_ms` reads (a
    generator producing that many IDs per ms); `sleep` advances it; `jumps` maps a read index
    to a sudden step (negative = the clock goes backwards, like an NTP correction)."""

    def __init__(self, start_ms: int, calls_per_ms: int = 1000,
                 jumps: Optional[Dict[int, int]] = None):
        self.ms = start_ms
        self.calls_per_ms = calls_per_ms
        self.jumps = jumps or {}
        self.reads = 0
        self.slept_ms = 0

    def now(self) -> int:
        self.reads += 1
        if self.reads % self.calls_per_ms == 0:
            self.ms += 1
        if self.reads in self.jumps:
            self.ms += self.jumps[self.reads]
        return self.ms

    def sleep(self, ms: int) -> None:
        self.ms += ms
        self.slept_ms += ms


class Snowflake:
    """64-bit k-sorted IDs: (ms - epoch) << 22 | worker << 12 | sequence."""

    def __init__(self, worker_id: int, clock: SimClock, epoch_ms: int = TWITTER_EPOCH_MS,
                 max_backward_ms: int = 10, handle_backwards: bool = True):
        if not 0 <= worker_id <= MAX_WORKER:
            raise ValueError("worker id needs 10 bits")
        self.worker = worker_id
        self.clock = clock
        self.epoch = epoch_ms
        self.max_backward = max_backward_ms
        self.handle_backwards = handle_backwards
        self.last_ms = -1
        self.seq = 0
        self.waits = 0

    def _wait_until(self, target_ms: int) -> int:
        now = self.clock.now()
        while now < target_ms:
            self.waits += 1
            self.clock.sleep(target_ms - now)
            now = self.clock.now()
        return now

    def next_id(self) -> int:
        """Return the next 64-bit ID: ms since epoch << 22 | worker << 12 | sequence.
        Same ms: sequence + 1; after 4,096 in one ms wait for the next ms. Clock moved back
        (handle_backwards): wait if <= max_backward ms, else raise ClockMovedBackwards. Keeps
        IDs strictly increasing per worker (so unique) and self.last_ms/self.seq/self.waits
        current. README section 12; graded by check section 5 (the Snowflake lines)."""
        now = self.clock.now()
        if now < self.last_ms and self.handle_backwards:
            if self.last_ms - now > self.max_backward:
                raise ClockMovedBackwards(f"clock moved back {self.last_ms - now} ms")
            now = self._wait_until(self.last_ms)    # small step: wait it out
        if now == self.last_ms:
            self.seq = (self.seq + 1) & MAX_SEQUENCE
            if self.seq == 0:                         # 4,096 IDs this ms: borrow the next ms
                now = self._wait_until(self.last_ms + 1)
        else:
            self.seq = 0
        self.last_ms = now
        return ((now - self.epoch) << (WORKER_BITS + SEQUENCE_BITS)) | (
            self.worker << SEQUENCE_BITS) | self.seq


def decode_snowflake(sid: int, epoch_ms: int = TWITTER_EPOCH_MS) -> Dict[str, int]:
    return {"ms": (sid >> (WORKER_BITS + SEQUENCE_BITS)) + epoch_ms,
            "worker": (sid >> SEQUENCE_BITS) & MAX_WORKER,
            "seq": sid & MAX_SEQUENCE}


def naive_timestamp_id(clock: SimClock) -> int:
    """The tempting 'just use the current time in ms' ID. Collides whenever two IDs are made in
    the same millisecond (and on every backwards clock step)."""
    return clock.now()


# ---------------------------------------------------------------------------------------------
# Instagram-style: 41 bits ms | 13 bits logical shard | 10 bits sequence
# ---------------------------------------------------------------------------------------------

INSTAGRAM_EPOCH_MS = 1314220021721  # the custom epoch used in Instagram's 2012 blog example


def instagram_id(now_ms: int, shard_id: int, seq: int, epoch_ms: int = INSTAGRAM_EPOCH_MS) -> int:
    return ((now_ms - epoch_ms) << 23) | ((shard_id & 0x1FFF) << 10) | (seq % 1024)


def decode_instagram(iid: int, epoch_ms: int = INSTAGRAM_EPOCH_MS) -> Dict[str, int]:
    return {"ms": (iid >> 23) + epoch_ms, "shard": (iid >> 10) & 0x1FFF, "seq": iid & 0x3FF}


# ---------------------------------------------------------------------------------------------
# 128-bit IDs: UUIDv4, UUIDv7 and ULID
# ---------------------------------------------------------------------------------------------

def uuid4(rng: random.Random) -> uuid.UUID:
    """Deterministic UUIDv4 from a seeded RNG (version 4, RFC variant): 122 random bits."""
    return uuid.UUID(int=rng.getrandbits(128), version=4)


class UUIDv7:
    """RFC 9562 UUIDv7: unix_ts_ms (48) | ver=7 (4) | rand_a (12) | var=10 (2) | rand_b (62).
    rand_a is used as a per-ms counter (RFC 9562 method 1) so IDs from one generator are
    strictly increasing even within a millisecond."""

    def __init__(self, clock: SimClock, rng: random.Random):
        self.clock = clock
        self.rng = rng
        self.last_ms = -1
        self.counter = 0

    def next(self) -> uuid.UUID:
        ms = self.clock.now()
        if ms < self.last_ms:
            ms = self.last_ms                # never go backwards: reuse the last timestamp
        if ms == self.last_ms:
            self.counter += 1
            if self.counter > 0xFFF:         # counter exhausted: move to the next ms
                ms, self.counter = ms + 1, 0
        else:
            self.counter = 0
        self.last_ms = ms
        value = (ms & ((1 << 48) - 1)) << 80 | 0x7 << 76 | self.counter << 64 \
            | 0b10 << 62 | self.rng.getrandbits(62)
        return uuid.UUID(int=value)


CROCKFORD = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"


def ulid_encode(value: int) -> str:
    """128 bits -> 26 Crockford base32 chars; string order == numeric order."""
    out = []
    for _ in range(26):
        out.append(CROCKFORD[value & 31])
        value >>= 5
    return "".join(reversed(out))


def ulid_decode(text: str) -> int:
    value = 0
    for ch in text:
        value = value * 32 + CROCKFORD.index(ch)
    return value


class ULID:
    """48 bits ms | 80 random bits; monotonic: within the same ms, increment the random part."""

    def __init__(self, clock: SimClock, rng: random.Random):
        self.clock, self.rng = clock, rng
        self.last_ms, self.last_rand = -1, 0

    def next(self) -> str:
        ms = max(self.clock.now(), self.last_ms)
        if ms == self.last_ms:
            self.last_rand += 1
        else:
            self.last_ms, self.last_rand = ms, self.rng.getrandbits(79)  # room to increment
        return ulid_encode(ms << 80 | self.last_rand)


def birthday_collision_probability(n: int, bits: int) -> float:
    """P(at least one collision among n random IDs of `bits` bits) ~ 1 - exp(-n^2 / 2^(bits+1))."""
    return -math.expm1(-n * (n - 1) / 2.0 / 2.0 ** bits)


# ---------------------------------------------------------------------------------------------
# Ticket server (Flickr): centralized but simple; two servers for availability
# ---------------------------------------------------------------------------------------------

class TicketServer:
    """auto_increment_increment = step, auto_increment_offset = offset."""

    def __init__(self, offset: int, step: int):
        self.next_value, self.step = offset, step
        self.up = True

    def ticket(self) -> int:
        if not self.up:
            raise ConnectionError("ticket server down")
        value = self.next_value
        self.next_value += self.step
        return value


class TicketClient:
    """Round-robin over the ticket servers, skipping the ones that are down."""

    def __init__(self, servers: Sequence[TicketServer]):
        self.servers = list(servers)
        self.i = 0

    def next_id(self) -> int:
        for _ in range(len(self.servers)):
            server = self.servers[self.i % len(self.servers)]
            self.i += 1
            try:
                return server.ticket()
            except ConnectionError:
                continue
        raise ConnectionError("all ticket servers down")


# ---------------------------------------------------------------------------------------------
# What the ID does to a B+-tree primary key: fill factor and pages touched
# ---------------------------------------------------------------------------------------------

class LeafLevel:
    """The leaf level of a B+-tree: sorted pages of `capacity` keys. A full page splits; policy
    'half' splits 50/50 (what you get for random keys); 'append' notices an insert at the very
    right end and starts a fresh page, leaving the old one full (InnoDB and PostgreSQL both
    special-case this rightmost split). An LRU buffer pool of `pool_pages` counts misses."""

    def __init__(self, capacity: int = 64, policy: str = "append", pool_pages: int = 64):
        self.capacity, self.policy = capacity, policy
        self.lows: List[int] = [-1]
        self.pages: List[List[int]] = [[]]
        self.page_ids: List[int] = [0]
        self.next_page_id = 1
        self.pool: "OrderedDict[int, None]" = OrderedDict()
        self.pool_pages = pool_pages
        self.misses = 0
        self.inserts = 0

    def _touch(self, page_id: int) -> None:
        if page_id in self.pool:
            self.pool.move_to_end(page_id)
            return
        self.misses += 1
        self.pool[page_id] = None
        if len(self.pool) > self.pool_pages:
            self.pool.popitem(last=False)

    def insert(self, key: int) -> int:
        """Insert a key; return the id of the page that received it."""
        self.inserts += 1
        i = bisect.bisect_right(self.lows, key) - 1
        page = self.pages[i]
        bisect.insort(page, key)
        self._touch(self.page_ids[i])
        target = self.page_ids[i]
        if len(page) > self.capacity:
            rightmost_append = (self.policy == "append" and i == len(self.pages) - 1
                                and page[-1] == key)
            mid = len(page) - 1 if rightmost_append else len(page) // 2
            right = page[mid:]
            del page[mid:]
            self.pages.insert(i + 1, right)
            self.lows.insert(i + 1, right[0])
            self.page_ids.insert(i + 1, self.next_page_id)
            self._touch(self.next_page_id)
            if key >= right[0]:
                target = self.next_page_id
            self.next_page_id += 1
        return target

    def fill_factor(self) -> float:
        return sum(len(p) for p in self.pages) / (len(self.pages) * self.capacity)

    def miss_rate(self) -> float:
        return self.misses / max(1, self.inserts)


def insert_profile(keys: Sequence[int], capacity: int = 64, policy: str = "append",
                   pool_pages: int = 64, window: int = 1000) -> Dict[str, float]:
    tree = LeafLevel(capacity, policy, pool_pages)
    for k in keys[:-window]:
        tree.insert(k)
    tree.misses = tree.inserts = 0
    touched = {tree.insert(k) for k in keys[-window:]}
    return {"fill": tree.fill_factor(), "pages": float(len(tree.pages)),
            "touched_per_window": float(len(touched)), "miss_rate": tree.miss_rate()}


def main() -> None:
    clock = SimClock(1_700_000_000_000, calls_per_ms=10000, jumps={50000: -3})
    gen = Snowflake(worker_id=7, clock=clock)
    ids = [gen.next_id() for _ in range(200000)]
    print("Snowflake, worker 7, 10,000 requests per ms (> 4,096 per ms capacity), clock steps "
          "back 3 ms once")
    print(f"  {len(ids):,} IDs, unique={len(set(ids)) == len(ids)}, strictly increasing="
          f"{all(a < b for a, b in zip(ids, ids[1:]))}, waits={gen.waits}, "
          f"simulated ms slept={clock.slept_ms}")
    print(f"  first id {ids[0]} -> {decode_snowflake(ids[0])}")
    years = (1 << TIMESTAMP_BITS) / 1000 / 3600 / 24 / 365.25
    print(f"  41 bits of ms last {years:.1f} years; capacity per worker = "
          f"{(MAX_SEQUENCE + 1) * 1000:,} IDs/s")
    naive_clock = SimClock(0, calls_per_ms=3)
    naive = [naive_timestamp_id(naive_clock) for _ in range(3000)]
    print(f"\nNaive 'timestamp in ms' IDs at 3 per ms: {len(naive) - len(set(naive)):,} "
          f"collisions in {len(naive):,}")
    for n, bits in ((10 ** 6, 64), (10 ** 9, 64), (10 ** 9, 122), (10 ** 12, 122)):
        print(f"  random {bits}-bit IDs, n={n:.0e}: P(any collision) = "
              f"{birthday_collision_probability(n, bits):.2e}")
    rng = random.Random(5)
    v7 = UUIDv7(SimClock(1_700_000_000_000, calls_per_ms=50), random.Random(6))
    v4_keys = [uuid4(rng).int for _ in range(60000)]
    v7_keys = [v7.next().int for _ in range(60000)]
    print("\nB+-tree leaf level, 64 keys per page, 60,000 inserts, LRU pool of 64 pages")
    for name, keys in (("UUIDv4", v4_keys), ("UUIDv7", v7_keys)):
        prof = insert_profile(keys)
        print(f"  {name}: fill {prof['fill']:.2f}, pages {prof['pages']:.0f}, distinct pages "
              f"touched by the last 1,000 inserts {prof['touched_per_window']:.0f}, "
              f"buffer-pool miss rate {prof['miss_rate']:.2f}")


if __name__ == "__main__":
    main()
