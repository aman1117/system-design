"""
A logging platform in miniature: what the agent does to a line before it leaves the host
(PII scrubbing), and the two ways a backend makes logs searchable.

  make_logs(n, seed)       synthetic service logs (logfmt) with planted PII: emails, card
                           numbers in three formats, bearer tokens, client IPs; and look-alikes
                           that are NOT PII: 16-digit order ids that fail the Luhn check
  scrub(line)              the agent-side redactor: regexes + Luhn validation + IP truncation
  naive_scrub(line)        the regex everyone writes first (the negative control)
  FullTextIndex            Lucene/Elasticsearch-style inverted index: token -> postings list
                           (delta + varint encoded). A needle query reads one postings list.
  LabelIndex               Loki-style: index only the stream labels (service, level); lines go
                           to zlib-compressed chunks. A query picks streams by label, then
                           decompresses and greps every chunk of those streams.
  grep(lines, needle)      the brute-force reference both must match
  monthly_storage_cost()   the bill for each design, from the measured size ratios

Run:
    python observability/logs.py
"""
from __future__ import annotations

import random
import re
import zlib
from typing import Dict, List, Sequence, Tuple

Line = str

SERVICES = ("checkout", "cart", "search", "auth", "payments", "catalog")
LEVELS = ("info",) * 17 + ("warn",) * 2 + ("error",)
ROUTES = ("/api/v1/cart", "/api/v1/search", "/api/v1/login", "/api/v1/pay", "/api/v1/items")
NAMES = ("alice", "bob", "carol", "dave", "erin", "frank", "grace", "heidi", "ivan", "judy")


# ----------------------------------------------------------------------------- data


def luhn_ok(digits: str) -> bool:
    total = 0
    for i, ch in enumerate(reversed(digits)):
        d = int(ch)
        if i % 2 == 1:
            d = d * 2 - 9 if d > 4 else d * 2
        total += d
    return total % 10 == 0


def _luhn_digit(body: str) -> str:
    for d in "0123456789":
        if luhn_ok(body + d):
            return d
    raise AssertionError


def _card(rng: random.Random) -> str:
    body = "4" + "".join(rng.choice("0123456789") for _ in range(14))
    digits = body + _luhn_digit(body)
    style = rng.randrange(3)
    if style == 0:
        return digits
    sep = " " if style == 1 else "-"
    return sep.join(digits[i:i + 4] for i in range(0, 16, 4))


def _order_id(rng: random.Random) -> str:
    body = "".join(rng.choice("0123456789") for _ in range(15))
    good = _luhn_digit(body)
    return body + str((int(good) + 1 + rng.randrange(9)) % 10)      # any digit but the valid one


def make_logs(n: int = 50_000, seed: int = 0
              ) -> Tuple[List[Tuple[Dict[str, str], Line]], List[List[str]], List[List[str]]]:
    """Returns (records, pii, decoys): records are (labels, line); pii[i] lists the sensitive
    substrings planted in line i, decoys[i] the look-alikes that must survive scrubbing."""
    rng = random.Random(seed)
    records, pii, decoys = [], [], []
    for i in range(n):
        svc, level = rng.choice(SERVICES), rng.choice(LEVELS)
        status = 500 if level == "error" else rng.choice((200, 200, 200, 201, 404))
        req = f"{rng.getrandbits(64):016x}"
        email = f"{rng.choice(NAMES)}.{rng.randrange(10_000)}@example.com"
        ip = f"203.0.{rng.randrange(256)}.{rng.randrange(1, 255)}"
        secrets, looks = [email, ip], []
        parts = [f"ts=2024-05-01T{i // 36000 % 24:02d}:{i // 600 % 60:02d}:{i // 10 % 60:02d}."
                 f"{i % 10}00Z", f"level={level}", f"svc={svc}", f"pod={svc}-{rng.randrange(8)}",
                 f"route={rng.choice(ROUTES)}", f"status={status}",
                 f"dur_ms={int(rng.expovariate(1 / 40))}", f"req={req}", f"user={email}",
                 f"client_ip={ip}"]
        if svc == "payments" and rng.random() < 0.5:
            card = _card(rng)
            parts.append(f'card="{card}"')
            secrets.append(card)
        if rng.random() < 0.3:
            order = _order_id(rng)
            parts.append(f"order={order}")
            looks.append(order)
        if svc == "auth" and rng.random() < 0.3:
            token = "eyJ" + "".join(rng.choice("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                                                "0123456789-_") for _ in range(40))
            parts.append(f'authorization="Bearer {token}"')
            secrets.append(token)
        parts.append('msg="' + ("upstream timeout" if status == 500 else "request served") + '"')
        records.append(({"svc": svc, "level": level}, " ".join(parts)))
        pii.append(secrets)
        decoys.append(looks)
    return records, pii, decoys


# ----------------------------------------------------------------------------- scrubbing

EMAIL = re.compile(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
BEARER = re.compile(r"(?i)\b(bearer)\s+[A-Za-z0-9\-._~+/]+=*")
CARD_CANDIDATE = re.compile(r"(?<!\d)(?:\d[ -]?){12,18}\d(?!\d)")
IPV4 = re.compile(r"\b(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})\b")


def _card_or_keep(m: "re.Match[str]") -> str:
    digits = re.sub(r"[ -]", "", m.group(0))
    return "<card>" if 13 <= len(digits) <= 19 and luhn_ok(digits) else m.group(0)


def scrub(line: Line) -> Line:
    """Order matters: tokens first (they can contain anything), then emails, cards (only if
    the Luhn checksum holds, so order ids survive), then IPs truncated to their /24."""
    line = BEARER.sub(r"\1 <token>", line)
    line = EMAIL.sub("<email>", line)
    line = CARD_CANDIDATE.sub(_card_or_keep, line)
    return IPV4.sub(lambda m: f"{m.group(1)}.{m.group(2)}.{m.group(3)}.0", line)


def naive_scrub(line: Line) -> Line:
    line = EMAIL.sub("<email>", line)
    return re.sub(r"\b\d{16}\b", "<card>", line)


def scrub_quality(lines: Sequence[Line], pii: Sequence[List[str]], decoys: Sequence[List[str]],
                  scrubber=scrub) -> Dict[str, int]:
    leaked = kept = planted = looks = 0
    for line, secrets, fakes in zip(lines, pii, decoys):
        out = scrubber(line)
        planted += len(secrets)
        leaked += sum(1 for s in secrets if s in out)
        looks += len(fakes)
        kept += sum(1 for f in fakes if f in out)
    return {"planted": planted, "leaked": leaked, "decoys": looks, "decoys_kept": kept}


# ----------------------------------------------------------------------------- indexing

TOKEN = re.compile(r"[a-z0-9_]+")


def tokens(line: Line) -> List[str]:
    return TOKEN.findall(line.lower())


def varint_len(x: int) -> int:
    n = 1
    while x >= 128:
        x >>= 7
        n += 1
    return n


def grep(lines: Sequence[Line], needle: str) -> List[int]:
    return [i for i, line in enumerate(lines) if needle in line]


class FullTextIndex:
    """token -> sorted line ids. Size = term dictionary (term bytes + an assumed 8 bytes of
    per-term overhead) + postings stored as varint deltas. The lines themselves are stored
    too (compressed), so the index is paid ON TOP of the data."""

    def __init__(self, lines: Sequence[Line]) -> None:
        self.lines = lines
        self.postings: Dict[str, List[int]] = {}
        for i, line in enumerate(lines):
            for t in set(tokens(line)):
                self.postings.setdefault(t, []).append(i)

    def postings_bytes(self, term: str) -> int:
        ids, prev, size = self.postings.get(term, []), 0, 0
        for i in ids:
            size += varint_len(i - prev)
            prev = i
        return size

    def index_bytes(self) -> int:
        return sum(len(t) + 8 + self.postings_bytes(t) for t in self.postings)

    def search(self, needle: str) -> Tuple[List[int], int]:
        """Lines containing `needle` (a substring made of whole tokens): intersect the token
        postings, then confirm on the candidate lines. Returns (ids, index bytes read)."""
        terms = tokens(needle)
        lists = sorted((self.postings.get(t, []) for t in terms), key=len)
        cand = set(lists[0]) if lists else set()
        for other in lists[1:]:
            cand &= set(other)
        read = sum(self.postings_bytes(t) for t in terms)
        return sorted(i for i in cand if needle in self.lines[i]), read


class LabelIndex:
    """Streams keyed by their label set; each stream's lines are cut into ~`chunk_bytes`
    chunks, compressed with zlib. The index maps labels -> chunk references only."""

    def __init__(self, records: Sequence[Tuple[Dict[str, str], Line]],
                 chunk_bytes: int = 64 * 1024) -> None:
        self.streams: Dict[Tuple[Tuple[str, str], ...], List[Tuple[bytes, List[int]]]] = {}
        pending: Dict[Tuple[Tuple[str, str], ...], Tuple[List[str], List[int], int]] = {}
        for i, (labels, line) in enumerate(records):
            key = tuple(sorted(labels.items()))
            buf, ids, size = pending.get(key, ([], [], 0))
            buf.append(line)
            ids.append(i)
            size += len(line) + 1
            if size >= chunk_bytes:
                self._flush(key, buf, ids)
                buf, ids, size = [], [], 0
            pending[key] = (buf, ids, size)
        for key, (buf, ids, _) in pending.items():
            if buf:
                self._flush(key, buf, ids)

    def _flush(self, key, buf: List[str], ids: List[int]) -> None:
        self.streams.setdefault(key, []).append(
            (zlib.compress("\n".join(buf).encode(), 6), list(ids)))

    def chunk_bytes(self) -> int:
        return sum(len(c) for chunks in self.streams.values() for c, _ in chunks)

    def index_bytes(self) -> int:
        """Per stream: its label string; per chunk: an assumed 32-byte reference
        (object key, time range, size)."""
        return sum(len(repr(k)) + 32 * len(v) for k, v in self.streams.items())

    def query(self, selector: Dict[str, str], needle: str) -> Tuple[List[int], int, int]:
        """{selector} |= needle. Returns (ids, chunks fetched, bytes decompressed and scanned)."""
        hits, fetched, scanned = [], 0, 0
        for key, chunks in self.streams.items():
            labels = dict(key)
            if any(labels.get(k) != v for k, v in selector.items()):
                continue
            for blob, ids in chunks:
                text = zlib.decompress(blob).decode()
                fetched += 1
                scanned += len(text)
                for line_id, line in zip(ids, text.split("\n")):
                    if needle in line:
                        hits.append(line_id)
        return sorted(hits), fetched, scanned


def monthly_storage_cost(raw_tb_per_day: float, retention_days: int, compression: float,
                         index_ratio: float, ssd_per_gb: float = 0.08,
                         object_per_gb: float = 0.023, replicas: int = 2, fill: float = 0.7
                         ) -> Dict[str, float]:
    """Steady-state storage bill (USD/month) for `retention_days` of logs.
    Full-text: compressed source + inverted index on SSD, `replicas` copies (primary + replica),
    disks provisioned `fill` full (headroom for merges and surges): the hot tier.
    Label-only: compressed chunks on object storage (durability is the store's job), index ~0.
    Prices are ASSUMPTIONS, the repo's canonical ones: network block SSD $0.08/GB-month
    (principal/cost_model.py) and object storage $0.023/GB-month (interviews/README.md).
    Compute (ingest, indexing, queries) is not included."""
    raw_gb = raw_tb_per_day * 1000 * retention_days
    full_text = raw_gb * (1 / compression + index_ratio) * replicas / fill * ssd_per_gb
    label_only = raw_gb / compression * object_per_gb
    return {"raw_gb": raw_gb, "full_text": full_text, "label_only": label_only}


# ----------------------------------------------------------------------------- demo


def _demo() -> None:
    records, pii, decoys = make_logs()
    lines = [line for _, line in records]
    raw = sum(len(x) + 1 for x in lines)
    print(f"{len(lines):,} log lines, {raw / 1e6:.1f} MB raw, ~{raw / len(lines):.0f} bytes each")
    print("  e.g.", scrub(lines[7])[:150], "...")

    print("\n1. Scrubbing at the agent (before the line leaves the host)")
    for name, fn in (("naive (email + \\d{16})", naive_scrub), ("scrub()", scrub)):
        q = scrub_quality(lines, pii, decoys, fn)
        print(f"   {name:24s} PII leaked {q['leaked']:,}/{q['planted']:,}   order ids kept "
              f"{q['decoys_kept']:,}/{q['decoys']:,}")

    print("\n2. Two ways to index")
    fti = FullTextIndex(lines)
    lab = LabelIndex(records)
    comp = lab.chunk_bytes()
    print(f"   compressed chunks (zlib)    {comp / 1e6:6.2f} MB  ({raw / comp:.1f}x smaller than raw)")
    print(f"   full-text inverted index    {fti.index_bytes() / 1e6:6.2f} MB  "
          f"({fti.index_bytes() / raw:.0%} of raw), {len(fti.postings):,} terms")
    print(f"   label index                 {lab.index_bytes() / 1e3:6.1f} KB  "
          f"({len(lab.streams)} streams, {sum(len(v) for v in lab.streams.values())} chunks)")

    rid = lines[31_337].split("req=")[1].split()[0]
    svc = records[31_337][0]["svc"]
    print("\n3. Queries: full-text reads postings; label-only decompresses and greps streams")
    for needle, selectors in ((rid, ({"svc": svc}, {})),
                              ("upstream timeout", ({"level": "error"}, {}))):
        ids, read = fti.search(needle)
        print(f"   '{needle}': full-text {len(ids):,} hits, {read:,} bytes of postings read")
        for sel in selectors:
            ids2, fetched, scanned = lab.query(sel, needle)
            print(f"   {'':{len(needle) + 4}s}label-only {str(sel or '{}'):18s} {len(ids2):,} hits, "
                  f"{fetched} chunks, {scanned / 1e6:.1f} MB decompressed and scanned")

    ratio = fti.index_bytes() / raw
    cost = monthly_storage_cost(10, 30, raw / comp, ratio)
    real = monthly_storage_cost(10, 30, raw / comp, 1.0 - comp / raw)
    print(f"\n4. 10 TB/day raw, 30-day retention ({cost['raw_gb'] / 1e3:,.0f} TB raw), "
          f"compression {raw / comp:.1f}x, index {ratio:.0%} of raw:")
    print(f"   full-text on SSD at $0.08/GB-month, 2 copies, disks 70% full: "
          f"${cost['full_text']:,.0f}/month (${real['full_text']:,.0f} at an assumed 1.0x raw "
          f"per copy for a full engine)")
    print(f"   label-only chunks on object storage at $0.023/GB-month: "
          f"${cost['label_only']:,.0f}/month")


if __name__ == "__main__":
    _demo()
