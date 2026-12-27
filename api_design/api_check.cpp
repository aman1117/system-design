/// Correctness checks for everything in api_design/: every mechanism against a brute-force
/// reference, a closed-form formula or an invariant, over many seeded random trials. Each section
/// also runs a deliberately broken variant (a negative control) to prove the test has teeth.
///
///   1. pagination: keyset never duplicates or skips under concurrent inserts/deletes; offset does;
///      keyset without an id tiebreaker skips ties; keyset over a MUTABLE sort key duplicates and
///      skips, unless edits only move rows past the cursor (the sync pattern: re-delivered, never
///      skipped); page tokens reject tampering; cost model
///   2. idempotency keys: N concurrent duplicates -> exactly one side effect and identical
///      responses (check-then-act store double-charges); 409 / 422 / TTL; lossy network retries
///      match 1/(1-p) without keys and exactly 1 with keys; crash mid-request needs end-to-end keys
///   3. webhooks: HMAC verification rejects tampering, stale and future timestamps, supports
///      rotation; a leaky compare is forgeable by timing, a constant-time one is not; retry
///      schedule; jitter de-synchronises a retry storm; receivers dedupe and order by version
///   4. ETags: If-Match prevents lost updates (blind PUT loses them); 412 / 428 / 304
///   5. schema evolution: varint/zigzag round trips; every message round-trips; old reader/new
///      writer and new reader/old writer agree; unknown fields survive an old middleman;
///      reusing a field number or a positional format corrupts data; a BACKWARD schema registry
///      admits drop-then-reuse, BACKWARD_TRANSITIVE rejects it; FULL_TRANSITIVE histories are
///      pairwise compatible
///   6. GraphQL: DataLoader result == naive result with a constant number of queries; with `first`
///      applied per parent key it reads exactly the rows returned (plain IN + slice over-reads:
///      control); count_nodes == a level-by-level count; the static object bound is never below the
///      real object count; GitHub's connection-only node count reproduces GitHub's documented
///      example; limits reject expensive queries
///
///     ./run api_design/api_check
#include <numeric>

#include "api_design/etag.hpp"
#include "api_design/graphql_n1.hpp"
#include "api_design/idempotency.hpp"
#include "api_design/pagination.hpp"
#include "api_design/schema_evolution.hpp"
#include "api_design/webhooks.hpp"
#include "common/check.hpp"

using namespace api_design;

// ---------------------------------------------------------------- 1. pagination

void add(Anomalies& sum, const Anomalies& a) {
    sum.duplicates += a.duplicates;
    sum.skips += a.skips;
    sum.stable += a.stable;
}

void check_anomalies(Checks& checks) {
    Anomalies keyset, offset, no_tiebreak;
    for (int trial = 0; trial < 60; ++trial) {
        Random rng(trial);
        const i64 n = rng.randrange(200, 500), limit = rng.randrange(1, 30);
        Writes writes;
        writes.inserts = static_cast<int>(rng.randrange(4));
        writes.deletes = static_cast<int>(rng.randrange(4));
        const i64 key_range = rng.choice(std::vector<i64>{0, 0, 50});
        add(keyset, anomaly_rate(Paging::Keyset, n, limit, writes, trial, key_range));
        add(offset, anomaly_rate(Paging::Offset, n, limit, writes, trial, key_range));
        add(no_tiebreak, anomaly_rate(Paging::Keyset, n, limit, {}, trial, 50, false));
    }
    checks.report(
        "keyset pagination: no duplicates, no skipped stable rows under concurrent mutations",
        keyset.duplicates == 0 && keyset.skips == 0,
        f("60 traversals, {:,} stable rows, dup {}, skip {}", keyset.stable, keyset.duplicates, keyset.skips));
    checks.report("negative control: offset pagination duplicates and skips under the same mutations",
                  offset.duplicates > 0 && offset.skips > 0, f("dup {:,}, skip {:,}", offset.duplicates, offset.skips));
    checks.report("negative control: keyset without an id tiebreaker skips rows with equal sort keys",
                  no_tiebreak.skips > 0, f("skip {:,} with no mutations at all", no_tiebreak.skips));

    Anomalies anywhere, top;
    for (int trial = 500; trial < 530; ++trial) {
        Random rng(trial);
        const i64 n = rng.randrange(200, 500), limit = rng.randrange(5, 30);
        const auto with_edits = [&](MoveTo to) {
            return anomaly_rate(Paging::Keyset, n, limit, {.inserts = 1, .deletes = 1, .moves = 2, .move_to = to},
                                trial);
        };
        add(anywhere, with_edits(MoveTo::Anywhere));
        add(top, with_edits(MoveTo::Top));
    }
    checks.report("negative control: keyset over a MUTABLE sort key (edits re-key rows) duplicates and skips",
                  anywhere.duplicates > 0 && anywhere.skips > 0 && top.skips > 0,
                  f("30 traversals, 2 re-keyed rows per page: anywhere dup {:,} skip {:,}; to the top skip {:,}",
                    anywhere.duplicates, anywhere.skips, top.skips));

    Anomalies sync;
    for (int trial = 700; trial < 730; ++trial) {
        Random rng(trial);
        Table t = make_table(rng.randrange(200, 500), rng);
        const std::vector<i64> initial = t.ids();
        Mutator edits(rng, {.deletes = 1, .moves = 1, .move_to = MoveTo::End});
        const std::vector<i64> got = traverse(t, Paging::Keyset, rng.randrange(10, 40), std::ref(edits));
        add(sync, audit(initial, got, edits.deleted));
    }
    checks.report(
        "sync pattern (updated_at ascending, an edit moves the row to the end): no skips; "
        "repeats are re-deliveries the client dedupes by id",
        sync.skips == 0 && sync.duplicates > 0,
        f("30 traversals, {:,} stable rows all delivered, {:,} re-deliveries", sync.stable, sync.duplicates));
}

void check_pages_and_tokens(Checks& checks) {
    bool ok = true;
    for (int seed = 100; seed < 120; ++seed) {
        Random rng(seed);
        const i64 n = rng.randrange(300), key_range = rng.choice(std::vector<i64>{0, 30});
        Table t = make_table(n, rng, key_range);
        const i64 limit = rng.randrange(1, 40);
        ok &= traverse(t, Paging::Offset, limit) == t.ids() && traverse(t, Paging::Keyset, limit) == t.ids();
    }
    checks.report("without mutations both methods return exactly the sorted table", ok, "20 tables");

    const CursorCodec codec("k", 60);
    const Json query = Json::object({{"filter", "x"}});
    ok = true;
    int pages = 0;
    for (int seed = 0; seed < 15; ++seed) {
        Random rng(seed);
        Table t = make_table(rng.randrange(250), rng, 20);
        const i64 size = rng.randrange(1, 50);
        std::vector<i64> got;
        std::string token;
        do {
            const ItemPage page = list_items(t, codec, query, token, size);
            ++pages;
            got.insert(got.end(), page.items.begin(), page.items.end());
            token = page.next_page_token;
            const i64 n = static_cast<i64>(page.items.size());
            ok &= token.empty() ? n <= size : n == size;
        } while (!token.empty());
        ok &= got == t.ids();
    }
    checks.report("list_items: page_size+1 trick ends exactly at the last row, no COUNT(*)", ok, f("{} pages", pages));

    Random rng(1);
    Table t = make_table(100, rng);
    const std::string token = list_items(t, codec, query, "", 10).next_page_token;
    const std::vector<std::string> parts = split(token, ".");
    Json body = Json::parse(from_base64url(parts[0]));
    body["k"][1] = body["k"][1].integer() + 1;
    const std::string forged = to_base64url(body.canonical()) + "." + parts[1];
    const auto rejected = [&](const std::string& bad, const Json& q, i64 now) {
        try {
            list_items(t, codec, q, bad, 10, now);
            return false;
        } catch (const CursorError&) {
            return true;
        }
    };
    const int n = rejected(forged, query, 0) + rejected(token.substr(0, token.size() - 2) + "AA", query, 0) +
                  rejected("garbage", query, 0) + rejected(token, Json::object({{"filter", "y"}}), 0) +
                  rejected(token, query, 61);
    checks.report("page tokens reject forged position, bad tag, garbage, other query, expiry", n == 5,
                  f("{}/5 rejected", n));

    const PageCost cost = rows_read_at_depth(20'000, 20, {0, 1'000, 10'000, 19'000});
    checks.report("cost model: offset reads depth + limit rows, keyset reads limit rows",
                  cost.offset == std::vector<i64>{20, 1'020, 10'020, 19'020} && cost.keyset == std::vector<i64>(4, 20),
                  f("offset {}, keyset {}", cost.offset, cost.keyset));
}

// ---------------------------------------------------------------- 2. idempotency

struct Races {
    int requests = 0, double_charged = 0, extra_charges = 0;
    bool correct = true;  ///< every race: one charge, and every copy got the same 201
};
/// 150 races between 2 to 8 copies of one request.
template <class Store> Races run_races() {
    Races r;
    for (int seed = 0; seed < 150; ++seed) {
        const int n = 2 + seed % 7;
        const Race race =
            run_concurrent_duplicates(n, seed, std::make_unique<Store>(StoreLimits{.lock_timeout = 1'000'000}));
        std::set<std::string> bodies;
        for (const auto& reply : race.replies) {
            r.correct &= reply && reply->status == 201;
            if (reply) bodies.insert(reply->body.canonical());
        }
        r.correct &= race.charges == 1 && bodies.size() == 1 && static_cast<int>(race.replies.size()) == n;
        r.requests += n;
        r.double_charged += race.charges > 1;
        r.extra_charges += std::max(race.charges - 1, 0);
    }
    return r;
}

void check_idempotency(Checks& checks) {
    const Races atomic = run_races<IdempotencyStore>(), broken = run_races<CheckThenActStore>();
    checks.report("N concurrent duplicates -> exactly one charge, identical 201 responses", atomic.correct,
                  f("150 races, {} requests, N = 2..8; {} of 150 races charged more than once, {} extra charges",
                    atomic.requests, atomic.double_charged, atomic.extra_charges));
    checks.report("negative control: check-then-act key store double-charges", broken.double_charged > 0,
                  f("{}/150 races charged more than once", broken.double_charged));

    i64 now = 0;
    PaymentServer server({}, std::make_unique<IdempotencyStore>(StoreLimits{.ttl = 100, .lock_timeout = 10}));
    server.clock = [&] { return now; };
    const auto pay = [&](i64 amount, const char* key) {
        const Request req{"POST", "/v1/payments", Json::object({{"amount", amount}, {"customer", "c"}}), key};
        return server.handle(req).run().status;
    };
    std::vector<int> statuses = {pay(5, "k"), pay(5, "k"), pay(6, "k"), pay(-1, "v"), pay(1, "v")};
    now = 50;
    Record& rec = server.store->records.at("k");  // as if the first request were still running
    rec.state = KeyState::InFlight;
    rec.locked_at = now;
    statuses.push_back(pay(5, "k"));
    now = 200;
    statuses.push_back(pay(5, "k"));
    checks.report(
        "201, replay 201, other body 422, invalid 400 (not stored), fixed retry 201, in-flight 409, "
        "after TTL re-executes",
        statuses == std::vector<int>{201, 201, 422, 400, 201, 409, 201},
        f("statuses {}, charges {}", statuses, server.processor.charges.size()));

    bool exactly_one = true;
    double worst = 0;
    std::string detail;
    for (const double p : {0.1, 0.2, 0.3}) {
        const u64 seed = static_cast<u64>(p * 100);
        const PaymentStats keys = simulate_payments(3'000, p, seed);
        const PaymentStats none = simulate_payments(3'000, p, seed, {.use_keys = false});
        worst = std::max(worst, std::fabs(none.charges_per_payment * (1 - p) - 1));
        exactly_one &= keys.charges_per_payment == 1.0 && keys.double_charged == 0 && keys.answered == 3'000;
        if (p == 0.2)
            detail = f("p=0.2: with keys {:.3f}, without {:.3f} vs 1/(1-p) = {:.3f}", keys.charges_per_payment,
                       none.charges_per_payment, 1 / (1 - p));
    }
    checks.report("lossy network: keys -> exactly 1 charge each; no keys -> 1/(1-p) charges",
                  exactly_one && worst < 0.03, detail + f("; max rel. error {:.1%}", worst));

    const PaymentStats stopped = simulate_payments(2'000, 0.1, 5, {.propagate = false, .crash_rate = 0.05});
    const PaymentStats passed_on = simulate_payments(2'000, 0.1, 5, {.crash_rate = 0.05});
    checks.report("crash after the side effect: key propagated downstream -> no double charge",
                  passed_on.double_charged == 0 && passed_on.answered == 2'000 && passed_on.never_charged == 0,
                  f("double-charged {}, all {:,} answered", passed_on.double_charged, passed_on.answered));
    checks.report("negative control: key not propagated -> the retry after a crash charges again",
                  stopped.double_charged > 0, f("double-charged {} of 2,000", stopped.double_charged));
}

// ---------------------------------------------------------------- 3. webhooks

void check_signatures(Checks& checks) {
    Random rng(7);
    const std::string secret = "whsec_abc";
    const i64 now = 1'700'000'000;
    int accepted = 0, rejected = 0;
    for (int trial = 0; trial < 300; ++trial) {
        std::string payload;
        for (i64 n = rng.randrange(1, 200); n > 0; --n) payload += static_cast<char>(rng.randrange(256));
        const std::string header = sign_header({secret}, now, payload);
        accepted += verify(secret, header, payload, now + rng.randrange(-300, 301)).ok;
        std::string tampered = payload;
        const i64 at = rng.randrange(static_cast<i64>(payload.size()));
        tampered[at] = static_cast<char>(tampered[at] ^ static_cast<char>(1 + rng.randrange(255)));
        const std::string moved = replace_all(header, f("t={}", now), f("t={}", now + 1));
        rejected += !verify(secret, header, tampered, now).ok;
        rejected += !verify(secret, moved, payload, now).ok;
        rejected += !verify("whsec_other", header, payload, now).ok;
    }
    checks.report("valid signatures accepted; tampered body, moved timestamp, wrong secret rejected",
                  accepted == 300 && rejected == 900, f("{}/300 accepted, {}/900 rejected", accepted, rejected));

    const std::string payload = R"({"id":"evt_1"})", header = sign_header({secret}, now, payload);
    std::vector<bool> edges;
    for (const i64 d : {-300, 300, -301, 301, 86'400}) edges.push_back(verify(secret, header, payload, now + d).ok);
    checks.report("timestamp tolerance: |now - t| <= 300 s accepted, 301 s and replays a day later rejected",
                  edges == std::vector<bool>{true, true, false, false, false}, f("{}", edges));

    const std::string both = sign_header({"whsec_old", "whsec_new"}, now, payload);
    checks.report("secret rotation: one header with two v1 signatures verifies under either secret",
                  verify("whsec_old", both, payload, now).ok && verify("whsec_new", both, payload, now).ok);

    const std::string target = signature(secret, now, payload);
    const Forgery leaky = timing_attack(leaky_equals, target), constant = timing_attack(constant_time_equals, target);
    std::set<int> times;
    for (int i = 0; i < 200; ++i) times.insert(constant_time_equals(hex(rng.randbytes(32)), target).steps);
    checks.report("negative control: early-exit compare leaks; signature forged by timing alone",
                  leaky.signature == target, f("{:,} queries instead of 16^64", leaky.queries));
    checks.report("constant-time compare: same time for every guess, forgery fails",
                  constant.signature != target && times.size() == 1, f("{} distinct timing(s)", times.size()));
}

void check_delivery(Checks& checks) {
    const std::vector<double> exact = retry_delays(15);
    Random rng(1);
    const std::vector<double> full = retry_delays(15, {}, Jitter::Full, rng),
                              equal = retry_delays(15, {}, Jitter::Equal, rng);
    bool ok = true;
    for (int i = 0; i < 15; ++i) {
        const double d = std::min(6 * 3600.0, 60.0 * (1 << i));
        ok &= exact[i] == d && 0 <= full[i] && full[i] <= d && d / 2 <= equal[i] && equal[i] <= d;
    }
    checks.report("retry schedule = min(cap, base * 2^i); jitter stays inside its bounds", ok,
                  f("{} attempts fit in 3 days", attempts_within(3 * 86'400)));

    const Storm none = simulate_storm(5'000, 1800, 50, Jitter::None, 1),
                jittered = simulate_storm(5'000, 1800, 50, Jitter::Equal, 1);
    checks.report("negative control: without jitter 5,000 synchronized retries never fit 50 req/s",
                  none.delivered < 5'000 && none.peak_after_recovery == 5'000,
                  f("delivered {:,} / 5,000, peak {:,} req/s", none.delivered, none.peak_after_recovery));
    checks.report("with jitter every event is delivered, peak after recovery below capacity",
                  jittered.delivered == 5'000 && jittered.peak_after_recovery <= 50,
                  f("all delivered after {:.0f} min, peak {} req/s", jittered.all_delivered_s / 60,
                    jittered.peak_after_recovery));

    bool safe_ok = true;
    int naive_wrong = 0;
    const std::vector<Event> events = make_events(15, 8);
    const States want = latest_state(events);
    const int sent = static_cast<int>(events.size());
    for (int seed = 0; seed < 40; ++seed) {
        Random network(seed);
        SafeReceiver safe;
        NaiveReceiver naive;
        for (const Event& e : deliver(events, network, 0.15, 0.1)) safe.handle(e), naive.handle(e);
        safe_ok &= safe.state == want && safe.emails == sent;
        naive_wrong += !(naive.state == want) || naive.emails != sent;
    }
    checks.report("receiver with event-id dedupe + version check converges, one effect per event", safe_ok,
                  "40 reordered at-least-once streams");
    checks.report("negative control: last-arrival-wins receiver ends stale or double-acts", naive_wrong > 0,
                  f("{}/40 streams wrong", naive_wrong));
}

// ---------------------------------------------------------------- 4. ETags

void check_etags(Checks& checks) {
    bool ok = true;
    i64 conflicts = 0, lost = 0;
    for (int seed = 0; seed < 30; ++seed) {
        const int clients = 2 + seed % 7;
        const EditRun r = simulate_edits(clients, 15, true, seed);
        ok &= r.lost == 0 && r.log_ok;
        conflicts += r.conflicts;
        lost += simulate_edits(clients, 15, false, seed).lost;
    }
    checks.report("If-Match: no lost updates under random interleavings (412 + retry)", ok,
                  f("30 runs, 2..8 clients, {:,} 412s retried", conflicts));
    checks.report("negative control: blind PUT loses updates", lost > 0, f("{:,} increments lost", lost));

    DocumentStore s(true);
    const auto version = [](int a) { return Json::object({{"a", a}}); };
    const std::string first = s.create("d", version(1)).etag;
    std::vector<int> codes = {s.put("d", version(2)).status, s.put("d", version(2), first).status,
                              s.put("d", version(3), first).status};
    const std::string second = s.get("d").etag;
    codes.push_back(s.get("d", second).status);
    codes.push_back(s.get("d", first).status);
    codes.push_back(s.put("d", version(4), "*").status);
    s.put("d", version(2), s.get("d").etag);  // back to the content that had the etag `second`
    checks.report(
        "428 without If-Match, 200, 412 stale, 304 / 200 on If-None-Match, * matches; A->B->A gets a new ETag",
        codes == std::vector<int>{428, 200, 412, 304, 200, 200} && s.get("d").etag != second, f("{}", codes));
}

// ---------------------------------------------------------------- 5. schema evolution

bool varint_round_trips(u64 v) {
    const std::string bytes = encode_varint(v);
    Reader in(bytes);
    return in.varint() == v && in.done();
}

void check_codec(Checks& checks, Random& rng) {
    std::vector<u64> values = {0, 1, 127, 128, 255, 300, 16'383, 16'384, u64{1} << 32, UINT64_MAX};
    for (int i = 0; i < 2'000; ++i) values.push_back(rng.getrandbits(static_cast<int>(rng.randrange(1, 64))));
    bool ok = std::all_of(values.begin(), values.end(), varint_round_trips);
    ok &= encode_varint(300) == "\xac\x02" && encode_varint(UINT64_MAX).size() == 10;
    std::vector<i64> signed_values;
    for (int i = 0; i < 2'000; ++i) {  // uniform on [-2^62, 2^62)
        u64 u = rng.getrandbits(64);
        while (u >> 63) u = rng.getrandbits(64);
        signed_values.push_back(static_cast<i64>(u) - (i64{1} << 62));
    }
    signed_values.insert(signed_values.end(), {0, -1, 1});
    ok &= std::all_of(signed_values.begin(), signed_values.end(), [](i64 v) { return unzigzag(zigzag(v)) == v; });
    u64 expected = 0;
    for (const i64 v : {0, -1, 1, -2, 2}) ok &= zigzag(v) == expected++;
    checks.report("varint and zigzag round-trip; 300 -> ac 02; 2^64-1 takes 10 bytes", ok,
                  f("{:,} values", values.size() + signed_values.size()));

    ok = true;
    int n = 0;
    for (const Schema& schema : {V1, V2, V3})
        for (int i = 0; i < 400; ++i, ++n) {
            const Message m = random_message(schema, rng);
            const Decoded got = decode(schema, encode(schema, m));
            ok &= got.message == m && got.unknown.empty();
        }
    checks.report("decode(encode(m)) == m for random messages (unicode, big ints, repeated)", ok,
                  f("{:,} messages", n));
}

void check_schema_changes(Checks& checks, Random& rng) {
    int readable = 0;
    for (const Schema& writer : {V1, V2, V3})
        for (const Schema& reader : {V1, V2, V3})
            readable += compatibility(writer, reader, Encoding::Tlv, 150) == Compat::Ok;
    checks.report("old reader/new writer and new reader/old writer: all 9 version pairs decode correctly",
                  readable == 9, f("{}/9 ok", readable));

    Message m = random_message(V2, rng);
    const Json tags = Json::array({"x", "y"});
    m["display_name"] = "D";
    m["karma"] = -5;
    m["tags"] = tags;
    Decoded seen = decode(V1, encode(V2, m));
    seen.message["name"] = "edited";
    const Message kept = decode(V2, encode(V1, seen.message, seen.unknown)).message;
    const Message dropped = decode(V2, encode(V1, seen.message)).message;
    checks.report(
        "unknown fields survive a v1 middleman that edits and re-encodes (dropped if not preserved)",
        kept["tags"] == tags && kept["karma"] == Json(-5) && kept["name"] == Json("edited") && dropped["tags"].empty(),
        f("{} unknown bytes carried", seen.unknown.size()));

    const Compat reuse[] = {compatibility(V1, V3_REUSED, Encoding::Tlv), compatibility(V3_REUSED, V2, Encoding::Tlv)};
    checks.report("negative control: reusing deleted field #3 silently corrupts (no decode error)",
                  reuse[0] == Compat::Corrupt && reuse[1] == Compat::Corrupt,
                  f("v1->v3' {}, v3'->v2 {}", name(reuse[0]), name(reuse[1])));
    const Compat positional[] = {compatibility(V2, V3, Encoding::Positional),
                                 compatibility(V1, V2, Encoding::Positional)};
    checks.report("negative control: positional encoding corrupts on removal, fails on addition",
                  positional[0] == Compat::Corrupt && positional[1] == Compat::Error,
                  f("v2->v3 {}, v1->v2 {}", name(positional[0]), name(positional[1])));
}

void check_registry(Checks& checks, Random& rng) {
    const std::vector<Schema> chain = {V1, V1_NO_EMAIL, V1_PHONE_3};
    const std::vector<Schema> latest_only = register_all("BACKWARD", chain),
                              transitive = register_all("BACKWARD_TRANSITIVE", chain);
    const Compat replay = compatibility(V1, V1_PHONE_3, Encoding::Tlv);
    checks.report(
        "schema registry: BACKWARD (latest only) admits drop-email-then-reuse-#3 and old data then decodes corrupt; "
        "BACKWARD_TRANSITIVE rejects the reuse",
        latest_only.size() == 3 && replay == Compat::Corrupt && transitive == std::vector<Schema>{V1, V1_NO_EMAIL},
        f("BACKWARD registers {}/3, BACKWARD_TRANSITIVE {}/3; v1 data read with v1c: {}", latest_only.size(),
          transitive.size(), name(replay)));

    bool ok = true;
    int pairs = 0;
    for (int round = 0; round < 8; ++round) {
        std::vector<Schema> order = {V1, V2, V3, V3_REUSED, V1_NO_EMAIL, V1_PHONE_3};
        rng.shuffle(order);
        const std::vector<Schema> history = register_all("FULL_TRANSITIVE", order);
        for (const Schema& writer : history)
            for (const Schema& reader : history)
                ok &= compatibility(writer, reader, Encoding::Tlv, 100, 7) == Compat::Ok, ++pairs;
    }
    checks.report(
        "registry invariant: every FULL_TRANSITIVE history is pairwise compatible both ways", ok,
        f("8 random registration orders of 6 schemas, {} writer x reader pairs re-tested with fresh messages", pairs));
}

// ---------------------------------------------------------------- 6. GraphQL

void check_executors(Checks& checks) {
    bool same = true, n_plus_1 = true, bound_ok = true, count_ok = true, exact_rows = true;
    i64 rows_plain = 0, rows_limited = 0, rows_needed = 0;
    int over_read = 0;
    const int trials = 12;
    for (int seed = 0; seed < trials; ++seed) {
        Random rng(seed);
        const i64 users = rng.randrange(1, 30), posts = rng.randrange(1, 8), comments = rng.randrange(1, 6);
        const Selection q = page_query(users, posts, comments);
        DB a(seed, 200), b(seed, 200), c(seed, 200);
        const Json naive = execute_naive(a, q), batched = execute_batched(b, q), limited = execute_batched(c, q, true);
        same &= naive == batched && b.queries == 4;

        const std::array<i64, 4> levels = count_direct(naive);  // users, posts, comments, authors
        n_plus_1 &= a.queries == 1 + levels[0] + levels[1] + levels[2];
        count_ok &= count_nodes(naive) == std::accumulate(levels.begin(), levels.end(), i64{0});
        bound_ok &= count_nodes(naive) <= max_objects(q);

        std::set<std::string> authors;  // each distinct author has to be read once
        for (const Json& user : naive["users"].items())
            for (const Json& post : user["posts"].items())
                for (const Json& comment : post["comments"].items())
                    if (!comment["author"].is_null()) authors.insert(comment["author"]["name"].str());
        const i64 needed = levels[0] + levels[1] + levels[2] + static_cast<i64>(authors.size());
        exact_rows &= limited == naive && c.queries == 4 && c.rows == needed;
        rows_plain += b.rows, rows_limited += c.rows, rows_needed += needed;
        over_read += b.rows > needed;
    }
    checks.report("DataLoader result == naive result, always 4 queries (one per level)", same,
                  f("{} random queries", trials));
    checks.report("naive executor issues 1 + users + posts + comments queries (the N+1)", n_plus_1);
    checks.report(
        "per-key limit (ROW_NUMBER() OVER (PARTITION BY fk) <= first) reads exactly the rows returned; "
        "plain `IN (...)` + slice in memory over-reads (control)",
        exact_rows && over_read > 0 && rows_plain > rows_limited,
        f("{} random queries: rows read {:,} with the per-key limit = {:,} needed, {:,} without ({} of {} over-read)",
          trials, rows_limited, rows_needed, rows_plain, over_read, trials));
    DB db;
    const Json result = execute_batched(db, QUERY);
    const std::array<i64, 4> n = count_direct(result);
    const i64 sum = n[0] + n[1] + n[2] + n[3];
    checks.report("count_nodes == users + posts + comments + authors counted level by level",
                  count_ok && count_nodes(result) == sum,
                  f("{} random queries; README query: {} + {} + {} + {} = {}, count_nodes {}", trials, n[0], n[1], n[2],
                    n[3], sum, count_nodes(result)));
    checks.report("static object bound (max_objects) >= actual objects returned", bound_ok);
}

void check_cost_limits(Checks& checks) {
    const i64 example = max_nodes({"users", 50, {{"posts", 10, {{"title"}}}}});
    const Selection big = page_query(100, 100, 100);
    checks.report(
        "max_nodes counts connections only, as GitHub documents it", example == 550 && max_objects(big) == 2'010'100,
        f("users(50){{posts(10)}} = {} (GitHub's example: 50 + 50 x 10 = 550); "
          "users(100){{posts(100){{comments(100){{author}}}}}}: 1,010,100 connection nodes, {:,} objects incl. authors",
          example, max_objects(big)));
    int rejected = 0;
    for (const Selection& q : {big, page_query(101, 1, 1), Selection{"users", 2, {{"posts", {}, {{"title"}}}}}}) {
        try {
            max_nodes(q);
        } catch (const QueryTooExpensive&) {
            ++rejected;
        }
    }
    checks.report("cost limits reject > 500,000 nodes, first > 100, missing first", rejected == 3,
                  f("{}/3 rejected", rejected));
}

int main() {
    Checks checks("API design");
    checks.section("1. Pagination");
    check_anomalies(checks);
    check_pages_and_tokens(checks);
    checks.section("2. Idempotency keys");
    check_idempotency(checks);
    checks.section("3. Webhooks");
    check_signatures(checks);
    check_delivery(checks);
    checks.section("4. ETags and conditional requests");
    check_etags(checks);
    checks.section("5. Schema evolution (protobuf-style TLV)");
    Random rng(3);
    check_codec(checks, rng);
    check_schema_changes(checks, rng);
    check_registry(checks, rng);
    checks.section("6. GraphQL N+1, DataLoader and cost limits");
    check_executors(checks);
    check_cost_limits(checks);
    return checks.finish();
}
