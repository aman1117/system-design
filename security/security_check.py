"""
Correctness checks for everything in security/: each mechanism against a brute-force reference,
a closed form or an invariant, over seeded random trials, and each section with a deliberately
broken variant (a negative control) that must FAIL the same test.

  1. passwords: verify accepts the right password and rejects near misses; salts make equal
     passwords hash differently (unsalted SHA-1 does not); salting multiplies the attacker's
     work by the number of users; legacy wrap + rehash-on-login upgrade every row
  2. tokens: tampered / expired / not-yet-valid / wrong-aud / wrong-iss / unknown-kid tokens
     rejected; retired kid accepted only during its grace window; alg=none and HS/RS key
     confusion forge tokens against the naive verifier only; a leaky compare leaks the MAC;
     refresh-token reuse revokes the family; replay guard; revocation exposure = ttl/2
  3. Zanzibar: Check == brute-force least fixpoint on random tuple sets (cycles included),
     Expand == the same sets, the cache and the Leopard index never change an answer,
     snapshot reads, and zookies prevent the new-enemy problem that stale snapshots cause
  4. envelope encryption: round trip, every bit flip detected, unauthenticated and nonce-reuse
     negative controls, root rotation re-wraps keys only, crypto-shredding is final
  5. audit log: hash chain detects edits but not truncation without an anchored head; Merkle
     roots, inclusion and consistency proofs for every (m, n); the domain-separation attack
  6. abuse: k-anonymity lookups == brute force and reveal only prefixes; which defence layer
     stops credential stuffing (and which one does nothing)
  7. tenant isolation: scoped queries == brute force; string-built filters leak; RLS holds
  8. federation: legitimate SSO logins map to (tenant, issuer, subject); signature wrapping,
     tampering, wrong audience/recipient, expiry, replay and another tenant's IdP rejected;
     a response posted from another browser session (login CSRF) is rejected and junk naming a
     pending request ID can't consume it; a naive ACS falls for wrapping, email linking and
     login CSRF (negative controls); SCIM ends access within the push delay, JIT leaves
     orphans with live access (negative control)
  9. degraded security plane: stale-if-error survives a JWKS outage, fail-open accepts
     forgeries (negative control); revocation honoured at most TTL (+ stale while down); key
     rollover fails exactly when the publish lead or the removal delay is too short; DEK cache
     == request-log reference; CA-outage expiry == the closed form

PBKDF2 runs with 1,000 iterations here instead of 600,000: the check proves the LOGIC
(formats, salts, upgrades), which does not depend on the work factor, and must finish in seconds.

Run:
    python security/security_check.py
"""
from __future__ import annotations

import copy
import math
import random
import time

import abuse
import audit_log as al
import degraded as dg
import envelope as env
import federation as fed
import passwords as pw
import rls
import tokens as tk
import zanzibar as zz

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


# ----------------------------------------------------------------------------- 1. passwords

def check_passwords():
    print("\n1. Password storage")
    rng = random.Random(1)
    alphabet = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!@#é漢"
    ok_right, rejected, tried = 0, 0, 0
    for i in range(40):
        p = "".join(rng.choice(alphabet) for _ in range(rng.randrange(1, 20)))
        enc = pw.hash_password(p, 1_000, bytes(rng.getrandbits(8) for _ in range(16)))
        ok_right += pw.verify_password(p, enc)
        for wrong in (p + "x", p[:-1], p[:-1] + chr(ord(p[-1]) ^ 1)):
            if wrong != p:
                tried += 1
                rejected += not pw.verify_password(wrong, enc)
    report("verify accepts the password and rejects near misses",
           ok_right == 40 and rejected == tried, f"40/40 accepted, {rejected}/{tried} rejected")

    salted = {pw.hash_password("hunter2", 1_000) for _ in range(200)}
    legacy = {pw.legacy_sha1("hunter2") for _ in range(200)}
    report("random salts: 200 hashes of one password are all different",
           len(salted) == 200, f"{len(salted)} distinct")
    report("negative control: unsalted SHA-1 gives 200 identical hashes",
           len(legacy) == 1, f"{len(legacy)} distinct: one lookup cracks every user")

    words = [f"w{i}" for i in range(150)]
    users = 120
    ranks = [rng.randrange(150) for _ in range(users)]
    unsalted = {f"u{i}": pw.legacy_sha1(words[r]) for i, r in enumerate(ranks)}
    salted_rows = {f"u{i}": pw.hash_password(words[r], 1, bytes([i]) * 16)
                   for i, r in enumerate(ranks)}
    c1, work1 = pw.crack(unsalted, words)
    c2, work2 = pw.crack(salted_rows, words)
    expected2 = sum(r + 1 for r in ranks)
    report("salting turns one pass over the wordlist into one pass PER USER",
           len(c1) == len(c2) == users and work1 == len(words) and work2 == expected2,
           f"unsalted {work1} hashes, salted {work2:,} = sum of ranks + 1 (~users x words/2)")

    store = pw.UserStore(iterations=2_000, salt_source=lambda n: bytes(rng.getrandbits(8)
                                                                       for _ in range(n)))
    for i in range(30):
        store.rows[f"old{i}"] = pw.legacy_sha1(f"pw{i}")
        store.rows[f"weak{i}"] = pw.hash_password(f"pw{i}", 500, bytes([i]) * 16)
    wrapped = store.wrap_all_legacy()
    no_sha1 = not any(v.startswith("sha1$") for v in store.rows.values())
    logins = sum(store.login(f"old{i}", f"pw{i}") and store.login(f"weak{i}", f"pw{i}")
                 for i in range(30))
    bad = sum(store.login(f"weak{i}", "nope") for i in range(30))
    all_current = all(not pw.needs_rehash(v, 2_000) for v in store.rows.values())
    report("upgrade path: wrap legacy offline, rehash on login, wrong password changes nothing",
           wrapped == 30 and no_sha1 and logins == 30 and bad == 0 and all_current,
           f"{wrapped} legacy rows wrapped, {store.upgrades} rehashed on login, all at 2,000")

    rate = pw.attacker_guesses_per_s("pbkdf2_sha256", 600_000)
    y = pw.years_to_crack(8 * math.log2(95), rate)
    report("attacker model: PBKDF2 600k divides GPU guesses by 1.2M",
           abs(pw.attacker_guesses_per_s("sha256") / rate - 1.2e6) < 1 and y > 1e4,
           f"{rate:,.0f} guesses/s per GPU; 8 random printable chars: {y:,.0f} years")


# ------------------------------------------------------------------------------- 2. tokens

def check_tokens():
    print("\n2. Tokens")
    now = 1_700_000_000.0
    rsa = tk.ToyRSA.generate(1024, seed=11)
    ring = tk.KeyRing(tk.Key("h1", "HS256", secret=b"h1-secret-key-material-32-bytes!"))
    ring.keys["r1"] = tk.Key("r1", "RS256", rsa=rsa)
    rng = random.Random(2)
    good, tamper_rejected, tamper_tried = 0, 0, 0
    for i in range(60):
        claims = tk.access_claims(f"user{i}", "billing", now, ttl=rng.choice([60, 900, 3600]))
        tok = tk.issue(ring, claims, kid=rng.choice(["h1", "r1"]))
        good += tk.verify(tok, ring, now + 30, "billing")[0]
        h, p, s = tok.split(".")
        evil = dict(claims, sub="admin")
        for bad in (h + "." + tk.b64url(tk._json(evil)) + "." + s,
                    h + "." + p + "." + s[:-2] + ("AA" if s[-2:] != "AA" else "BB"),
                    tk.b64url(tk._json({"alg": "HS256", "kid": "h1", "typ": "x"})) + "."
                    + p + "." + s):
            tamper_tried += 1
            tamper_rejected += not tk.verify(bad, ring, now + 30, "billing")[0]
    report("valid HS256/RS256 tokens verify; tampered header/payload/signature rejected",
           good == 60 and tamper_rejected == tamper_tried,
           f"60/60 valid, {tamper_rejected}/{tamper_tried} tampered rejected")

    tok = tk.issue(ring, tk.access_claims("alice", "billing", now, ttl=900), kid="h1")
    cases = [("expired", tk.verify(tok, ring, now + 900 + 31, "billing")),
             ("not yet valid", tk.verify(tok, ring, now - 31, "billing")),
             ("wrong audience", tk.verify(tok, ring, now, "admin")),
             ("wrong issuer", tk.verify(tok, ring, now, "billing", issuer="https://evil")),
             ("unknown kid", tk.verify(tok.replace(tok.split(".")[0], tk.b64url(tk._json(
                 {"alg": "HS256", "kid": "zz", "typ": "JWT"}))), ring, now, "billing"))]
    within_leeway = tk.verify(tok, ring, now + 900 + 29, "billing")[0]
    report("expired / nbf / aud / iss / unknown kid each rejected (30 s leeway honoured)",
           all(not ok for _, (ok, _) in cases) and within_leeway,
           ", ".join(reason for _, (_, reason) in cases))

    ring.rotate(tk.Key("h2", "HS256", secret=b"h2-secret-key-material-32-bytes!"), now,
                grace=3600)
    new_tok = tk.issue(ring, tk.access_claims("alice", "billing", now))
    in_grace = tk.verify(tok, ring, now + 600, "billing")[0]
    after = tk.verify(tok, ring, now + 3601, "billing")[0]
    report("rotation: old kid accepted during the grace window only; new tokens use new kid",
           in_grace and not after and '"kid":"h2"' in tk.unb64url(new_tok.split(".")[0])
           .decode(), "accepted at +10 min, rejected at +60 min")

    evil = tk.access_claims("mallory", "billing", now, scope="admin")
    none_tok = tk.forge_alg_none(evil, "r1")
    conf_tok = tk.forge_key_confusion(rsa.public_pem(), evil, "r1")
    naive = (tk.naive_verify(none_tok, ring, now)[0], tk.naive_verify(conf_tok, ring, now)[0])
    ours = (tk.verify(none_tok, ring, now, "billing"), tk.verify(conf_tok, ring, now, "billing"))
    report("negative control: alg=none and HS256-with-the-RSA-public-key forge admin tokens "
           "against the naive verifier", naive == (True, True), "both accepted")
    report("pinned algorithm per kid rejects both forgeries",
           (ours[0][0], ours[1][0]) == (False, False),
           ", ".join(sorted({reason for _, reason in ours})))
    other = tk.issue(ring, tk.access_claims("bob", "billing", now))
    report("negative control: naive verifier accepts a 'billing' token at the 'admin' service",
           tk.naive_verify(other, ring, now)[0] and not tk.verify(other, ring, now, "admin")[0],
           "no aud check = any token for any service")

    secret_tag = bytes(rng.getrandbits(8) for _ in range(32))
    leaky, q = tk.recover_mac_by_timing(lambda c: tk.leaky_compare(c, secret_tag)[1])
    const, _ = tk.recover_mac_by_timing(lambda c: tk.constant_compare(c, secret_tag)[1])
    report("negative control: early-exit compare leaks a 32-byte MAC; constant time does not",
           leaky == secret_tag and const != secret_tag,
           f"recovered in {q:,} queries instead of 2^256; constant-time guess wrong")

    svc = tk.RefreshTokenService(seed=3)
    t0 = svc.login("alice", now)
    s1, t1 = svc.refresh(t0, now + 900)
    s_reuse, _ = svc.refresh(t0, now + 901)
    s_after, _ = svc.refresh(t1, now + 902)
    weak = tk.RefreshTokenService(detect_reuse=False, seed=3)
    w0 = weak.login("alice", now)
    _, w1 = weak.refresh(w0, now + 900)
    w_reuse, _ = weak.refresh(w0, now + 901)
    w_after, _ = weak.refresh(w1, now + 902)
    report("refresh rotation: reusing an old token revokes the whole family",
           (s1, s_reuse, s_after) == ("ok", "reuse_detected", "revoked"),
           "the thief's AND the victim's newest token die together")
    hours = {m: [tk.theft_simulation(m, s) for s in range(200)]
             for m in ("static", "rotate", "rotate+reuse")}
    mean = {m: sum(v) / len(v) for m, v in hours.items()}
    report("negative control: without reuse detection the newer token in the chain survives",
           (w_reuse, w_after) == ("used", "ok") and mean["rotate"] > 100 > 1 > mean[
               "rotate+reuse"],
           f"stolen token, 7 days: static {mean['static']:.0f} h, rotate {mean['rotate']:.0f} h,"
           f" rotate+reuse {mean['rotate+reuse']:.1f} h (max {max(hours['rotate+reuse']):.1f})")

    guard = tk.ReplayGuard(window=300)
    t, accepted, should, wrong = 0.0, 0, 0, 0
    sent = []
    for i in range(3000):
        t += rng.expovariate(2.0)                     # 2 requests/s
        r = rng.random()
        if r < 0.1 and sent:
            nonce, ts = rng.choice(sent)
            expect = False
        elif r < 0.15:
            nonce, ts, expect = f"n{i}", t - rng.choice([301, 1000, -400]), False
        else:
            nonce, ts, expect = f"n{i}", t - rng.uniform(0, 5), True
            sent.append((nonce, ts))
        ok, _ = guard.accept(nonce, ts, t)
        wrong += ok != expect
        accepted += ok
        should += expect
    bound = 2 * 2 * 300 * 1.5
    report("replay guard: every replay and stale timestamp rejected, memory bounded",
           wrong == 0 and guard.peak <= bound,
           f"{accepted}/{should} fresh accepted, peak {guard.peak} nonces kept "
           f"(rate x 2 x window ~ {int(bound / 1.5)})")

    ttl = 900.0
    revokes = [rng.uniform(0, 1e6) for _ in range(20000)]
    exp_sim = tk.revocation_exposure(ttl, revokes)
    report("revocation exposure of a self-contained token = ttl / 2",
           abs(exp_sim / (ttl / 2) - 1) < 0.03, f"simulated {exp_sim:.0f} s vs {ttl / 2:.0f} s")


# ------------------------------------------------------------------------------ 3. Zanzibar

def check_zanzibar():
    print("\n3. Zanzibar")
    compared, mismatches, exp_mis = 0, 0, 0
    cache_mis, hits, leo_mis, leo_n, snap_mis = 0, 0, 0, 0, 0
    for seed in range(80):
        store, users = zz.random_world(seed)
        truth = zz.brute_force(zz.DOCS_CONFIG, store, store.version)
        z = zz.Zanzibar(zz.DOCS_CONFIG, store)
        zc = zz.Zanzibar(zz.DOCS_CONFIG, store, cache=True)
        for (obj, rel), members in truth.items():
            for u in users:
                want = u in members
                got = z.check(obj, rel, u)
                compared += 1
                mismatches += got != want
                cache_mis += (zc.check(obj, rel, u) != want) + (zc.check(obj, rel, u) != want)
            if rel in ("viewer", "member"):
                exp_mis += z.expand_users(obj, rel) != members
        hits += zc.cache_hits
        leo = zz.LeopardIndex(store, store.version)
        for (obj, rel), members in truth.items():
            if rel == "member":
                for u in users:
                    leo_n += 1
                    leo_mis += leo.is_member(u, obj) != (u in members)
        old = max(1, store.version // 2)
        truth_old = zz.brute_force(zz.DOCS_CONFIG, store, old)
        for (obj, rel), members in truth_old.items():
            for u in users[:3]:
                snap_mis += z.check(obj, rel, u, at=old) != (u in members)
    report("Check == brute-force least fixpoint (80 random worlds, cycles allowed)",
           mismatches == 0, f"{compared:,} (object, relation, user) triples, 0 mismatches"
           if mismatches == 0 else f"{mismatches} mismatches")
    report("Expand (userset trees, flattened) == brute force", exp_mis == 0,
           "viewer and member sets identical")
    report("cached Check returns the same answers (tainted cycle results never cached)",
           cache_mis == 0 and hits > 0, f"{hits:,} cache hits, {cache_mis} wrong")
    report("Leopard index (MEMBER2GROUP x GROUP2GROUP) == Check for group#member",
           leo_mis == 0, f"{leo_n:,} membership questions, one set intersection each")
    report("snapshot reads: Check at an old version == brute force at that version",
           snap_mis == 0, "MVCC tuple store")

    store = zz.TupleStore()
    cfg = dict(zz.DOCS_CONFIG)
    cfg["doc"] = dict(cfg["doc"], banned=zz.This(),
                      reader=zz.Exclusion(zz.Computed("viewer"), zz.Computed("banned")))
    store.write(add=["doc:x#viewer@group:g#member", "group:g#member@user:a",
                     "group:g#member@user:b", "doc:x#banned@user:b"])
    ze = zz.Zanzibar(cfg, store)
    report("exclusion rewrite: viewer but not banned",
           ze.check("doc:x", "reader", "user:a") and not ze.check("doc:x", "reader", "user:b"),
           "a allowed, b (banned) denied")

    stale = zz.new_enemy_simulation(1000, 200.0, use_zookies=False, seed=5)
    safe = zz.new_enemy_simulation(1000, 200.0, use_zookies=True, seed=5)
    report("negative control: stale snapshots show new content to a removed user",
           stale["violation_rate"] > 0.3,
           f"{100 * stale['violation_rate']:.1f}% of reads (replica lag mean 200 ms)")
    report("zookies: snapshot >= the content's zookie, zero new-enemy violations",
           safe["violation_rate"] == 0,
           f"0 violations; {100 * safe['waited_rate']:.1f}% of checks waited, "
           f"+{safe['mean_extra_ms']:.0f} ms mean")


# ------------------------------------------------------------------------------ 4. envelope

def check_envelope():
    print("\n4. Envelope encryption (toy AEAD: structure only, use AES-GCM in production)")
    rng = random.Random(4)
    rb = env.seeded_bytes(40)
    ok = 0
    for i in range(200):
        key, nonce = rb(32), rb(16)
        msg, aad = rb(rng.randrange(0, 300)), f"obj/{i}".encode()
        ok += env.open_(key, nonce, env.seal(key, nonce, msg, aad), aad) == msg
    report("open(seal(x)) == x for 200 random messages (0-300 bytes)", ok == 200)

    key, nonce, msg, aad = rb(32), rb(16), b"amount=100;to=alice;memo=rent!!!!!!!!!!", b"p/1"
    sealed = env.seal(key, nonce, msg, aad)
    detected, flips = 0, 0
    for target in (sealed, env.seal(key, nonce, b"ok", aad)):
        for byte in range(len(target)):
            for bit in range(8):
                bad = bytearray(target)
                bad[byte] ^= 1 << bit
                flips += 1
                try:
                    env.open_(key, nonce, bytes(bad), aad)
                except env.InvalidTag:
                    detected += 1
    others = 0
    for k2, n2, a2 in ((rb(32), nonce, aad), (key, rb(16), aad), (key, nonce, b"p/2")):
        try:
            env.open_(k2, n2, sealed, a2)
        except env.InvalidTag:
            others += 1
    report("every single-bit flip, wrong key, wrong nonce and wrong context detected",
           detected == flips and others == 3, f"{detected}/{flips} flips, {others}/3 others")

    ct = bytearray(env.encrypt_unauthenticated(key, nonce, msg))
    ct[7] ^= ord("1") ^ ord("9")
    forged = env.decrypt_unauthenticated(key, nonce, bytes(ct))
    report("negative control: without a MAC a 1-byte flip changes the amount undetected",
           forged.startswith(b"amount=900"), forged[:20].decode())

    p1, p2 = b"salary=95000;name=ann", b"salary=12000;name=bob"
    c1 = env.encrypt_unauthenticated(key, nonce, p1)
    c2 = env.encrypt_unauthenticated(key, nonce, p2)
    recovered = env._xor(env._xor(c1, c2), p1)
    report("negative control: nonce reuse leaks p1 XOR p2 (know one, read the other)",
           recovered == p2, recovered.decode())

    kms = env.KMS(env.seeded_bytes(41))
    store = env.EnvelopeStore(kms, env.seeded_bytes(42))
    data = {}
    for i in range(150):
        data[f"o{i}"] = bytes(rng.getrandbits(8) for _ in range(rng.randrange(1, 400)))
        store.put(f"o{i}", f"t{i % 5}", data[f"o{i}"])
    before = {k: r.ciphertext for k, r in store.objects.items()}
    rewrapped = store.rotate_root()
    kms.destroy(kms.current - 1)
    readable = all(store.get(k) == v for k, v in data.items())
    unchanged = all(store.objects[k].ciphertext == v for k, v in before.items())
    t0_bytes = store.rotate_tenant_key("t0")
    total = sum(len(v) for v in data.values())
    reenc = env.rotation_cost(150, total // 150, 5)["re-encrypt all data"]
    report("root rotation re-wraps 5 tenant keys; old root destroyed; data untouched",
           readable and unchanged and rewrapped == 5 * 64 and t0_bytes == 30 * 64,
           f"{rewrapped} B re-wrapped (+{t0_bytes:,} B for one tenant key) vs ~{reenc:,} B "
           f"to re-encrypt")

    backup = {k: (r.tenant, r.wrapped_dek, r.nonce, r.ciphertext)
              for k, r in store.objects.items()}
    store.shred_tenant("t1")
    lost, kept = 0, 0
    for k in data:
        try:
            kept += store.get(k) == data[k]
        except env.InvalidTag:
            lost += 1
    keys = [store._tenant_key(t) for t in store.tenant_keys]
    restored = 0
    for k, (tenant, (n1, wdek), n2, ct) in backup.items():
        if tenant != "t1":
            continue
        for tkey in keys:
            try:
                dek = env.open_(tkey, n1, wdek, f"{tenant}/{k}".encode())
                restored += env.open_(dek, n2, ct, f"{tenant}/{k}".encode()) == data[k]
            except env.InvalidTag:
                pass
    report("crypto-shredding: the tenant's objects and backups are gone, others intact",
           lost == 30 and kept == 120 and restored == 0,
           f"{lost} unreadable, {kept} still readable, 0 restored from the backup copy")


# ----------------------------------------------------------------------------- 5. audit log

def _mth_reference(leaves):
    """Straight from RFC 6962 section 2.1, no memo, no class."""
    if len(leaves) == 0:
        return al.H(b"")
    if len(leaves) == 1:
        return al.leaf_hash(leaves[0])
    k = 1
    while k * 2 < len(leaves):
        k *= 2
    return al.node_hash(_mth_reference(leaves[:k]), _mth_reference(leaves[k:]))


def check_audit_log():
    print("\n5. Audit log: hash chain and Merkle tree")
    rng = random.Random(5)
    entries = [{"seq": i, "actor": f"u{rng.randrange(5)}", "action": f"a{rng.randrange(9)}"}
               for i in range(30)]
    heads = al.chain_heads(entries)
    caught, tried = 0, 0
    for i in range(30):
        edited = [dict(e) for e in entries]
        edited[i]["action"] = "tampered"
        variants = [edited]
        if i < 29:                                   # deleting the LAST entry is truncation
            variants.append(entries[:i] + entries[i + 1:])
        if i + 1 < 30:
            sw = list(entries)
            sw[i], sw[i + 1] = sw[i + 1], sw[i]
            variants.append(sw)
        for v in variants:
            tried += 1
            caught += not al.verify_chain(v, heads[:len(v)] if len(v) < 30 else heads)
    report("hash chain detects every single edit, deletion and swap", caught == tried,
           f"{caught}/{tried}")
    trunc_ok = al.verify_chain(entries[:20], heads[:20])
    report("negative control: truncation passes chain-only verification; the anchored head "
           "catches it", trunc_ok and heads[19] != heads[-1],
           "verify(entries[:20]) = True, head mismatch")

    log = al.MerkleLog()
    leaves = [f"entry-{i}".encode() for i in range(64)]
    for e in leaves:
        log.append(e)
    roots_ok = all(log.root(n) == _mth_reference(leaves[:n]) for n in range(0, 65))
    inc_ok, inc_bad, n_inc, max_inc = True, 0, 0, 0
    for n in range(1, 65):
        r = log.root(n)
        for m in range(n):
            proof = log.inclusion_proof(m, n)
            max_inc = max(max_inc, len(proof) - math.ceil(math.log2(n)) if n > 1 else 0)
            n_inc += 1
            inc_ok &= al.verify_inclusion(al.leaf_hash(leaves[m]), m, n, proof, r)
            inc_bad += al.verify_inclusion(al.leaf_hash(b"forged"), m, n, proof, r)
            inc_bad += n > 1 and al.verify_inclusion(al.leaf_hash(leaves[m]), (m + 1) % n, n,
                                                     proof, r)
    report("Merkle roots == RFC 6962 reference; inclusion proofs verify for every (m, n)",
           roots_ok and inc_ok and inc_bad == 0 and max_inc <= 0,
           f"{n_inc:,} proofs, all <= ceil(log2 n) hashes, 0 forged or misplaced accepted")

    con_ok, n_con, fork_caught, forks, max_con = True, 0, 0, 0, 0
    for n in range(1, 65):
        for m in range(1, n + 1):
            p = log.consistency_proof(m, n)
            max_con = max(max_con, len(p))
            n_con += 1
            con_ok &= al.verify_consistency(m, n, log.root(m), log.root(n), p)
            if m < n and (m * 7 + n) % 5 == 0:
                forked = al.MerkleLog()
                j = rng.randrange(m)
                for i, e in enumerate(leaves[:n]):
                    forked.append(e if i != j else b"rewritten")
                forks += 1
                fork_caught += not al.verify_consistency(m, n, log.root(m), forked.root(n),
                                                         forked.consistency_proof(m, n))
    report("consistency proofs verify for every m <= n; a rewritten past entry is caught",
           con_ok and fork_caught == forks,
           f"{n_con:,} proofs (max {max_con} hashes at n = 64), {fork_caught}/{forks} forks")
    naive_same, rfc_same = al.second_preimage_demo()
    report("negative control: without 0x00/0x01 prefixes a fake 2-leaf tree has the same root",
           naive_same and not rfc_same, "interior nodes passed off as leaves")


# --------------------------------------------------------------------------------- 6. abuse

def check_abuse():
    print("\n6. Abuse: k-anonymity and credential stuffing")
    rng = random.Random(6)
    corpus = [f"pw{i}" for i in range(30_000)]
    server = abuse.PwnedRangeServer(corpus)
    members = set(corpus)
    wrong = 0
    for i in range(2000):
        q = f"pw{rng.randrange(60_000)}"
        wrong += abuse.is_breached(q, server) != (q in members)
    leaked = any(len(p) != 5 for p in server.seen_queries)
    report("range query lookup == brute-force membership; server sees 5-hex prefixes only",
           wrong == 0 and not leaked, f"2,000 queries, 0 wrong, {len(server.seen_queries)} "
           f"prefixes of 20 bits logged")

    small = dict(n_users=10_000, combo=12_000)
    runs = {}
    for ips in (20, 20_000):
        for label, d in (("none", set()), ("lockout", {"account_lockout"}),
                         ("ip", {"account_lockout", "ip_limit"}),
                         ("all", abuse.LAYERS[-1][1])):
            runs[(ips, label)] = abuse.credential_stuffing(d, ips, seed=7, **small)
    c = {k: v.get("compromised", 0) for k, v in runs.items()}
    report("per-account lockout does nothing against stuffing (one try per account)",
           c[(20, "none")] == c[(20, "lockout")] > 0,
           f"{c[(20, 'none')]} compromised with and without it")
    report("per-IP limit stops a 20-IP botnet but not 20,000 residential IPs",
           c[(20, "ip")] <= 0.2 * c[(20, "none")] and c[(20_000, "ip")] == c[
               (20_000, "none")],
           f"20 IPs: {c[(20, 'none')]} -> {c[(20, 'ip')]}; 20,000 IPs: "
           f"{c[(20_000, 'none')]} -> {c[(20_000, 'ip')]}")
    report("breach check + challenge + MFA cut compromises by >= 90% even for the big botnet",
           c[(20_000, "all")] <= 0.1 * c[(20_000, "none")],
           f"{c[(20_000, 'none')]} -> {c[(20_000, 'all')]}")


# ------------------------------------------------------------------------ 7. tenant isolation

def check_rls():
    print("\n7. Tenant isolation")
    rng = random.Random(7)
    mismatch, naive_leaks, rls_leaks, forgot_leaks = 0, 0, 0, 0
    for _ in range(300):
        table = rls.random_table(rng)
        tenant, f = f"T{rng.randrange(4)}", rls.random_filter(rng)
        got = rls.scoped_query(table, tenant, f)
        mismatch += [r["id"] for r in got] != [r["id"] for r in rls.expected_rows(table, tenant,
                                                                                  f)]
        naive_leaks += any(r["tenant_id"] != tenant for r in rls.naive_concat(table, tenant, f))
        forgot_leaks += any(r["tenant_id"] != tenant
                            for r in rls.forgot_filter(table, tenant, f))
        table.enable_rls()
        rls_leaks += any(r["tenant_id"] != tenant for r in rls.forgot_filter(table, tenant, f))
    report("scoped query (tree composition) == brute force on 300 random filters",
           mismatch == 0)
    report("negative control: 'tenant = X AND ' + filter leaks through OR precedence",
           naive_leaks > 0, f"{naive_leaks}/300 queries return other tenants' rows")
    table = rls.random_table(rng)
    inj = rls.paren_concat(table, "T0", rls.INJECTION)
    try:
        rls.scoped_query(table, "T0", rls.INJECTION)
        rejected = False
    except rls.QuerySyntaxError:
        rejected = True
    report("negative control: parenthesised string concat is escaped by ') OR ('; tree "
           "composition rejects it", any(r["tenant_id"] != "T0" for r in inj) and rejected,
           f"{sum(r['tenant_id'] != 'T0' for r in inj)} foreign rows vs syntax error")
    report("row-level security on the table: a code path that forgets the filter still can't "
           "leak", forgot_leaks > 0 and rls_leaks == 0,
           f"without RLS {forgot_leaks}/300 leak, with RLS 0/300")


def check_federation():
    print("\n8. Enterprise federation: SAML-style assertions, per-tenant IdPs, SCIM vs JIT")
    sp, idp_a, idp_b = fed.build_world(seed=5)
    now = 1_700_000_000.0
    rng = random.Random(8)
    good = 0
    for i in range(20):
        tenant, idp, dom = (("acme", idp_a, "acme.com"),
                            ("mallory-inc", idp_b, "mallory.io"))[i % 2]
        rid = sp.start_login(tenant, "b1")
        resp = idp.issue(f"u{i}", f"user{i}@{dom}", ["staff"], sp.entity_id, sp.acs_url, rid,
                         now + rng.uniform(0, 100))
        ok, _, key = sp.acs(resp, now + 120, "b1")
        good += ok and key == (tenant, idp.issuer, f"u{i}") \
            and sp.accounts[key]["email"] is not None
    report("legitimate SSO logins land on (tenant, issuer, subject) accounts",
           good == 20, f"{good}/20 across two tenants, emails kept only for verified domains")

    def fresh(tenant, idp, subject, email, **over):
        rid = sp.start_login(tenant, "b1")
        resp = idp.issue(subject, email, ["staff"], sp.entity_id, sp.acs_url, rid, now)
        resp["assertions"][0].update(over)
        if over:
            resp["signature"]["value"] = idp.key.sign(fed.canonical(resp["assertions"][0]))
        return resp

    rid = sp.start_login("acme", "b1")
    ceo = idp_a.issue("u-ceo", "ceo@acme.com", ["admins"], sp.entity_id, sp.acs_url, rid, now)
    sp.acs(copy.deepcopy(ceo), now, "b1")
    mine = fresh("acme", idp_a, "u-mal", "mal@acme.com")
    tampered = fresh("acme", idp_a, "u-t", "t@acme.com")
    tampered["assertions"][0]["groups"] = ["admins"]
    rid = sp.start_login("acme", "b1")
    other_idp = idp_b.issue("u-ceo", "ceo@acme.com", ["admins"], sp.entity_id, sp.acs_url, rid,
                            now)
    attacks = {
        "signature wrapping": fed.wrap_attack(mine, "u-ceo", "ceo@acme.com", ["admins"]),
        "tampered groups": tampered,
        "wrong audience": fresh("acme", idp_a, "u1", "a@acme.com", audience="https://other"),
        "wrong recipient": fresh("acme", idp_a, "u1", "a@acme.com", recipient="https://evil/acs"),
        "expired": fresh("acme", idp_a, "u1", "a@acme.com", not_on_or_after=now - 3600),
        "replayed": copy.deepcopy(ceo),
        "unsolicited": fresh("acme", idp_a, "u1", "a@acme.com", in_response_to="req-forged"),
        "another tenant's IdP": other_idp,
    }
    naive_ok = [name for name, r in attacks.items()
                if fed.naive_acs(sp, copy.deepcopy(r), now)[0]]
    rejected = {name: not sp.acs(copy.deepcopy(r), now, "b1")[0] for name, r in attacks.items()}
    report("safe ACS rejects every forged, misdirected, stale or replayed assertion",
           all(rejected.values()), ", ".join(k for k, v in rejected.items() if v))

    rid_m = sp.start_login("acme", "mallory-browser")
    own = idp_a.issue("u-mal", "mal@acme.com", ["staff"], sp.entity_id, sp.acs_url, rid_m, now)
    csrf_naive = fed.naive_acs(sp, copy.deepcopy(own), now)
    injected = sp.acs(copy.deepcopy(own), now, "victim-browser")
    rid_v = sp.start_login("acme", "victim-browser")
    junk = copy.deepcopy(own)
    junk["assertions"][0]["in_response_to"] = rid_v      # names the victim's request, unsigned
    burned = sp.acs(junk, now, "victim-browser")
    victim = idp_a.issue("u-v", "v@acme.com", ["staff"], sp.entity_id, sp.acs_url, rid_v, now)
    victim_ok = sp.acs(victim, now, "victim-browser")[0]
    mallory_ok = sp.acs(copy.deepcopy(own), now, "mallory-browser")[0]
    report("login CSRF: a response to another browser's request is rejected, and unsigned junk "
           "naming a pending request ID does not consume it",
           injected[1] == "InResponseTo belongs to another browser session"
           and burned[1] == "bad signature" and victim_ok and mallory_ok,
           f"injected: '{injected[1]}'; junk: '{burned[1]}'; both rightful logins then succeed")
    report("negative control: the naive ACS logs the victim's browser into the attacker's account",
           csrf_naive[0] and csrf_naive[2] == ("acme", idp_a.issuer, "u-mal"),
           "no InResponseTo check, so any valid response works in any browser")
    sp2, a2, b2 = fed.build_world(seed=5)
    rid = sp2.start_login("acme", "b1")
    sp2.acs(a2.issue("u-ceo", "ceo@acme.com", ["admins"], sp2.entity_id, sp2.acs_url, rid, now),
            now, "b1")
    rid = sp2.start_login("acme", "b2")
    mine2 = a2.issue("u-mal", "mal@acme.com", ["staff"], sp2.entity_id, sp2.acs_url, rid, now)
    xsw = fed.naive_acs(sp2, fed.wrap_attack(mine2, "u-ceo", "ceo@acme.com", ["admins"]), now)
    rid = sp2.start_login("mallory-inc", "b2")
    cross = fed.naive_acs(sp2, b2.issue("u-x", "ceo@acme.com", ["admins"], sp2.entity_id,
                                        sp2.acs_url, rid, now), now)
    target = ("acme", a2.issuer, "u-ceo")
    xsw_names = ("signature wrapping", "another tenant's IdP")
    report("negative control: the naive ACS logs attackers in as acme's CEO",
           xsw[2] == target and cross[2] == target,
           "signature wrapping AND an email claim from another tenant's IdP both succeed; "
           f"it also accepts: {', '.join(n for n in naive_ok if n not in xsw_names)}")
    report("home-realm discovery routes only verified domains",
           sp.discover("x@acme.com") == "acme" and sp.discover("x@mallory.io") == "mallory-inc"
           and "acme.com" in sp.tenants["mallory-inc"].claimed
           and "acme.com" not in sp.tenants["mallory-inc"].verified,
           "mallory-inc claimed acme.com without the DNS proof: ignored")
    scim = fed.lifecycle_simulation("scim", seed=3)
    jit = fed.lifecycle_simulation("jit", seed=3)
    report("SCIM deprovisioning: no orphans, access ends within the push delay",
           scim["orphans"] == 0 and scim["max_h"] <= 40 / 60 and scim["leavers"] > 50,
           f"{scim['leavers']} leavers, worst {scim['max_h'] * 60:.0f} min after termination")
    report("negative control: JIT-only provisioning leaves orphaned accounts with live access",
           jit["orphans"] == jit["leavers"] and jit["over_1h"] > 0.9 * jit["leavers"],
           f"{jit['orphans']} orphans, {jit['over_1h']} still in 1 h later "
           f"({jit['via_token']} via API tokens), worst {jit['max_h'] / 24:.0f} days")


def check_degraded():
    print("\n9. When the security plane fails: bounded staleness, rollover, KMS and CA outages")
    six = 6 * 3600.0
    closed = dg.verifier_outage(0, 0, False, six)
    swr = dg.verifier_outage(3600, 86400, False, six)
    opened = dg.verifier_outage(0, 0, True, six)
    report("JWKS outage: stale-if-error keeps verifying; no cache rejects every request",
           swr["rejected_legit"] == 0 and swr["forged_accepted"] == 0
           and closed["rejected_legit"] == closed["legit_in_outage"] > 0,
           f"6 h outage: {swr['rejected_legit']} vs {closed['rejected_legit']}/"
           f"{closed['legit_in_outage']} legit requests rejected")
    report("negative control: failing OPEN accepts forged tokens",
           opened["forged_accepted"] > 0, f"{opened['forged_accepted']} forgeries accepted")
    rows, ok = [], True
    for ttl, stale in ((60.0, 0.0), (60.0, 3600.0), (300.0, 900.0)):
        up = dg.revocation_staleness(ttl, stale, False, trials=100)
        down = dg.revocation_staleness(ttl, stale, True, trials=100)
        ok &= up <= ttl and down <= ttl + stale and (stale == 0 or down > ttl)
        rows.append(f"TTL {ttl:.0f}/stale {stale:.0f}: {up:.0f} s up, {down:.0f} s down")
    report("a revoked permission is honoured at most TTL (source up) or TTL + stale (down)",
           ok, "; ".join(rows))
    agree, cells = True, 0
    for lead in (0, 1800, 3600):
        for remove in (600, 3600, 7200):
            for refetch in (False, True):
                fails = dg.key_rollover(3600, lead, remove, 3600, refetch, verifiers=15)
                expect = (lead < 3600 and not refetch) or remove < 3600
                agree &= (fails > 0) == expect
                cells += 1
    report("key rollover fails iff (lead < cache TTL and no refetch) or removal < token life",
           agree, f"{cells} (lead, removal, refetch) cells, TTL 1 h, tokens 1 h")
    swr_k, ttl_k = dg.kms_outage(300, 6 * 3600), dg.kms_outage(3600, 0)
    none_k = dg.kms_outage(0, 0)
    report("KMS outage: DEK cache serves exactly the reads the log says it can",
           swr_k["served"] == swr_k["reference"] and ttl_k["served"] == ttl_k["reference"]
           and swr_k["served"] > 0.99 * swr_k["reads"] and ttl_k["served"] < 0.25 * ttl_k["reads"]
           and none_k["served"] == 0,
           f"4 h outage: stale-if-error {swr_k['served'] / swr_k['reads']:.1%}, TTL 1 h "
           f"{ttl_k['served'] / ttl_k['reads']:.1%}, no cache 0%")
    worst = 0.0
    for life in (1.0, 24.0, 2160.0):
        for frac in (0.25, 0.5, 0.75, 1.0, 1.5):
            for r in (0.5, 2 / 3):
                d = frac * life
                worst = max(worst, abs(dg.cert_expiry_fraction(d, life, r, fleet=4000)
                                       - dg.cert_expiry_formula(d, life, r)))
    report("CA outage: fleet expiry == max(0, D - (1 - r) L) / (r L)", worst < 0.03,
           f"30 (D, L, r) cells, worst |sim - formula| = {worst:.3f}")


def main():
    t0 = time.time()
    check_passwords()
    check_tokens()
    check_zanzibar()
    check_envelope()
    check_audit_log()
    check_abuse()
    check_rls()
    check_federation()
    check_degraded()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Security check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
