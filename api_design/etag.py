"""
Optimistic concurrency over HTTP from scratch: ETags, If-Match, 412 and the lost update.

The lost update: two clients GET the same document, each changes a different field, each PUTs
the whole document back. The second PUT silently erases the first change. Nobody gets an error.
HTTP's fix is optimistic concurrency control without locks:

    GET  /docs/1                    -> 200, ETag: "v7-3f2a..."      (a version validator)
    PUT  /docs/1  If-Match: "v7-…"  -> 200, ETag: "v8-…"   if the doc is still at v7
                                    -> 412 Precondition Failed if someone wrote first:
                                       re-GET, re-apply your change, retry
    PUT  /docs/1  (no If-Match)     -> 428 Precondition Required, if the server insists
    GET  /docs/1  If-None-Match: "v8-…" -> 304 Not Modified (no body: saves bandwidth)

It is the HTTP spelling of `UPDATE docs SET ..., version = version + 1 WHERE id = 1 AND
version = 7` (0 rows updated = conflict). No lock is held between read and write, so a client
that walks away blocks nobody; the cost is retries under contention.

Run:
    python api_design/etag.py
"""
from __future__ import annotations

import copy
import hashlib
import json
from dataclasses import dataclass
from typing import Dict, Optional

from scheduler import Scheduler


@dataclass
class HttpResponse:
    status: int
    body: Optional[Dict] = None
    etag: str = ""
    nbytes: int = 0


def make_etag(version: int, body: Dict) -> str:
    """Strong validator: changes whenever the representation changes. Including the version
    (not only a content hash) avoids ABA: content A -> B -> A gets a NEW etag each time."""
    digest = hashlib.sha256(json.dumps(body, sort_keys=True).encode()).hexdigest()[:12]
    return f'"v{version}-{digest}"'


class DocumentStore:
    """A tiny resource server for /docs/{id}."""

    def __init__(self, require_if_match: bool = False):
        self.docs: Dict[str, Dict] = {}
        self.versions: Dict[str, int] = {}
        self.require_if_match = require_if_match
        self.writes = 0

    def create(self, doc_id: str, body: Dict) -> HttpResponse:
        self.docs[doc_id], self.versions[doc_id] = copy.deepcopy(body), 1
        return HttpResponse(201, copy.deepcopy(body), make_etag(1, body))

    def current_etag(self, doc_id: str) -> str:
        return make_etag(self.versions[doc_id], self.docs[doc_id])

    def get(self, doc_id: str, if_none_match: str = "") -> HttpResponse:
        if doc_id not in self.docs:
            return HttpResponse(404)
        tag = self.current_etag(doc_id)
        if if_none_match and if_none_match == tag:
            return HttpResponse(304, None, tag, 0)
        body = copy.deepcopy(self.docs[doc_id])
        return HttpResponse(200, body, tag, len(json.dumps(body)))

    def put(self, doc_id: str, body: Dict, if_match: str = "") -> HttpResponse:
        if doc_id not in self.docs:
            return HttpResponse(404)
        if not if_match and self.require_if_match:
            return HttpResponse(428, {"error": "If-Match header required"})
        if if_match and if_match != "*" and if_match != self.current_etag(doc_id):
            return HttpResponse(412, {"error": "resource changed since you read it"},
                                self.current_etag(doc_id))
        # In a real database the compare above and this write are one atomic statement.
        self.docs[doc_id] = copy.deepcopy(body)
        self.versions[doc_id] += 1
        self.writes += 1
        return HttpResponse(200, copy.deepcopy(body), self.current_etag(doc_id))


@dataclass
class Stats:
    requests: int = 0
    conflicts: int = 0
    done: int = 0


def increment_client(store: DocumentStore, doc_id: str, times: int, use_if_match: bool,
                     stats: Stats, max_retries: int = 1000):
    """Read-modify-write `count += 1` and append a tag, `times` times. Each HTTP call is a yield
    point: another client may run between our GET and our PUT."""
    for _ in range(times):
        for _ in range(max_retries):
            r = store.get(doc_id)
            stats.requests += 1
            yield
            body = r.body
            body["count"] += 1
            body["log"].append(len(body["log"]))
            w = store.put(doc_id, body, r.etag if use_if_match else "")
            stats.requests += 1
            yield
            if w.status == 200:
                stats.done += 1
                break
            stats.conflicts += 1                       # 412: someone wrote first; start over
        else:
            raise RuntimeError("gave up after max_retries conflicts")


def simulate(n_clients: int, increments: int, use_if_match: bool, seed: int) -> Dict:
    sched = Scheduler(seed)
    store = DocumentStore()
    store.create("d1", {"count": 0, "log": []})
    stats = Stats()
    for _ in range(n_clients):
        sched.spawn(increment_client(store, "d1", increments, use_if_match, stats))
    sched.run()
    want = n_clients * increments
    got = store.docs["d1"]["count"]
    return {"expected": want, "final": got, "lost": want - got, "conflicts": stats.conflicts,
            "requests": stats.requests, "requests_per_write": stats.requests / want,
            "log_ok": store.docs["d1"]["log"] == list(range(got))}


def main() -> None:
    print("1. HTTP conditional requests")
    s = DocumentStore(require_if_match=True)
    tag1 = s.create("d1", {"title": "draft", "count": 0, "log": []}).etag
    print(f"  GET  -> ETag {tag1}")
    print(f"  PUT without If-Match            -> {s.put('d1', {'title': 'x'}).status}")
    ok = s.put("d1", {"title": "final", "count": 0, "log": []}, tag1)
    print(f"  PUT If-Match {tag1}  -> {ok.status}, new ETag {ok.etag}")
    print(f"  PUT If-Match {tag1}  -> {s.put('d1', {'title': 'stale'}, tag1).status} "
          "(stale validator)")
    print(f"  GET If-None-Match current       -> {s.get('d1', ok.etag).status}  "
          f"(0 body bytes instead of {s.get('d1').nbytes})")

    print("\n2. 8 clients x 50 read-modify-write increments, random interleaving")
    for use in (False, True):
        r = simulate(8, 50, use, seed=3)
        print(f"  {'If-Match' if use else 'blind PUT':<9}  final count {r['final']:>3} / "
              f"{r['expected']}  lost {r['lost']:>3}  412s {r['conflicts']:>4}  "
              f"HTTP requests per successful write {r['requests_per_write']:.2f}")

    print("\n3. Contention: requests per successful write with If-Match")
    for n in (1, 2, 4, 8, 16, 32):
        r = simulate(n, 20, True, seed=5)
        b = simulate(n, 20, False, seed=5)
        print(f"  {n:>2} clients: {r['requests_per_write']:5.2f} req/write   "
              f"(blind PUT loses {b['lost'] / b['expected']:5.1%} of updates)")


if __name__ == "__main__":
    main()
