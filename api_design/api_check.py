"""
Correctness checks for everything in api_design/: every mechanism against a brute-force
reference, a closed-form formula or an invariant, over many seeded random trials. Each section
also runs a deliberately broken variant (a negative control) to prove the test has teeth.

  1. pagination: keyset never duplicates or skips under concurrent inserts/deletes; offset does;
     keyset without an id tiebreaker skips ties; keyset over a MUTABLE sort key duplicates and
     skips, unless edits only move rows past the cursor (the sync pattern: re-delivered, never
     skipped); page tokens reject tampering; cost model
  2. idempotency keys: N concurrent duplicates -> exactly one side effect and identical
     responses (check-then-act store double-charges); 409 / 422 / TTL; lossy network retries
     match 1/(1-p) without keys and exactly 1 with keys; crash mid-request needs end-to-end keys
  3. webhooks: HMAC verification rejects tampering, stale and future timestamps, supports
     rotation; a leaky compare is forgeable by timing, a constant-time one is not; retry
     schedule; jitter de-synchronises a retry storm; receivers dedupe and order by version
  4. ETags: If-Match prevents lost updates (blind PUT loses them); 412 / 428 / 304
  5. schema evolution: varint/zigzag round trips; every message round-trips; old reader/new
     writer and new reader/old writer agree; unknown fields survive an old middleman;
     reusing a field number or a positional format corrupts data; a BACKWARD schema registry
     admits drop-then-reuse, BACKWARD_TRANSITIVE rejects it; FULL_TRANSITIVE histories are
     pairwise compatible
  6. GraphQL: DataLoader result == naive result with a constant number of queries; with `first`
     applied per parent key it reads exactly the rows returned (plain IN + slice over-reads:
     control); count_nodes == a level-by-level count; the static object bound is never below the
     real object count; GitHub's connection-only node count reproduces GitHub's documented
     example; limits reject expensive queries

Run:
    python api_design/api_check.py
"""
from __future__ import annotations

import json
import random
import time

import etag
import graphql_n1 as gql
import idempotency as idem
import pagination as pg
import schema_evolution as se
import webhooks as wh

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


# --------------------------------------------------------------------------- 1. pagination

def check_pagination():
    print("\n1. Pagination")
    tot = {"keyset": [0, 0], "offset": [0, 0], "notie": [0, 0]}
    stable_rows = 0
    for trial in range(60):
        rng = random.Random(trial)
        n, limit = rng.randrange(200, 500), rng.randrange(1, 30)
        ins, dels = rng.randrange(0, 4), rng.randrange(0, 4)
        key_range = rng.choice([0, 0, 50])
        for method, tiebreak, label in (("keyset", True, "keyset"), ("offset", True, "offset"),
                                        ("keyset", False, "notie")):
            kr = 50 if label == "notie" else key_range
            mut = (0, 0) if label == "notie" else (ins, dels)
            d, s, stable = pg.anomaly_rate(method, n, limit, mut[0], mut[1], seed=trial,
                                           key_range=kr, tiebreak=tiebreak)
            tot[label][0] += d
            tot[label][1] += s
            if label == "keyset":
                stable_rows += stable
    report("keyset pagination: no duplicates, no skipped stable rows under concurrent mutations",
           tot["keyset"] == [0, 0],
           f"60 traversals, {stable_rows:,} stable rows, dup {tot['keyset'][0]}, "
           f"skip {tot['keyset'][1]}")
    report("negative control: offset pagination duplicates and skips under the same mutations",
           tot["offset"][0] > 0 and tot["offset"][1] > 0,
           f"dup {tot['offset'][0]:,}, skip {tot['offset'][1]:,}")
    report("negative control: keyset without an id tiebreaker skips rows with equal sort keys",
           tot["notie"][1] > 0, f"skip {tot['notie'][1]:,} with no mutations at all")

    moved = {"random": [0, 0], "head": [0, 0], "tail": [0, 0]}
    for trial in range(30):
        rng = random.Random(500 + trial)
        n, limit = rng.randrange(200, 500), rng.randrange(5, 30)
        for move_to in moved:
            d, s, _ = pg.anomaly_rate("keyset", n, limit, 1, 1, seed=500 + trial, moves=2,
                                      move_to=move_to)
            moved[move_to][0] += d
            moved[move_to][1] += s
    report("negative control: keyset over a MUTABLE sort key (edits re-key rows) duplicates "
           "and skips", moved["random"][0] > 0 and moved["random"][1] > 0 and
           moved["head"][1] > 0,
           f"30 traversals, 2 re-keyed rows per page: anywhere dup {moved['random'][0]:,} skip "
           f"{moved['random'][1]:,}; to the top skip {moved['head'][1]:,}")
    ok, dups, rows = True, 0, 0
    for trial in range(30):
        rng = random.Random(700 + trial)
        t = pg.make_table(rng.randrange(200, 500), rng)
        initial = t.ids()
        mut = pg.Mutator(rng, 0, 1, moves=1, move_to="tail")
        got = pg.traverse(t, "keyset", rng.randrange(10, 40), mut)
        stable = [i for i in initial if i not in mut.deleted]
        ok &= set(stable) <= set(got)
        dups += len(got) - len(set(got))
        rows += len(stable)
    report("sync pattern (updated_at ascending, an edit moves the row to the end): no skips; "
           "repeats are re-deliveries the client dedupes by id", ok and dups > 0,
           f"30 traversals, {rows:,} stable rows all delivered, {dups:,} re-deliveries")

    ok = True
    for seed in range(20):
        rng = random.Random(100 + seed)
        t = pg.make_table(rng.randrange(0, 300), rng, rng.choice([0, 30]))
        limit = rng.randrange(1, 40)
        want = t.ids()
        ok &= pg.traverse(t, "offset", limit) == want == pg.traverse(t, "keyset", limit)
    report("without mutations both methods return exactly the sorted table", ok, "20 tables")

    codec = pg.CursorCodec(b"k", ttl=60)
    q = {"filter": "x"}
    ok, pages = True, 0
    for seed in range(15):
        rng = random.Random(seed)
        t = pg.make_table(rng.randrange(0, 250), rng, 20)
        size = rng.randrange(1, 50)
        got, token = [], ""
        while True:
            r = pg.list_items(t, codec, q, token, size)
            pages += 1
            ok &= len(r["items"]) <= size
            got += r["items"]
            token = r["next_page_token"]
            if not token:
                break
            ok &= len(r["items"]) == size
        ok &= got == t.ids()
    report("list_items: page_size+1 trick ends exactly at the last row, no COUNT(*)", ok,
           f"{pages} pages")

    t = pg.make_table(100, random.Random(1))
    token = pg.list_items(t, codec, q, page_size=10)["next_page_token"]
    p64, t64 = token.split(".")
    body = json.loads(pg._b64d(p64))
    body["k"][1] += 1
    forged = pg._b64e(json.dumps(body, separators=(",", ":"), sort_keys=True).encode()) + "." + t64
    rejected = []
    for bad, qq, now in ((forged, q, 0), (token[:-2] + "AA", q, 0), ("garbage", q, 0),
                         (token, {"filter": "y"}, 0), (token, q, 61)):
        try:
            pg.list_items(t, codec, qq, bad, 10, now=now)
            rejected.append(False)
        except pg.CursorError:
            rejected.append(True)
    report("page tokens reject forged position, bad tag, garbage, other query, expiry",
           all(rejected), f"{sum(rejected)}/5 rejected")

    cost = pg.rows_read_at_depth(20_000, 20, [0, 1_000, 10_000, 19_000])
    ok = cost["offset"] == [20, 1_020, 10_020, 19_020] and cost["keyset"] == [20] * 4
    report("cost model: offset reads depth + limit rows, keyset reads limit rows", ok,
           f"offset {cost['offset']}, keyset {cost['keyset']}")


# ------------------------------------------------------------------------- 2. idempotency

def check_idempotency():
    print("\n2. Idempotency keys")
    ok, runs, multi, extra = True, 0, 0, 0
    for seed in range(150):
        n = 2 + seed % 7
        server, out = idem.run_concurrent_duplicates(n, seed)
        bodies = {json.dumps(r.body, sort_keys=True) for r in out}
        charges = len(server.processor.charges)
        ok &= charges == 1 and len(bodies) == 1
        ok &= all(r.status == 201 for r in out) and len(out) == n
        runs += n
        multi += charges > 1
        extra += max(charges - 1, 0)
    report("N concurrent duplicates -> exactly one charge, identical 201 responses", ok,
           f"150 races, {runs} requests, N = 2..8; {multi} of 150 races charged more than once, "
           f"{extra} extra charges")

    doubles = 0
    for seed in range(150):
        server, _ = idem.run_concurrent_duplicates(2 + seed % 7, seed, idem.CheckThenActStore(
            lock_timeout=10 ** 6))
        doubles += len(server.processor.charges) > 1
    report("negative control: check-then-act key store double-charges", doubles > 0,
           f"{doubles}/150 races charged more than once")

    def call(server, req):
        g = server.handle(req)
        try:
            while True:
                next(g)
        except StopIteration as stop:
            return stop.value

    clock = [0]
    server = idem.PaymentServer(idem.IdempotencyStore(ttl=100, lock_timeout=10))
    server.clock = lambda: clock[0]
    a = idem.Request("POST", "/v1/payments", {"amount": 5, "customer": "c"}, key="k")
    b = idem.Request("POST", "/v1/payments", {"amount": 6, "customer": "c"}, key="k")
    bad = idem.Request("POST", "/v1/payments", {"amount": -1, "customer": "c"}, key="v")
    fixed = idem.Request("POST", "/v1/payments", {"amount": 1, "customer": "c"}, key="v")
    s1, s2, s3 = call(server, a).status, call(server, a).status, call(server, b).status
    s4, s5 = call(server, bad).status, call(server, fixed).status
    server.store.records["k"].state = "in_flight"
    server.store.records["k"].locked_at = clock[0] = 50
    s6 = call(server, a).status
    clock[0] = 200
    s7 = call(server, a).status
    charges = len(server.processor.charges)
    ok = (s1, s2, s3, s4, s5, s6, s7) == (201, 201, 422, 400, 201, 409, 201)
    report("201, replay 201, other body 422, invalid 400 (not stored), fixed retry 201, "
           "in-flight 409, after TTL re-executes", ok,
           f"statuses {[s1, s2, s3, s4, s5, s6, s7]}, charges {charges}")

    worst = 0.0
    for p in (0.1, 0.2, 0.3):
        r = idem.simulate_payments(3_000, p, seed=int(p * 100))
        k = idem.simulate_payments(3_000, p, seed=int(p * 100), use_keys=False)
        worst = max(worst, abs(k["charges_per_payment"] * (1 - p) - 1))
        ok_keys = r["charges_per_payment"] == 1.0 and r["double_charged"] == 0 \
            and r["answered"] == 3_000
        if p == 0.2:
            detail = (f"p=0.2: with keys {r['charges_per_payment']:.3f}, without "
                      f"{k['charges_per_payment']:.3f} vs 1/(1-p) = {1 / (1 - p):.3f}")
    report("lossy network: keys -> exactly 1 charge each; no keys -> 1/(1-p) charges",
           ok_keys and worst < 0.03, detail + f"; max rel. error {worst:.1%}")

    a = idem.simulate_payments(2_000, 0.1, seed=5, crash_rate=0.05, propagate=False)
    b = idem.simulate_payments(2_000, 0.1, seed=5, crash_rate=0.05, propagate=True)
    report("crash after the side effect: key propagated downstream -> no double charge",
           b["double_charged"] == 0 and b["answered"] == 2_000 and b["never_charged"] == 0,
           f"double-charged {b['double_charged']}, all {b['answered']:,} answered")
    report("negative control: key not propagated -> the retry after a crash charges again",
           a["double_charged"] > 0, f"double-charged {a['double_charged']} of 2,000")


# ---------------------------------------------------------------------------- 3. webhooks

def check_webhooks():
    print("\n3. Webhooks")
    rng = random.Random(7)
    secret, now = b"whsec_abc", 1_700_000_000
    accepted = rejected = 0
    for _ in range(300):
        payload = bytes(rng.randrange(256) for _ in range(rng.randrange(1, 200)))
        h = wh.sign_header([secret], now, payload)
        accepted += wh.verify(secret, h, payload, now + rng.randrange(-300, 301))[0]
        i = rng.randrange(len(payload))
        tampered = payload[:i] + bytes([payload[i] ^ (1 + rng.randrange(255))]) + payload[i + 1:]
        moved = h.replace(f"t={now}", f"t={now + 1}")
        rejected += not wh.verify(secret, h, tampered, now)[0]
        rejected += not wh.verify(secret, moved, payload, now)[0]
        rejected += not wh.verify(b"whsec_other", h, payload, now)[0]
    report("valid signatures accepted; tampered body, moved timestamp, wrong secret rejected",
           accepted == 300 and rejected == 900, f"{accepted}/300 accepted, {rejected}/900 "
           "rejected")

    p = b'{"id":"evt_1"}'
    h = wh.sign_header([secret], now, p)
    edges = [wh.verify(secret, h, p, now + d)[0] for d in (-300, 300, -301, 301, 86_400)]
    report("timestamp tolerance: |now - t| <= 300 s accepted, 301 s and replays a day later "
           "rejected", edges == [True, True, False, False, False], f"{edges}")

    old, new = b"whsec_old", b"whsec_new"
    h2 = wh.sign_header([old, new], now, p)
    ok = wh.verify(old, h2, p, now)[0] and wh.verify(new, h2, p, now)[0]
    report("secret rotation: one header with two v1 signatures verifies under either secret", ok)

    target = wh.signature(secret, now, p)
    forged, q = wh.timing_attack(lambda g: wh.leaky_equals(g, target))
    forged2, _ = wh.timing_attack(lambda g: wh.constant_time_equals(g, target))
    times = {wh.constant_time_equals(("%064x" % rng.getrandbits(256)), target)[1]
             for _ in range(200)}
    report("negative control: early-exit compare leaks; signature forged by timing alone",
           forged == target, f"{q:,} queries instead of 16^64")
    report("constant-time compare: same time for every guess, forgery fails",
           forged2 != target and len(times) == 1, f"{len(times)} distinct timing(s)")

    ds = wh.retry_delays(15)
    ok = ds == [min(6 * 3600, 60 * 2 ** i) for i in range(15)]
    r2 = random.Random(1)
    full = wh.retry_delays(15, jitter="full", rng=r2)
    eq = wh.retry_delays(15, jitter="equal", rng=r2)
    ok &= all(0 <= f <= d and d / 2 <= e <= d for f, e, d in zip(full, eq, ds))
    report("retry schedule = min(cap, base * 2^i); jitter stays inside its bounds", ok,
           f"{wh.attempts_within(3 * 86400)} attempts fit in 3 days")

    none = wh.simulate_storm(5_000, 1800, 50, "none", seed=1)
    eqj = wh.simulate_storm(5_000, 1800, 50, "equal", seed=1)
    report("negative control: without jitter 5,000 synchronized retries never fit 50 req/s",
           none["delivered"] < 5_000 and none["peak_after_recovery"] == 5_000 - 0,
           f"delivered {none['delivered']:,} / 5,000, peak {none['peak_after_recovery']:,} req/s")
    report("with jitter every event is delivered, peak after recovery below capacity",
           eqj["delivered"] == 5_000 and eqj["peak_after_recovery"] <= 50,
           f"all delivered after {eqj['all_delivered_s'] / 60:.0f} min, peak "
           f"{eqj['peak_after_recovery']} req/s")

    safe_ok, naive_bad = True, 0
    for seed in range(40):
        events = wh.make_events(15, 8)
        stream = wh.deliver(events, random.Random(seed), fail_rate=0.15, dup_rate=0.1)
        want = wh.latest_state(events)
        s, n = wh.SafeReceiver(), wh.NaiveReceiver()
        for e in stream:
            s.handle(e)
            n.handle(e)
        safe_ok &= s.state == want and s.emails == len(events)
        naive_bad += n.state != want or n.emails != len(events)
    report("receiver with event-id dedupe + version check converges, one effect per event",
           safe_ok, "40 reordered at-least-once streams")
    report("negative control: last-arrival-wins receiver ends stale or double-acts", naive_bad > 0,
           f"{naive_bad}/40 streams wrong")


# ------------------------------------------------------------------------------- 4. ETags

def check_etags():
    print("\n4. ETags and conditional requests")
    ok, conflicts, lost_blind = True, 0, 0
    for seed in range(30):
        n = 2 + seed % 7
        r = etag.simulate(n, 15, True, seed)
        ok &= r["lost"] == 0 and r["log_ok"]
        conflicts += r["conflicts"]
        lost_blind += etag.simulate(n, 15, False, seed)["lost"]
    report("If-Match: no lost updates under random interleavings (412 + retry)", ok,
           f"30 runs, 2..8 clients, {conflicts:,} 412s retried")
    report("negative control: blind PUT loses updates", lost_blind > 0,
           f"{lost_blind:,} increments lost")
    s = etag.DocumentStore(require_if_match=True)
    t1 = s.create("d", {"a": 1}).etag
    codes = [s.put("d", {"a": 2}).status, s.put("d", {"a": 2}, t1).status,
             s.put("d", {"a": 3}, t1).status]
    t2 = s.get("d").etag
    codes += [s.get("d", t2).status, s.get("d", t1).status, s.put("d", {"a": 4}, "*").status]
    s.put("d", {"a": 2}, s.get("d").etag)
    aba = s.get("d").etag != t2
    report("428 without If-Match, 200, 412 stale, 304 / 200 on If-None-Match, * matches; "
           "A->B->A gets a new ETag", codes == [428, 200, 412, 304, 200, 200] and aba,
           f"{codes}")


# --------------------------------------------------------------------- 5. schema evolution

def check_schema():
    print("\n5. Schema evolution (protobuf-style TLV)")
    rng = random.Random(3)
    vals = [0, 1, 127, 128, 255, 300, 16_383, 16_384, 2 ** 32, 2 ** 64 - 1] + \
        [rng.getrandbits(rng.randrange(1, 64)) for _ in range(2_000)]
    ok = all(se.decode_varint(se.encode_varint(v), 0) == (v, len(se.encode_varint(v)))
             for v in vals)
    ok &= se.encode_varint(300) == b"\xac\x02" and len(se.encode_varint(2 ** 64 - 1)) == 10
    sv = [rng.randrange(-2 ** 62, 2 ** 62) for _ in range(2_000)] + [0, -1, 1]
    ok &= all(se.unzigzag(se.zigzag(v)) == v for v in sv)
    ok &= [se.zigzag(v) for v in (0, -1, 1, -2, 2)] == [0, 1, 2, 3, 4]
    report("varint and zigzag round-trip; 300 -> ac 02; 2^64-1 takes 10 bytes", ok,
           f"{len(vals) + len(sv):,} values")

    ok, n = True, 0
    for schema in (se.V1, se.V2, se.V3):
        for _ in range(400):
            m = se.random_message(schema, rng)
            got, unknown = se.decode(schema, se.encode(schema, m))
            ok &= got == m and unknown == b""
            n += 1
    report("decode(encode(m)) == m for random messages (unicode, big ints, repeated)", ok,
           f"{n:,} messages")

    cells = {(w.name, r.name): se.compatibility(w, r, "tlv", 150)
             for w in (se.V1, se.V2, se.V3) for r in (se.V1, se.V2, se.V3)}
    report("old reader/new writer and new reader/old writer: all 9 version pairs decode "
           "correctly", all(v == "ok" for v in cells.values()),
           f"{sum(v == 'ok' for v in cells.values())}/9 ok")

    m = se.random_message(se.V2, rng)
    m.update(display_name="D", karma=-5, tags=["x", "y"])
    seen, unknown = se.decode(se.V1, se.encode(se.V2, m))
    seen["name"] = "edited"
    kept, _ = se.decode(se.V2, se.encode(se.V1, seen, unknown))
    lost, _ = se.decode(se.V2, se.encode(se.V1, seen))
    ok = kept["tags"] == ["x", "y"] and kept["karma"] == -5 and kept["name"] == "edited"
    report("unknown fields survive a v1 middleman that edits and re-encodes (dropped if not "
           "preserved)", ok and lost["tags"] == [], f"{len(unknown)} unknown bytes carried")

    reuse = [se.compatibility(se.V1, se.V3_REUSED, "tlv"),
             se.compatibility(se.V3_REUSED, se.V2, "tlv")]
    report("negative control: reusing deleted field #3 silently corrupts (no decode error)",
           reuse == ["corrupt", "corrupt"], f"v1->v3' {reuse[0]}, v3'->v2 {reuse[1]}")
    pos = [se.compatibility(se.V2, se.V3, "positional"),
           se.compatibility(se.V1, se.V2, "positional")]
    report("negative control: positional encoding corrupts on removal, fails on addition",
           pos == ["corrupt", "error"], f"v2->v3 {pos[0]}, v1->v2 {pos[1]}")

    chain = [se.V1, se.V1_NO_EMAIL, se.V1_PHONE_3]
    latest_only = se.register_all("BACKWARD", chain)
    transitive = se.register_all("BACKWARD_TRANSITIVE", chain)
    replay = se.compatibility(se.V1, se.V1_PHONE_3, "tlv")
    report("schema registry: BACKWARD (latest only) admits drop-email-then-reuse-#3 and old data "
           "then decodes corrupt; BACKWARD_TRANSITIVE rejects the reuse",
           len(latest_only) == 3 and replay == "corrupt" and transitive == chain[:2],
           f"BACKWARD registers {len(latest_only)}/3, BACKWARD_TRANSITIVE {len(transitive)}/3; "
           f"v1 data read with v1c: {replay}")
    pool = [se.V1, se.V2, se.V3, se.V3_REUSED, se.V1_NO_EMAIL, se.V1_PHONE_3]
    ok, pairs = True, 0
    for _ in range(8):
        order = pool[:]
        rng.shuffle(order)
        hist = se.register_all("FULL_TRANSITIVE", order)
        for w in hist:
            for r in hist:
                ok &= se.compatibility(w, r, "tlv", 100, seed=7) == "ok"
                pairs += 1
    report("registry invariant: every FULL_TRANSITIVE history is pairwise compatible both ways",
           ok, f"8 random registration orders of 6 schemas, {pairs} writer x reader pairs "
           f"re-tested with fresh messages")


# ----------------------------------------------------------------------------- 6. GraphQL

def check_graphql():
    print("\n6. GraphQL N+1, DataLoader and cost limits")
    ok, naive_formula, bound_ok, count_ok, trials = True, True, True, True, 0
    limit_ok, rows_plain, rows_limited, rows_needed, overread = True, 0, 0, 0, 0
    for seed in range(12):
        rng = random.Random(seed)
        q = gql.page_query(rng.randrange(1, 30), rng.randrange(1, 8), rng.randrange(1, 6))
        a, b = gql.DB(seed, 200), gql.DB(seed, 200)
        ra, rb = gql.execute_naive(a, q), gql.execute_batched(b, q)
        ok &= ra == rb and b.queries == 4
        users = ra["users"]
        posts = [p for u in users for p in u["posts"]]
        comments = [c for p in posts for c in p["comments"]]
        naive_formula &= a.queries == 1 + len(users) + len(posts) + len(comments)
        count_ok &= gql.count_nodes(ra) == sum(gql.count_direct(ra))
        bound_ok &= gql.count_nodes(ra) <= gql.max_objects(q)
        c = gql.DB(seed, 200)
        rc = gql.execute_batched(c, q, per_key_limit=True)
        needed = len(users) + len(posts) + len(comments) + \
            len({x["author"]["name"] for x in comments if x["author"]})
        limit_ok &= rc == ra and c.queries == 4 and c.rows == needed
        rows_plain, rows_limited, rows_needed = rows_plain + b.rows, rows_limited + c.rows, \
            rows_needed + needed
        overread += b.rows > needed
        trials += 1
    report("DataLoader result == naive result, always 4 queries (one per level)", ok,
           f"{trials} random queries")
    report("naive executor issues 1 + users + posts + comments queries (the N+1)",
           naive_formula)
    report("per-key limit (ROW_NUMBER() OVER (PARTITION BY fk) <= first) reads exactly the rows "
           "returned; plain `IN (...)` + slice in memory over-reads (control)",
           limit_ok and overread > 0 and rows_plain > rows_limited,
           f"{trials} random queries: rows read {rows_limited:,} with the per-key limit = "
           f"{rows_needed:,} needed, {rows_plain:,} without ({overread} of {trials} over-read)")
    r = gql.execute_batched(gql.DB(), gql.QUERY)
    parts = gql.count_direct(r)
    report("count_nodes == users + posts + comments + authors counted level by level",
           count_ok and gql.count_nodes(r) == sum(parts),
           f"{trials} random queries; README query: {' + '.join(map(str, parts))} = "
           f"{sum(parts)}, count_nodes {gql.count_nodes(r)}")
    report("static object bound (max_objects) >= actual objects returned", bound_ok)
    gh_simple = gql.max_nodes({"users": {"args": {"first": 50}, "fields": {
        "posts": {"args": {"first": 10}, "fields": {"title": {}}}}}})
    big = gql.page_query(100, 100, 100)
    report("max_nodes counts connections only, as GitHub documents it",
           gh_simple == 550 and gql.max_objects(big) == 2_010_100,
           f"users(50){{posts(10)}} = {gh_simple} (GitHub's example: 50 + 50 x 10 = 550); "
           f"users(100){{posts(100){{comments(100){{author}}}}}}: 1,010,100 connection nodes, "
           f"{gql.max_objects(big):,} objects incl. authors")
    rej = 0
    for q in (gql.page_query(100, 100, 100), gql.page_query(101, 1, 1),
              {"users": {"args": {"first": 2}, "fields": {"posts": {"fields": {"title": {}}}}}}):
        try:
            gql.max_nodes(q)
        except gql.QueryTooExpensive:
            rej += 1
    report("cost limits reject > 500,000 nodes, first > 100, missing first", rej == 3,
           f"{rej}/3 rejected")


def main():
    t0 = time.time()
    check_pagination()
    check_idempotency()
    check_webhooks()
    check_etags()
    check_schema()
    check_graphql()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("API design check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
