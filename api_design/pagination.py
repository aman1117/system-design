"""
Pagination from scratch: offset vs keyset (cursor) pages over a table that changes under you.

The key idea: `LIMIT 20 OFFSET 40` names a page by its POSITION ("rows 41-60"), and positions
shift whenever a row is inserted or deleted before them, so the next page repeats or skips rows.
It is also slow: the database walks and discards all 40 rows first, so page k costs O(k * limit).
Keyset pagination names a page by the last KEY you saw ("rows after (ts=..., id=...)"), which is
an index seek: O(log n + limit) at any depth, and stable under concurrent inserts and deletes
AS LONG AS A ROW'S SORT KEY NEVER CHANGES: order by `updated_at` or a score and every edit moves a
row past the cursor (a skip) or back in front of it (a duplicate), exactly like offsets do.
The key must be unique (sort column + id tiebreaker) or rows sharing a value at a page boundary
are skipped. The cursor handed to clients is opaque and signed so they can't forge or parse it.

Contents:
    Table              a sorted index of (sort_key, id) with a rows-read counter (the cost model)
    offset_page        LIMIT/OFFSET: walks past `offset` rows
    keyset_page        WHERE (key, id) > (after_key, after_id) LIMIT n: seek + read n
    CursorCodec        opaque page tokens: base64url(JSON) + HMAC tag, bound to the query, expiring
    list_items         an AIP-158-style List endpoint: page_size cap, next_page_token, has_more
    traverse / audit   page through a table while mutations happen; count duplicates and skips

Run:
    python api_design/pagination.py
"""
from __future__ import annotations

import base64
import bisect
import hashlib
import hmac
import json
import random
from typing import Dict, List, Optional, Sequence, Tuple

Entry = Tuple[int, int]  # (sort_key, id); sort_key = -created_at gives newest-first


class Table:
    """An in-memory ordered index, like a B-tree on (sort_key, id). `rows_read` is the cost."""

    def __init__(self, entries: Sequence[Entry] = ()):
        self.entries: List[Entry] = sorted(entries)
        self.key_of: Dict[int, int] = {i: k for k, i in self.entries}
        self.rows_read = 0

    def __len__(self) -> int:
        return len(self.entries)

    def insert(self, sort_key: int, row_id: int) -> None:
        bisect.insort(self.entries, (sort_key, row_id))
        self.key_of[row_id] = sort_key

    def delete(self, row_id: int) -> None:
        key = self.key_of.pop(row_id)
        i = bisect.bisect_left(self.entries, (key, row_id))
        self.entries.pop(i)

    def ids(self) -> List[int]:
        return [i for _, i in self.entries]


def offset_page(table: Table, offset: int, limit: int) -> List[Entry]:
    """SELECT ... ORDER BY key, id LIMIT limit OFFSET offset. The skipped rows are still read."""
    page = table.entries[offset:offset + limit]
    table.rows_read += min(offset, len(table)) + len(page)
    return page


def keyset_page(table: Table, after: Optional[Entry], limit: int,
                tiebreak: bool = True) -> List[Entry]:
    """SELECT ... WHERE (key, id) > (after_key, after_id) ORDER BY key, id LIMIT limit.

    With tiebreak=False the cursor keeps only the sort key (`WHERE key > after_key`): the
    classic bug that skips rows sharing the boundary key."""
    if after is None:
        start = 0
    elif tiebreak:
        start = bisect.bisect_right(table.entries, after)          # (key, id) > after
    else:
        start = bisect.bisect_right(table.entries, (after[0], float("inf")))  # key > after.key
    page = table.entries[start:start + limit]
    table.rows_read += len(page)  # plus an O(log n) index descent, ~3-4 pages in a real B-tree
    return page


# ----------------------------------------------------------------------------- opaque cursors

class CursorError(ValueError):
    """The token is forged, corrupted, expired, or was issued for a different query (HTTP 400)."""


def _b64e(b: bytes) -> str:
    return base64.urlsafe_b64encode(b).rstrip(b"=").decode()


def _b64d(s: str) -> bytes:
    return base64.urlsafe_b64decode(s + "=" * (-len(s) % 4))


def query_fingerprint(query: Dict) -> str:
    """Filters and sort order the token is valid for. A token from `status=open` must not be
    replayed against `status=closed`: its position means nothing there."""
    canon = json.dumps(query, sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(canon.encode()).hexdigest()[:16]


class CursorCodec:
    """page_token = base64url(json) "." base64url(HMAC-SHA256(secret, json)[:16]).

    Signed, not encrypted: a curious client can still decode the JSON. That is fine for
    integrity, but if you don't want clients to depend on the format (they will), encrypt it."""

    def __init__(self, secret: bytes, ttl: Optional[int] = None):
        self.secret = secret
        self.ttl = ttl

    def _tag(self, payload: bytes) -> bytes:
        return hmac.new(self.secret, payload, hashlib.sha256).digest()[:16]

    def encode(self, position: Entry, query: Dict, now: int = 0) -> str:
        body = {"k": list(position), "q": query_fingerprint(query), "t": now, "v": 1}
        payload = json.dumps(body, separators=(",", ":"), sort_keys=True).encode()
        return _b64e(payload) + "." + _b64e(self._tag(payload))

    def decode(self, token: str, query: Dict, now: int = 0) -> Entry:
        try:
            p64, t64 = token.split(".")
            payload, tag = _b64d(p64), _b64d(t64)
        except (ValueError, TypeError) as e:
            raise CursorError("malformed page_token") from e
        if not hmac.compare_digest(tag, self._tag(payload)):
            raise CursorError("page_token signature mismatch")
        body = json.loads(payload)
        if body.get("q") != query_fingerprint(query):
            raise CursorError("page_token was issued for a different query")
        if self.ttl is not None and now - body["t"] > self.ttl:
            raise CursorError("page_token expired")
        k, i = body["k"]
        return (k, i)


def list_items(table: Table, codec: CursorCodec, query: Dict, page_token: str = "",
               page_size: int = 0, now: int = 0, max_page_size: int = 100,
               default_page_size: int = 20) -> Dict:
    """GET /v1/items?page_size=&page_token=  ->  {items, next_page_token}  (AIP-158 shape).

    Reads page_size + 1 rows to learn whether another page exists without a COUNT(*)."""
    if page_size < 0:
        raise ValueError("page_size must be >= 0")
    size = min(page_size or default_page_size, max_page_size)
    after = codec.decode(page_token, query, now) if page_token else None
    rows = keyset_page(table, after, size + 1)
    items, more = rows[:size], len(rows) > size
    return {"items": [i for _, i in items],
            "next_page_token": codec.encode(items[-1], query, now) if more else ""}


# ----------------------------------------------------------------------- traversal + audit

def make_table(n: int, rng: random.Random, key_range: int = 0) -> Table:
    """n rows with distinct ids. key_range > 0 draws sort keys from a small range (many ties,
    like timestamps with one-second resolution); otherwise keys are distinct."""
    if key_range:
        keys = [rng.randrange(key_range) for _ in range(n)]
    else:
        keys = rng.sample(range(n * 10), n)
    return Table([(k, i) for i, k in enumerate(keys)])


class Mutator:
    """Between two page fetches: `inserts` new rows, `deletes` random existing rows, and `moves`
    random existing rows whose SORT KEY changes (an edit to `updated_at`, a score, a priority).
    head_fraction of the inserts go before every existing row (new posts at the top of a feed).
    A moved row keeps its id and gets a new key: at the head ("head", e.g. most-recently-edited
    first), at the tail ("tail", e.g. a sync API ordered by updated_at ascending) or anywhere
    ("random"). Keyset pagination is only stable if the sort key never changes: moves break it."""

    def __init__(self, rng: random.Random, inserts: int, deletes: int, head_fraction: float = 0.5,
                 moves: int = 0, move_to: str = "random"):
        self.rng, self.inserts, self.deletes, self.head = rng, inserts, deletes, head_fraction
        self.moves, self.move_to = moves, move_to
        self.next_id = 10 ** 9
        self.inserted: set = set()
        self.deleted: set = set()
        self.moved: set = set()

    def __call__(self, table: Table) -> None:
        for _ in range(self.inserts):
            if self.rng.random() < self.head and len(table):
                key = table.entries[0][0] - 1 - self.rng.randrange(3)
            else:
                key = self.rng.randrange(-10 ** 6, 10 ** 7)
            table.insert(key, self.next_id)
            self.inserted.add(self.next_id)
            self.next_id += 1
        for _ in range(min(self.deletes, len(table))):
            victim = table.entries[self.rng.randrange(len(table))][1]
            table.delete(victim)
            self.deleted.add(victim)
        for _ in range(min(self.moves, len(table))):
            row = table.entries[self.rng.randrange(len(table))][1]
            table.delete(row)
            if not len(table):
                key = 0
            elif self.move_to == "head":
                key = table.entries[0][0] - 1 - self.rng.randrange(3)
            elif self.move_to == "tail":
                key = table.entries[-1][0] + 1 + self.rng.randrange(3)
            else:  # a new key at a uniformly random position among the current rows
                key = table.entries[self.rng.randrange(len(table))][0]
            table.insert(key, row)
            self.moved.add(row)


def traverse(table: Table, method: str, limit: int, mutate=None,
             tiebreak: bool = True, max_pages: int = 100_000) -> List[int]:
    """Page through the whole table like a client would, mutating between fetches."""
    seen: List[int] = []
    offset, after = 0, None
    for _ in range(max_pages):
        if method == "offset":
            page = offset_page(table, offset, limit)
            offset += limit
        else:
            page = keyset_page(table, after, limit, tiebreak)
            if page:
                after = page[-1]
        if not page:
            break
        seen.extend(i for _, i in page)
        if mutate is not None:
            mutate(table)
    return seen


def audit(initial_ids: Sequence[int], returned: Sequence[int], deleted: set) -> Tuple[int, int]:
    """(duplicates, skips). A row that existed when paging started and was never deleted is
    'stable': it must be returned exactly once. Rows inserted or deleted mid-way may or may not
    appear (both are correct), but no row may ever appear twice."""
    counts: Dict[int, int] = {}
    for i in returned:
        counts[i] = counts.get(i, 0) + 1
    duplicates = sum(c - 1 for c in counts.values())
    stable = [i for i in initial_ids if i not in deleted]
    skips = sum(1 for i in stable if i not in counts)
    return duplicates, skips


def anomaly_rate(method: str, n: int, limit: int, inserts: int, deletes: int, seed: int,
                 key_range: int = 0, tiebreak: bool = True, moves: int = 0,
                 move_to: str = "random") -> Tuple[int, int, int]:
    """One full traversal with mutations: (duplicates, skips, stable rows). Pages are capped at
    3x what the table needs: with offsets, if more rows are inserted ahead of the reader per
    page than the page holds, the reader never reaches the end. A moved row (new sort key, same
    id) still counts as stable: it existed before and after, so it must appear exactly once."""
    rng = random.Random(seed)
    table = make_table(n, rng, key_range)
    initial = table.ids()
    mut = Mutator(rng, inserts, deletes, moves=moves, move_to=move_to)
    returned = traverse(table, method, limit, mut, tiebreak, max_pages=3 * (n // limit + 1) + 10)
    d, s = audit(initial, returned, mut.deleted)
    return d, s, len([i for i in initial if i not in mut.deleted])


def rows_read_at_depth(n: int, limit: int, depths: Sequence[int]) -> Dict[str, List[int]]:
    """Measured rows read to fetch the page that starts at each depth (rows from the top)."""
    table = Table([(10 * i, i) for i in range(n)])
    out: Dict[str, List[int]] = {"offset": [], "keyset": []}
    for d in depths:
        table.rows_read = 0
        offset_page(table, d, limit)
        out["offset"].append(table.rows_read)
        table.rows_read = 0
        keyset_page(table, table.entries[d - 1] if d else None, limit)
        out["keyset"].append(table.rows_read)
    return out


def main() -> None:
    print("Rows read to fetch one page of 20 at increasing depth (1,000,000-row table)")
    depths = [0, 1_000, 10_000, 100_000, 999_000]
    cost = rows_read_at_depth(1_000_000, 20, depths)
    print(f"  {'depth':>9} {'offset':>10} {'keyset':>8}")
    for d, o, k in zip(depths, cost["offset"], cost["keyset"]):
        print(f"  {d:>9,} {o:>10,} {k:>8,}")
    total_offset = sum(min(p * 20, 10_000) + 20 for p in range(500))
    print(f"  paging through 10,000 rows 20 at a time: offset reads {total_offset:,} rows, "
          f"keyset reads 10,000 (x{total_offset / 10_000:.0f})")

    print("\nOne traversal of 2,000 rows, page 20, 2 inserts + 2 deletes between pages")
    for method, tb, kr in (("offset", True, 0), ("keyset", True, 0), ("keyset", False, 400),
                           ("keyset", True, 400)):
        d, s, stable = anomaly_rate(method, 2_000, 20, 2, 2, seed=1, key_range=kr, tiebreak=tb)
        label = f"{method}{'' if tb else ' (no id tiebreak)'}{', ties' if kr else ''}"
        print(f"  {label:<34} duplicates {d:>4}   skipped stable rows {s:>4} / {stable}")

    print("\nKeyset over a MUTABLE sort key: same traversal, plus 2 rows re-keyed between pages")
    for move_to, label in (("random", "keyset, edits move rows anywhere"),
                           ("head", "keyset, edited rows go to the top"),
                           ("tail", "keyset, edited rows go to the end")):
        d, s, stable = anomaly_rate("keyset", 2_000, 20, 2, 2, seed=1, moves=2, move_to=move_to)
        print(f"  {label:<34} duplicates {d:>4}   skipped stable rows {s:>4} / {stable}")

    print("\nRunaway offsets: 200 rows, page 5, 6 new posts at the top between fetches")
    for method in ("offset", "keyset"):
        t = make_table(200, random.Random(4))
        mut = Mutator(random.Random(5), 6, 0, head_fraction=1.0)
        seen = traverse(t, method, 5, mut, max_pages=1_000)
        print(f"  {method:<7} pages fetched {len(seen) // 5:>5} (40 needed), "
              f"distinct rows {len(set(seen)):>4}, rows returned {len(seen):>5}")

    print("\nOpaque page tokens")
    codec = CursorCodec(b"server-side secret", ttl=3600)
    table = make_table(50, random.Random(3))
    q = {"filter": "status=open", "order_by": "create_time desc"}
    page1 = list_items(table, codec, q, page_size=5)
    print(f"  page 1 items {page1['items']}")
    print(f"  next_page_token {page1['next_page_token']}")
    page2 = list_items(table, codec, q, page1["next_page_token"], page_size=5)
    print(f"  page 2 items {page2['items']}")
    for label, token, qq, now in (
            ("tampered", page1["next_page_token"].replace("e", "f", 1), q, 0),
            ("other query", page1["next_page_token"], {"filter": "status=closed"}, 0),
            ("expired", page1["next_page_token"], q, 7200)):
        try:
            list_items(table, codec, qq, token, 5, now=now)
            print(f"  {label}: accepted (bug!)")
        except CursorError as e:
            print(f"  {label}: 400 INVALID_ARGUMENT ({e})")


if __name__ == "__main__":
    main()
