/// Correctness checks for everything in security/: each mechanism against a brute-force reference, a
/// closed form or an invariant, over seeded random trials, and each section with a deliberately broken
/// variant (a negative control) that must FAIL the same test.
///
///   1. passwords: verify accepts the right password and rejects near misses; salts make equal
///      passwords hash differently (unsalted SHA-1 does not); salting multiplies the attacker's work by
///      the number of users; wrapping old hashes + rehash at login upgrade every row
///   2. tokens: tampered / expired / not-yet-valid / wrong-aud / wrong-iss / unknown-kid tokens
///      rejected; a retired kid accepted only during its grace window; alg=none and HS/RS key confusion
///      forge tokens against the naive verifier only; a leaky compare leaks the MAC; refresh-token
///      reuse revokes the family; replay guard; revocation exposure = ttl / 2
///   3. Zanzibar: Check == brute-force least fixpoint on random tuple sets (cycles included), Expand ==
///      the same sets, the cache and the Leopard index never change an answer, snapshot reads, and
///      zookies prevent the new-enemy problem that stale snapshots cause
///   4. envelope encryption: round trip, every bit flip detected, negative controls without a MAC and
///      with a reused nonce, root rotation re-wraps keys only, crypto-shredding is final
///   5. audit log: the hash chain detects edits, but not truncation without an anchored head; Merkle
///      roots, inclusion and consistency proofs for every (m, n); the domain-separation attack
///   6. abuse: k-anonymity lookups == brute force and reveal only prefixes; which defence layer stops
///      credential stuffing (and which one does nothing)
///   7. tenant isolation: scoped queries == brute force; filters built from strings leak; RLS holds
///   8. federation: legitimate SSO logins map to (tenant, issuer, subject); signature wrapping,
///      tampering, wrong audience or recipient, expiry, replay and another tenant's IdP rejected; a
///      response posted from another browser session (login CSRF) is rejected, and junk that names a
///      pending request ID cannot use it up; a naive ACS falls for wrapping, email linking and login
///      CSRF (negative controls); SCIM ends access within the push delay, JIT leaves orphans with live
///      access (negative control)
///   9. degraded security plane: stale-if-error survives a JWKS outage, fail-open accepts forgeries
///      (negative control); revocation honoured at most TTL (+ stale while down); key rollover fails
///      exactly when the publish lead or the removal delay is too short; DEK cache == the request log;
///      CA-outage expiry == the closed form
///
/// PBKDF2 runs with 1,000 iterations here instead of 600,000: the check proves the LOGIC (formats,
/// salts, upgrades), which does not depend on the work factor, and must finish in seconds.
///
///     ./run security/security_check
#include <cmath>
#include <set>

#include "common/check.hpp"
#include "common/stats.hpp"
#include "security/abuse.hpp"
#include "security/audit_log.hpp"
#include "security/degraded.hpp"
#include "security/envelope.hpp"
#include "security/federation.hpp"
#include "security/passwords.hpp"
#include "security/rls.hpp"
#include "security/tokens.hpp"
#include "security/zanzibar.hpp"

using namespace security;

std::string random_bytes(Random& rng, i64 n) {
    std::string out;
    for (i64 i = 0; i < n; ++i) out += static_cast<char>(rng.getrandbits(8));
    return out;
}

// ---------------------------------------------------------------- 1. passwords

void check_passwords(Checks& checks) {
    checks.section("1. Password storage");
    Random rng(1);
    const std::u32string alphabet = U"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!@#é漢";
    int accepted = 0, rejected = 0, tried = 0, same_as_library = 0;
    for (int i = 0; i < 40; ++i) {
        std::u32string p;
        for (i64 left = rng.randrange(1, 20); left > 0; --left) p += rng.choice(alphabet);
        const std::string password = utf8_encode(p), encoded = hash_password(password, 1000, random_bytes(rng, 16));
        accepted += verify_password(password, encoded);
        const StoredHash stored = parse_hash(encoded);
        same_as_library += stored.hash == pbkdf2(sha256, password, stored.salt, 1000, 32);  // written without shortcuts
        const std::u32string shorter = p.substr(0, p.size() - 1);
        for (const std::u32string& wrong : {p + U'x', shorter, shorter + static_cast<char32_t>(p.back() ^ 1)}) {
            ++tried;
            rejected += !verify_password(utf8_encode(wrong), encoded);
        }
    }
    checks.report("verify accepts the password and rejects near misses",
                  accepted == 40 && rejected == tried && same_as_library == 40,
                  f("40/40 accepted, {}/{} rejected", rejected, tried));

    std::set<std::string> salted, legacy;
    for (int i = 0; i < 200; ++i) salted.insert(hash_password("hunter2", 1000)), legacy.insert(legacy_sha1("hunter2"));
    checks.report("random salts: 200 hashes of one password are all different", salted.size() == 200,
                  f("{} distinct", salted.size()));
    checks.report("negative control: unsalted SHA-1 gives 200 identical hashes", legacy.size() == 1,
                  f("{} distinct: one lookup cracks every user", legacy.size()));

    const std::size_t users = 120;
    std::vector<std::string> words;
    for (int i = 0; i < 150; ++i) words.push_back(f("w{}", i));
    Dict<std::string, std::string> unsalted_rows, salted_rows;
    i64 expected_work = 0;
    for (std::size_t i = 0; i < users; ++i) {
        const auto rank = static_cast<std::size_t>(rng.randrange(150));
        unsalted_rows[f("u{}", i)] = legacy_sha1(words[rank]);
        salted_rows[f("u{}", i)] = hash_password(words[rank], 1, std::string(16, static_cast<char>(i)));
        expected_work += static_cast<i64>(rank) + 1;  // the attacker stops at the right word
    }
    const CrackResult a = crack(unsalted_rows, words), b = crack(salted_rows, words);
    checks.report("salting turns one pass over the wordlist into one pass PER USER",
                  a.cracked.size() == users && b.cracked.size() == users && a.work == 150 && b.work == expected_work,
                  f("unsalted {} hashes, salted {:,} = sum of ranks + 1 (~users x words/2)", a.work, b.work));

    UserStore store(2000, [&](std::size_t n) { return random_bytes(rng, static_cast<i64>(n)); });
    for (int i = 0; i < 30; ++i) {
        store.rows[f("old{}", i)] = legacy_sha1(f("pw{}", i));
        store.rows[f("weak{}", i)] = hash_password(f("pw{}", i), 500, std::string(16, static_cast<char>(i)));
    }
    const int wrapped = store.wrap_all_legacy();
    bool no_sha1 = true, all_current = true;
    for (const auto& [user, encoded] : store.rows) no_sha1 &= !encoded.starts_with("sha1$");
    int logins = 0, wrong_logins = 0;
    for (int i = 0; i < 30; ++i)
        logins += store.login(f("old{}", i), f("pw{}", i)) && store.login(f("weak{}", i), f("pw{}", i));
    for (int i = 0; i < 30; ++i) wrong_logins += store.login(f("weak{}", i), "nope");
    for (const auto& [user, encoded] : store.rows) all_current &= !needs_rehash(encoded, 2000);
    checks.report("upgrade path: wrap legacy offline, rehash on login, wrong password changes nothing",
                  wrapped == 30 && no_sha1 && logins == 30 && wrong_logins == 0 && all_current,
                  f("{} legacy rows wrapped, {} rehashed on login, all at 2,000", wrapped, store.upgrades));

    const double rate = attacker_guesses_per_s(600'000), years = years_to_crack(8 * std::log2(95), rate);
    checks.report("attacker model: PBKDF2 600k divides GPU guesses by 1.2M",
                  std::fabs(attacker_guesses_per_s(0) / rate - 1.2e6) < 1 && years > 1e4,
                  f("{:,.0f} guesses/s per GPU; 8 random printable chars: {:,.0f} years", rate, years));
}

// ---------------------------------------------------------------- 2. tokens

void check_verifier(Checks& checks, Random& rng) {
    const double now = 1'700'000'000.0;
    const ToyRSA rsa = ToyRSA::generate(1024, 11);
    KeyRing ring(Key::hs256("h1", "h1-secret-key-material-32-bytes!"));
    ring.keys["r1"] = Key::rs256("r1", rsa);
    int good = 0, rejected = 0, tried = 0;
    for (int i = 0; i < 60; ++i) {
        const double ttl = rng.choice(std::vector<int>{60, 900, 3600});
        const Json claims = access_claims(f("user{}", i), "billing", now, ttl);
        const std::string token = issue(ring, claims, rng.choice(std::vector<std::string>{"h1", "r1"}));
        good += verify(token, ring, now + 30, "billing").ok;
        const std::vector<std::string> part = split(token, ".");
        Json admin = claims;
        admin["sub"] = "admin";
        const std::string& s = part[2];
        const std::string other_header =
            b64url(Json::object({{"alg", "HS256"}, {"kid", "h1"}, {"typ", "x"}}).canonical());
        for (const std::string& bad :
             {part[0] + "." + b64url(admin.canonical()) + "." + s,
              part[0] + "." + part[1] + "." + s.substr(0, s.size() - 2) + (s.ends_with("AA") ? "BB" : "AA"),
              other_header + "." + part[1] + "." + s}) {
            ++tried;
            rejected += !verify(bad, ring, now + 30, "billing").ok;
        }
    }
    checks.report("valid HS256/RS256 tokens verify; tampered header/payload/signature rejected",
                  good == 60 && rejected == tried, f("60/60 valid, {}/{} tampered rejected", rejected, tried));

    const std::string token = issue(ring, access_claims("alice", "billing", now, 900), "h1");
    const std::string unknown_kid =
        signing_input("HS256", "zz", access_claims("alice", "billing", now, 900)) + "." + split(token, ".")[2];
    const std::vector<std::pair<std::string, Verdict>> cases = {
        {"expired", verify(token, ring, now + 900 + 31, "billing")},
        {"not yet valid", verify(token, ring, now - 31, "billing")},
        {"wrong audience", verify(token, ring, now, "admin")},
        {"wrong issuer", verify(token, ring, now, "billing", "https://evil")},
        {"unknown or retired kid", verify(unknown_kid, ring, now, "billing")},
    };
    bool all_rejected = true;
    std::vector<std::string> reasons;
    for (const auto& [expected, verdict] : cases) {
        all_rejected &= !verdict.ok && verdict.reason == expected;
        reasons.push_back(verdict.reason);
    }
    checks.report("expired / nbf / aud / iss / unknown kid each rejected (30 s leeway honoured)",
                  all_rejected && verify(token, ring, now + 900 + 29, "billing").ok, join(reasons, ", "));

    ring.rotate(Key::hs256("h2", "h2-secret-key-material-32-bytes!"), now, 3600);
    const std::string new_token = issue(ring, access_claims("alice", "billing", now));
    checks.report("rotation: old kid accepted during the grace window only; new tokens use new kid",
                  verify(token, ring, now + 600, "billing").ok && !verify(token, ring, now + 3601, "billing").ok &&
                      Json::parse(unb64url(split(new_token, ".")[0]))["kid"] == Json("h2"),
                  "accepted at +10 min, rejected at +60 min");

    const Json evil = access_claims("mallory", "billing", now, 900, "admin");
    const std::string none = forge_alg_none(evil, "r1"), confused = forge_key_confusion(rsa.public_pem(), evil, "r1");
    checks.report(
        "negative control: alg=none and HS256-with-the-RSA-public-key forge admin tokens against the naive verifier",
        naive_verify(none, ring, now).ok && naive_verify(confused, ring, now).ok, "both accepted");
    const Verdict v1 = verify(none, ring, now, "billing"), v2 = verify(confused, ring, now, "billing");
    const std::set<std::string> why = {v1.reason, v2.reason};
    checks.report("pinned algorithm per kid rejects both forgeries", !v1.ok && !v2.ok,
                  join({why.begin(), why.end()}, ", "));
    const std::string other = issue(ring, access_claims("bob", "billing", now));
    checks.report("negative control: naive verifier accepts a 'billing' token at the 'admin' service",
                  naive_verify(other, ring, now).ok && !verify(other, ring, now, "admin").ok,
                  "no aud check = any token for any service");

    const std::string secret_mac = random_bytes(rng, 32);
    const Recovered leaked =
        recover_mac_by_timing([&](const std::string& c) { return leaky_compare(c, secret_mac).steps; });
    const Recovered blind =
        recover_mac_by_timing([&](const std::string& c) { return constant_compare(c, secret_mac).steps; });
    checks.report("negative control: early-exit compare leaks a 32-byte MAC; constant time does not",
                  leaked.mac == secret_mac && blind.mac != secret_mac,
                  f("recovered in {:,} queries instead of 2^256; constant-time guess wrong", leaked.queries));
}

void check_refresh_tokens(Checks& checks) {
    const double now = 1'700'000'000.0;
    // Use t0, replay t0, then try its successor.
    const auto replay = [&](const RefreshPolicy& policy) {
        RefreshTokenService service(policy, 3);
        const std::string t0 = service.login("alice", now);
        const auto [first, t1] = service.refresh(t0, now + 900);
        const Refresh reuse = service.refresh(t0, now + 901).status;
        return std::vector<Refresh>{first, reuse, service.refresh(t1, now + 902).status};
    };
    checks.report(
        "refresh rotation: reusing an old token revokes the whole family",
        replay(ROTATE_AND_DETECT) == std::vector<Refresh>{Refresh::ok, Refresh::reuse_detected, Refresh::revoked},
        "the thief's AND the victim's newest token die together");

    std::vector<double> mean;
    double worst = 0;
    for (const RefreshPolicy& policy : {STATIC, ROTATE, ROTATE_AND_DETECT}) {
        std::vector<double> hours;
        for (int seed = 0; seed < 200; ++seed) hours.push_back(theft_simulation(policy, seed));
        mean.push_back(average(hours));
        worst = *std::max_element(hours.begin(), hours.end());
    }
    checks.report(
        "negative control: without reuse detection the newer token in the chain survives",
        replay(ROTATE) == std::vector<Refresh>{Refresh::ok, Refresh::used, Refresh::ok} && mean[1] > 100 && mean[2] < 1,
        f("stolen token, 7 days: static {:.0f} h, rotate {:.0f} h, rotate+reuse {:.1f} h (max {:.1f})", mean[0],
          mean[1], mean[2], worst));
}

void check_replay_guard(Checks& checks, Random& rng) {
    ReplayGuard guard(300);
    std::vector<std::pair<std::string, double>> sent;  // (nonce, timestamp) of the fresh requests
    double t = 0;
    int accepted = 0, fresh = 0, wrong = 0;
    for (int i = 0; i < 3000; ++i) {
        t += rng.expovariate(2.0);  // 2 requests per second
        const double kind = rng.random();
        std::string nonce = f("n{}", i);
        double ts;
        bool expected = false;
        if (kind < 0.1 && !sent.empty()) {
            std::tie(nonce, ts) = rng.choice(sent);  // a replay
        } else if (kind < 0.15) {
            ts = t - rng.choice(std::vector<int>{301, 1000, -400});  // too old, or from the future
        } else {
            ts = t - rng.uniform(0, 5);
            expected = true;
            sent.emplace_back(nonce, ts);
        }
        const bool ok = guard.accept(nonce, ts, t).ok;
        wrong += ok != expected, accepted += ok, fresh += expected;
    }
    const double bound = 2 * 2 * 300;  // rate x 2 x window; 1.5 leaves room for bursts
    checks.report("replay guard: every replay and stale timestamp rejected, memory bounded",
                  wrong == 0 && static_cast<double>(guard.peak) <= 1.5 * bound,
                  f("{}/{} fresh accepted, peak {} nonces kept (rate x 2 x window ~ {:.0f})", accepted, fresh,
                    guard.peak, bound));
}

void check_tokens(Checks& checks) {
    checks.section("2. Tokens");
    Random rng(2);
    check_verifier(checks, rng);
    check_refresh_tokens(checks);
    check_replay_guard(checks, rng);
    const double ttl = 900;
    std::vector<double> revocations;
    for (int i = 0; i < 20000; ++i) revocations.push_back(rng.uniform(0, 1e6));
    const double simulated = revocation_exposure(ttl, revocations);
    checks.report("revocation exposure of a self-contained token = ttl / 2",
                  std::fabs(simulated / (ttl / 2) - 1) < 0.03, f("simulated {:.0f} s vs {:.0f} s", simulated, ttl / 2));
}

// ---------------------------------------------------------------- 3. Zanzibar

void check_zanzibar(Checks& checks) {
    checks.section("3. Zanzibar");
    int compared = 0, mismatches = 0, expand_wrong = 0, cache_wrong = 0, cache_hits = 0, leopard_wrong = 0,
        leopard_asked = 0, snapshot_wrong = 0;
    for (int seed = 0; seed < 80; ++seed) {
        const RandomWorld world = random_world(seed);
        const TupleStore& store = world.store;
        Zanzibar plain(DOCS_CONFIG, store), cached(DOCS_CONFIG, store, true);
        const LeopardIndex leopard(store, store.version());
        for (const auto& [target, members] : brute_force(DOCS_CONFIG, store, store.version())) {
            const auto& [object, relation] = target;
            for (const std::string& user : world.users) {
                const bool expected = members.count(user) != 0;
                ++compared;
                mismatches += plain.check(object, relation, user) != expected;
                for (int twice = 0; twice < 2; ++twice) cache_wrong += cached.check(object, relation, user) != expected;
                if (relation == "member") ++leopard_asked, leopard_wrong += leopard.is_member(user, object) != expected;
            }
            if (relation == "viewer" || relation == "member")
                expand_wrong += plain.expand_users(object, relation) != members;
        }
        cache_hits += cached.cache_hits;
        const int old = std::max(1, store.version() / 2);
        for (const auto& [target, members] : brute_force(DOCS_CONFIG, store, old))
            for (int i = 0; i < 3; ++i)
                snapshot_wrong += plain.check(target.first, target.second, world.users[i], old) !=
                                  (members.count(world.users[i]) != 0);
    }
    checks.report("Check == brute-force least fixpoint (80 random worlds, cycles allowed)", mismatches == 0,
                  mismatches == 0 ? f("{:,} (object, relation, user) triples, 0 mismatches", compared)
                                  : f("{} mismatches", mismatches));
    checks.report("Expand (userset trees, flattened) == brute force", expand_wrong == 0,
                  "viewer and member sets identical");
    checks.report("cached Check returns the same answers (tainted cycle results never cached)",
                  cache_wrong == 0 && cache_hits > 0, f("{:,} cache hits, {} wrong", cache_hits, cache_wrong));
    checks.report("Leopard index (MEMBER2GROUP x GROUP2GROUP) == Check for group#member", leopard_wrong == 0,
                  f("{:,} membership questions, one set intersection each", leopard_asked));
    checks.report("snapshot reads: Check at an old version == brute force at that version", snapshot_wrong == 0,
                  "MVCC tuple store");

    Config config = DOCS_CONFIG;
    config["doc"]["banned"] = This();
    config["doc"]["reader"] = Exclusion(Computed("viewer"), Computed("banned"));
    TupleStore store;
    store.write(
        {"doc:x#viewer@group:g#member", "group:g#member@user:a", "group:g#member@user:b", "doc:x#banned@user:b"});
    Zanzibar z(config, store);
    checks.report("exclusion rewrite: viewer but not banned",
                  z.check("doc:x", "reader", "user:a") && !z.check("doc:x", "reader", "user:b"),
                  "a allowed, b (banned) denied");

    const NewEnemyResult stale = new_enemy_simulation(1000, 200, false, 5),
                         safe = new_enemy_simulation(1000, 200, true, 5);
    checks.report("negative control: stale snapshots show new content to a removed user",
                  stale.violation_rate > 0.3 && std::fabs(stale.violation_rate - new_enemy_formula(200)) < 0.05,
                  f("{:.1f}% of reads (replica lag mean 200 ms)", 100 * stale.violation_rate));
    checks.report(
        "zookies: snapshot >= the content's zookie, zero new-enemy violations", safe.violation_rate == 0,
        f("0 violations; {:.1f}% of checks waited, +{:.0f} ms mean", 100 * safe.waited_rate, safe.mean_extra_ms));
}

// ---------------------------------------------------------------- 4. envelope encryption

/// Does opening this blob throw InvalidTag?
bool rejects(const std::string& key, const std::string& nonce, const std::string& sealed, const std::string& aad) {
    try {
        open_(key, nonce, sealed, aad);
        return false;
    } catch (const InvalidTag&) {
        return true;
    }
}

void check_aead(Checks& checks, Random& rng) {
    const ByteSource bytes = seeded_bytes(40);
    int ok = 0;
    for (int i = 0; i < 200; ++i) {
        const std::string key = bytes(32), nonce = bytes(16),
                          message = bytes(static_cast<std::size_t>(rng.randrange(0, 300))), aad = f("obj/{}", i);
        ok += open_(key, nonce, seal(key, nonce, message, aad), aad) == message;
    }
    checks.report("open(seal(x)) == x for 200 random messages (0-300 bytes)", ok == 200);

    const std::string key = bytes(32), nonce = bytes(16), message = "amount=100;to=alice;memo=rent!!!!!!!!!!",
                      aad = "p/1";
    const std::string sealed = seal(key, nonce, message, aad);
    int detected = 0, flips = 0;
    for (const std::string& target : {sealed, seal(key, nonce, "ok", aad)})
        for (std::size_t bit = 0; bit < 8 * target.size(); ++bit) {
            std::string bad = target;
            bad[bit / 8] = static_cast<char>(bad[bit / 8] ^ (1 << (bit % 8)));
            ++flips;
            detected += rejects(key, nonce, bad, aad);
        }
    const int others = rejects(bytes(32), nonce, sealed, aad) + rejects(key, bytes(16), sealed, aad) +
                       rejects(key, nonce, sealed, "p/2");
    checks.report("every single-bit flip, wrong key, wrong nonce and wrong context detected",
                  detected == flips && others == 3, f("{}/{} flips, {}/3 others", detected, flips, others));

    std::string ciphertext = encrypt_unauthenticated(key, nonce, message);
    ciphertext[7] ^= '1' ^ '9';
    const std::string forged = encrypt_unauthenticated(key, nonce, ciphertext);
    checks.report("negative control: without a MAC a 1-byte flip changes the amount undetected",
                  forged.starts_with("amount=900"), forged.substr(0, 20));

    const std::string p1 = "salary=95000;name=ann", p2 = "salary=12000;name=bob";
    const std::string c1 = encrypt_unauthenticated(key, nonce, p1), c2 = encrypt_unauthenticated(key, nonce, p2);
    const std::string recovered = xor_bytes(xor_bytes(c1, c2), p1);
    checks.report("negative control: nonce reuse leaks p1 XOR p2 (know one, read the other)", recovered == p2,
                  recovered);
}

void check_envelope(Checks& checks) {
    checks.section("4. Envelope encryption (toy AEAD: structure only, use AES-GCM in production)");
    Random rng(4);
    check_aead(checks, rng);

    KMS kms(seeded_bytes(41));
    EnvelopeStore store(kms, seeded_bytes(42));
    std::map<std::string, std::string> data;
    i64 total = 0;
    for (int i = 0; i < 150; ++i) {
        const std::string id = f("o{}", i);
        data[id] = random_bytes(rng, rng.randrange(1, 400));
        total += static_cast<i64>(data[id].size());
        store.put(id, f("t{}", i % 5), data[id]);
    }
    const auto before = store.objects;
    const i64 rewrapped = store.rotate_root();
    kms.destroy(kms.current() - 1);
    bool readable = true, unchanged = true;
    for (const auto& [id, plaintext] : data) {
        readable &= store.get(id) == plaintext;
        unchanged &= store.objects.at(id).data.blob == before.at(id).data.blob;
    }
    const i64 one_tenant = store.rotate_tenant_key("t0");
    checks.report("root rotation re-wraps 5 tenant keys; old root destroyed; data untouched",
                  readable && unchanged && rewrapped == 5 * 64 && one_tenant == 30 * 64,
                  f("{} B re-wrapped (+{:,} B for one tenant key) vs ~{:,} B to re-encrypt", rewrapped, one_tenant,
                    rotation_cost(150, total / 150, 5).reencrypt_data));

    const auto backup = store.objects;
    store.shred_tenant("t1");
    int lost = 0, kept = 0, restored = 0;
    for (const auto& [id, plaintext] : data) {
        try {
            kept += store.get(id) == plaintext;
        } catch (const InvalidTag&) {
            ++lost;
        }
    }
    std::vector<std::string> remaining_keys;
    for (const std::string& tenant : store.tenant_keys.keys())
        remaining_keys.push_back(store.unwrapped_tenant_key(tenant));
    for (const auto& [id, record] : backup) {
        if (record.tenant != "t1") continue;
        for (const std::string& key : remaining_keys)
            restored += !rejects(key, record.dek.nonce, record.dek.blob, "t1/" + id);
    }
    checks.report("crypto-shredding: the tenant's objects and backups are gone, others intact",
                  lost == 30 && kept == 120 && restored == 0,
                  f("{} unreadable, {} still readable, 0 restored from the backup copy", lost, kept));
}

// ---------------------------------------------------------------- 5. audit log

/// The tree hash straight from the text of RFC 6962, section 2.1: no memory, no class.
std::string reference_root(const std::vector<std::string>& entries, std::size_t lo, std::size_t hi) {
    if (lo == hi) return sha256("");
    if (hi - lo == 1) return leaf_hash(entries[lo]);
    std::size_t k = 1;
    while (2 * k < hi - lo) k *= 2;
    return node_hash(reference_root(entries, lo, lo + k), reference_root(entries, lo + k, hi));
}

void check_hash_chain(Checks& checks, Random& rng) {
    std::vector<LogEntry> entries;
    for (int i = 0; i < 30; ++i) {
        const std::string actor = f("u{}", rng.randrange(5));
        entries.push_back({i, actor, f("a{}", rng.randrange(9))});
    }
    const std::vector<std::string> heads = chain_heads(entries);
    int caught = 0, tried = 0;
    const auto attack = [&](const std::vector<LogEntry>& changed) {
        ++tried;
        caught += !verify_chain(changed, {heads.begin(), heads.begin() + static_cast<std::ptrdiff_t>(changed.size())});
    };
    for (std::size_t i = 0; i < 30; ++i) {
        std::vector<LogEntry> edited = entries;
        edited[i].action = "tampered";
        attack(edited);
        if (i == 29) continue;  // deleting the LAST entry is truncation, and it has no neighbour to swap with
        std::vector<LogEntry> deleted = entries, swapped = entries;
        deleted.erase(deleted.begin() + static_cast<std::ptrdiff_t>(i));
        attack(deleted);
        std::swap(swapped[i], swapped[i + 1]);
        attack(swapped);
    }
    checks.report("hash chain detects every single edit, deletion and swap", caught == tried,
                  f("{}/{}", caught, tried));
    const bool passes = verify_chain({entries.begin(), entries.begin() + 20}, {heads.begin(), heads.begin() + 20});
    checks.report("negative control: truncation passes chain-only verification; the anchored head catches it",
                  passes && heads[19] != heads.back(),
                  "the first 20 entries verify, but their head is not the published one");
}

void check_audit_log(Checks& checks) {
    checks.section("5. Audit log: hash chain and Merkle tree");
    Random rng(5);
    check_hash_chain(checks, rng);

    MerkleLog log;
    std::vector<std::string> entries;
    for (int i = 0; i < 64; ++i) entries.push_back(f("entry-{}", i)), log.append(entries.back());
    const auto longest = [](int n) { return static_cast<std::size_t>(std::ceil(std::log2(n))); };
    bool roots_ok = true, inclusion_ok = true, short_enough = true;
    int n_inclusion = 0, accepted_wrong = 0;
    for (int n = 0; n <= 64; ++n) roots_ok &= log.root(n) == reference_root(entries, 0, static_cast<std::size_t>(n));
    for (int n = 1; n <= 64; ++n)
        for (int m = 0; m < n; ++m) {
            const Proof proof = log.inclusion_proof(m, n);
            const std::string leaf = leaf_hash(entries[static_cast<std::size_t>(m)]), root = log.root(n);
            ++n_inclusion;
            short_enough &= proof.size() <= longest(n);
            inclusion_ok &= verify_inclusion(leaf, m, n, proof, root);
            accepted_wrong += verify_inclusion(leaf_hash("forged"), m, n, proof, root);
            accepted_wrong += n > 1 && verify_inclusion(leaf, (m + 1) % n, n, proof, root);
        }
    checks.report("Merkle roots == RFC 6962 reference; inclusion proofs verify for every (m, n)",
                  roots_ok && inclusion_ok && accepted_wrong == 0 && short_enough,
                  f("{:,} proofs, all <= ceil(log2 n) hashes, 0 forged or misplaced accepted", n_inclusion));

    bool consistency_ok = true;
    int n_consistency = 0, caught = 0, forks = 0;
    std::size_t max_hashes = 0;
    for (int n = 1; n <= 64; ++n)
        for (int m = 1; m <= n; ++m) {
            const Proof proof = log.consistency_proof(m, n);
            max_hashes = std::max(max_hashes, proof.size());
            ++n_consistency;
            consistency_ok &= verify_consistency(m, n, log.root(m), log.root(n), proof);
            if (m == n || (m * 7 + n) % 5 != 0) continue;
            const i64 rewritten = rng.randrange(m);
            MerkleLog forked;
            for (int i = 0; i < n; ++i)
                forked.append(i == rewritten ? "rewritten" : entries[static_cast<std::size_t>(i)]);
            ++forks;
            caught += !verify_consistency(m, n, log.root(m), forked.root(n), forked.consistency_proof(m, n));
        }
    checks.report("consistency proofs verify for every m <= n; a rewritten past entry is caught",
                  consistency_ok && caught == forks,
                  f("{:,} proofs (max {} hashes at n = 64), {}/{} forks", n_consistency, max_hashes, caught, forks));
    checks.report("negative control: without 0x00/0x01 prefixes a fake 2-leaf tree has the same root",
                  second_preimage_demo(naive_leaf, naive_node) && !second_preimage_demo(leaf_hash, node_hash),
                  "interior nodes passed off as leaves");
}

// ---------------------------------------------------------------- 6. abuse

void check_abuse(Checks& checks) {
    checks.section("6. Abuse: k-anonymity and credential stuffing");
    Random rng(6);
    std::vector<std::string> corpus;
    for (int i = 0; i < 30'000; ++i) corpus.push_back(f("pw{}", i));
    PwnedRangeServer server(corpus);
    int wrong = 0;
    for (int i = 0; i < 2000; ++i) {
        const i64 k = rng.randrange(60'000);
        wrong += is_breached(f("pw{}", k), server) != (k < 30'000);
    }
    const bool prefixes_only = std::all_of(server.seen_queries.begin(), server.seen_queries.end(),
                                           [](const std::string& q) { return q.size() == 5; });
    checks.report("range query lookup == brute-force membership; server sees 5-hex prefixes only",
                  wrong == 0 && prefixes_only,
                  f("2,000 queries, 0 wrong, {} prefixes of 20 bits logged", server.seen_queries.size()));

    const auto compromised = [](const Defences& on, int ips) {
        return credential_stuffing(on, ips, 7, 10'000, 12'000).compromised;
    };
    const Defences none, lockout = LAYERS[1].second, per_ip = LAYERS[2].second, all = LAYERS.back().second;
    const int small_none = compromised(none, 20), small_lockout = compromised(lockout, 20),
              small_ip = compromised(per_ip, 20);
    const int big_none = compromised(none, 20'000), big_ip = compromised(per_ip, 20'000),
              big_all = compromised(all, 20'000);
    checks.report("per-account lockout does nothing against stuffing (one try per account)",
                  small_none == small_lockout && small_none > 0, f("{} compromised with and without it", small_none));
    checks.report("per-IP limit stops a 20-IP botnet but not 20,000 residential IPs",
                  small_ip <= 0.2 * small_none && big_ip == big_none,
                  f("20 IPs: {} -> {}; 20,000 IPs: {} -> {}", small_none, small_ip, big_none, big_ip));
    checks.report("breach check + challenge + MFA cut compromises by >= 90% even for the big botnet",
                  big_all <= 0.1 * big_none, f("{} -> {}", big_none, big_all));
}

// ---------------------------------------------------------------- 7. tenant isolation

void check_rls(Checks& checks) {
    checks.section("7. Tenant isolation");
    Random rng(7);
    int mismatch = 0, naive_leaks = 0, forgot_leaks = 0, rls_leaks = 0;
    for (int i = 0; i < 300; ++i) {
        Table table = random_table(rng);
        const std::string tenant = f("T{}", rng.randrange(4)), filter = random_filter(rng);
        mismatch += scoped_query(table, tenant, filter) != expected_rows(table, tenant, filter);
        naive_leaks += foreign_rows(naive_concat(table, tenant, filter), tenant) > 0;
        forgot_leaks += foreign_rows(forgot_filter(table, tenant, filter), tenant) > 0;
        table.enable_rls();
        rls_leaks += foreign_rows(forgot_filter(table, tenant, filter), tenant) > 0;
    }
    checks.report("scoped query (tree composition) == brute force on 300 random filters", mismatch == 0);
    checks.report("negative control: 'tenant = X AND ' + filter leaks through OR precedence", naive_leaks > 0,
                  f("{}/300 queries return other tenants' rows", naive_leaks));
    const Table table = random_table(rng);
    const int foreign = foreign_rows(paren_concat(table, "T0", INJECTION), "T0");
    bool rejected = false;
    try {
        scoped_query(table, "T0", INJECTION);
    } catch (const QuerySyntaxError&) {
        rejected = true;
    }
    checks.report("negative control: parenthesised string concat is escaped by ') OR ('; tree composition rejects it",
                  foreign > 0 && rejected, f("{} foreign rows vs syntax error", foreign));
    checks.report("row-level security on the table: a code path that forgets the filter still can't leak",
                  forgot_leaks > 0 && rls_leaks == 0, f("without RLS {}/300 leak, with RLS 0/300", forgot_leaks));
}

// ---------------------------------------------------------------- 8. federation

void check_acs(Checks& checks) {
    DemoWorld world(5);
    ServiceProvider& sp = world.sp;
    const double now = 1'700'000'000.0;
    Random rng(8);
    int good = 0;
    for (int i = 0; i < 20; ++i) {
        const bool acme = i % 2 == 0;
        const std::string tenant = acme ? "acme" : "mallory-inc", user = f("u{}", i);
        IdP& idp = acme ? world.acme : world.mallory;
        const Response r = world.respond(idp, tenant, "b1", user, f("user{}@{}", i, acme ? "acme.com" : "mallory.io"),
                                         "staff", now + rng.uniform(0, 100));
        const SsoResult result = sp.acs(r, now + 120, "b1");
        good += result.ok && result.account == AccountKey{tenant, idp.issuer, user} &&
                sp.accounts.at(*result.account).email.has_value();
    }
    checks.report("legitimate SSO logins land on (tenant, issuer, subject) accounts", good == 20,
                  f("{}/20 across two tenants, emails kept only for verified domains", good));

    // A response of acme's IdP with one field changed BEFORE it was signed.
    const auto signed_with = [&](const std::function<void(Assertion&)>& change) {
        Response r = world.respond(world.acme, "acme", "b1", "u1", "a@acme.com", "staff", now);
        change(r.assertions[0]);
        r.signature = world.acme.key.sign(canonical(r.assertions[0]));
        return r;
    };
    const Response ceo = world.respond(world.acme, "acme", "b1", "u-ceo", "ceo@acme.com", "admins", now);
    sp.acs(ceo, now, "b1");
    const Response mine = world.respond(world.acme, "acme", "b1", "u-mal", "mal@acme.com", "staff", now);
    Response tampered = world.respond(world.acme, "acme", "b1", "u-t", "t@acme.com", "staff", now);
    tampered.assertions[0].groups = {"admins"};
    const std::vector<std::pair<std::string, Response>> attacks = {
        {"signature wrapping", wrap_attack(mine, "u-ceo", "ceo@acme.com", {"admins"})},
        {"tampered groups", tampered},
        {"wrong audience", signed_with([](Assertion& a) { a.audience = "https://other"; })},
        {"wrong recipient", signed_with([](Assertion& a) { a.recipient = "https://evil/acs"; })},
        {"expired", signed_with([&](Assertion& a) { a.not_on_or_after = now - 3600; })},
        {"replayed", ceo},
        {"unsolicited", signed_with([](Assertion& a) { a.in_response_to = "req-forged"; })},
        {"another tenant's IdP", world.respond(world.mallory, "acme", "b1", "u-ceo", "ceo@acme.com", "admins", now)},
    };
    std::vector<std::string> rejected, naive_also_accepts;
    for (const auto& [name, response] : attacks) {
        if (naive_acs(sp, response, now).ok && name != "signature wrapping" && name != "another tenant's IdP")
            naive_also_accepts.push_back(name);
        if (!sp.acs(response, now, "b1").ok) rejected.push_back(name);
    }
    checks.report("safe ACS rejects every forged, misdirected, stale or replayed assertion",
                  rejected.size() == attacks.size(), join(rejected, ", "));

    const Response own = world.respond(world.acme, "acme", "mallory-browser", "u-mal", "mal@acme.com", "staff", now);
    const SsoResult csrf_naive = naive_acs(sp, own, now), injected = sp.acs(own, now, "victim-browser");
    const Response victim = world.respond(world.acme, "acme", "victim-browser", "u-v", "v@acme.com", "staff", now);
    Response junk = own;
    junk.assertions[0].in_response_to = victim.assertions[0].in_response_to;  // names the victim's request, unsigned
    const SsoResult burned = sp.acs(junk, now, "victim-browser");
    const bool victim_ok = sp.acs(victim, now, "victim-browser").ok,
               mallory_ok = sp.acs(own, now, "mallory-browser").ok;
    checks.report(
        "login CSRF: a response to another browser's request is rejected, and unsigned junk naming a pending request "
        "ID does not consume it",
        injected.reason == "InResponseTo belongs to another browser session" && burned.reason == "bad signature" &&
            victim_ok && mallory_ok,
        f("injected: '{}'; junk: '{}'; both rightful logins then succeed", injected.reason, burned.reason));
    checks.report("negative control: the naive ACS logs the victim's browser into the attacker's account",
                  csrf_naive.ok && csrf_naive.account == AccountKey{"acme", world.acme.issuer, "u-mal"},
                  "no InResponseTo check, so any valid response works in any browser");

    DemoWorld fresh(5);
    fresh.sp.acs(fresh.respond(fresh.acme, "acme", "b1", "u-ceo", "ceo@acme.com", "admins", now), now, "b1");
    const Response mine2 = fresh.respond(fresh.acme, "acme", "b2", "u-mal", "mal@acme.com", "staff", now);
    const SsoResult wrapped = naive_acs(fresh.sp, wrap_attack(mine2, "u-ceo", "ceo@acme.com", {"admins"}), now);
    const SsoResult cross = naive_acs(
        fresh.sp, fresh.respond(fresh.mallory, "mallory-inc", "b2", "u-x", "ceo@acme.com", "admins", now), now);
    const AccountKey target{"acme", fresh.acme.issuer, "u-ceo"};
    checks.report("negative control: the naive ACS logs attackers in as acme's CEO",
                  wrapped.account == target && cross.account == target,
                  "signature wrapping AND an email claim from another tenant's IdP both succeed; it also accepts: " +
                      join(naive_also_accepts, ", "));
    const Tenant& mallory = sp.tenants.at("mallory-inc");
    checks.report("home-realm discovery routes only verified domains",
                  sp.discover("x@acme.com") == "acme" && sp.discover("x@mallory.io") == "mallory-inc" &&
                      mallory.claimed.count("acme.com") && !mallory.verified.count("acme.com"),
                  "mallory-inc claimed acme.com without the DNS proof: ignored");
}

void check_federation(Checks& checks) {
    checks.section("8. Enterprise federation: SAML-style assertions, per-tenant IdPs, SCIM vs JIT");
    check_acs(checks);
    const LifecycleReport scim = lifecycle_simulation(Provisioning::scim, 3),
                          jit = lifecycle_simulation(Provisioning::jit, 3);
    checks.report("SCIM deprovisioning: no orphans, access ends within the push delay",
                  scim.orphans == 0 && scim.max_h <= 40.0 / 60 && scim.leavers > 50,
                  f("{:.0f} leavers, worst {:.0f} min after termination", scim.leavers, scim.max_h * 60));
    checks.report("negative control: JIT-only provisioning leaves orphaned accounts with live access",
                  jit.orphans == jit.leavers && jit.over_1h > 0.9 * jit.leavers,
                  f("{:.0f} orphans, {:.0f} still in 1 h later ({:.0f} via API tokens), worst {:.0f} days", jit.orphans,
                    jit.over_1h, jit.via_token, jit.max_h / 24));
}

// ---------------------------------------------------------------- 9. the security plane is down

void check_degraded(Checks& checks) {
    checks.section("9. When the security plane fails: bounded staleness, rollover, KMS and CA outages");
    const double six_hours = 6 * 3600;
    const VerifierReport closed = verifier_outage(0, 0, false, six_hours),
                         stale_ok = verifier_outage(3600, 86400, false, six_hours),
                         opened = verifier_outage(0, 0, true, six_hours);
    checks.report("JWKS outage: stale-if-error keeps verifying; no cache rejects every request",
                  stale_ok.rejected_legit == 0 && stale_ok.forged_accepted == 0 &&
                      closed.rejected_legit == closed.legit_in_outage && closed.rejected_legit > 0,
                  f("6 h outage: {} vs {}/{} legit requests rejected", stale_ok.rejected_legit, closed.rejected_legit,
                    closed.legit_in_outage));
    checks.report("negative control: failing OPEN accepts forged tokens", opened.forged_accepted > 0,
                  f("{} forgeries accepted", opened.forged_accepted));

    bool bounded = true;
    std::vector<std::string> rows;
    for (const auto& [ttl, stale] : {std::pair{60.0, 0.0}, {60.0, 3600.0}, {300.0, 900.0}}) {
        const double up = revocation_staleness(ttl, stale, false, 100),
                     down = revocation_staleness(ttl, stale, true, 100);
        bounded &= up <= ttl && down <= ttl + stale && (stale == 0 || down > ttl);
        rows.push_back(f("TTL {:.0f}/stale {:.0f}: {:.0f} s up, {:.0f} s down", ttl, stale, up, down));
    }
    checks.report("a revoked permission is honoured at most TTL (source up) or TTL + stale (down)", bounded,
                  join(rows, "; "));

    bool agree = true;
    int cells = 0;
    for (const double lead : {0, 1800, 3600})
        for (const double remove_after : {600, 3600, 7200})
            for (const bool refetch : {false, true}) {
                const bool should_fail = (lead < 3600 && !refetch) || remove_after < 3600;
                agree &= (key_rollover(3600, lead, remove_after, 3600, refetch, 15) > 0) == should_fail;
                ++cells;
            }
    checks.report("key rollover fails iff (lead < cache TTL and no refetch) or removal < token life", agree,
                  f("{} (lead, removal, refetch) cells, TTL 1 h, tokens 1 h", cells));

    const KmsReport with_stale = kms_outage(300, 6 * 3600), ttl_only = kms_outage(3600, 0), no_cache = kms_outage(0, 0);
    const auto share = [](const KmsReport& r) { return static_cast<double>(r.served) / r.reads; };
    checks.report(
        "KMS outage: DEK cache serves exactly the reads the log says it can",
        with_stale.served == with_stale.reference && ttl_only.served == ttl_only.reference &&
            share(with_stale) > 0.99 && share(ttl_only) < 0.25 && no_cache.served == 0,
        f("4 h outage: stale-if-error {:.1%}, TTL 1 h {:.1%}, no cache 0%", share(with_stale), share(ttl_only)));

    double worst = 0;
    int n = 0;
    for (const double lifetime : {1.0, 24.0, 2160.0})
        for (const double part : {0.25, 0.5, 0.75, 1.0, 1.5})
            for (const double renew_at : {0.5, 2.0 / 3}) {
                const double outage = part * lifetime;
                worst = std::max(worst, std::fabs(cert_expiry_fraction(outage, lifetime, renew_at, 4000) -
                                                  cert_expiry_formula(outage, lifetime, renew_at)));
                ++n;
            }
    checks.report("CA outage: fleet expiry == min(1, max(0, D - (1 - r) L) / (r L))", worst < 0.03,
                  f("{} (D, L, r) cells, worst |sim - formula| = {:.3f}", n, worst));
}

int main() {
    Checks checks("Security");
    check_passwords(checks);
    check_tokens(checks);
    check_zanzibar(checks);
    check_envelope(checks);
    check_audit_log(checks);
    check_abuse(checks);
    check_rls(checks);
    check_federation(checks);
    check_degraded(checks);
    return checks.finish();
}
