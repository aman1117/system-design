"""
Tokens from scratch: JWT-style signed tokens, key rotation, refresh-token rotation with reuse
detection, replay guards, and the classic verifier bugs as runnable negative controls.

A signed token lets any service check "who is this and what may they do" WITHOUT a database
lookup: the issuer signs claims (sub, aud, iss, exp, scope), the verifier checks the signature
and the claims. That buys latency and availability and costs you revocation: a signed token is
valid until it expires, whatever happens to the user. Hence: short-lived access tokens (minutes)
plus a long-lived refresh token kept server-side, rotated on every use, with reuse detection.

    header.payload.signature        each part base64url; signature over "header.payload"
    HS256                           HMAC-SHA256 with a shared secret: whoever verifies can mint
    RS256                           RSA signature: verify with the public key, mint with the
                                    private key only (here a TOY RSA: educational, never real)
    kid                             key id in the header: lets you rotate keys without a flag day

What the verifier must do (RFC 8725, JWT Best Current Practices), each tested in the check:
    pin the algorithm per key (the token never chooses), constant-time signature compare,
    check exp / nbf with small leeway, check iss, check aud, reject unknown kids, accept a
    retired kid only during its grace window.

Run:
    python security/tokens.py
"""
from __future__ import annotations

import base64
import hashlib
import heapq
import hmac
import json
import random
from typing import Dict, List, Optional, Tuple


def b64url(b: bytes) -> str:
    return base64.urlsafe_b64encode(b).decode("ascii").rstrip("=")


def unb64url(s: str) -> bytes:
    return base64.urlsafe_b64decode(s + "=" * (-len(s) % 4))


def _json(obj) -> bytes:
    return json.dumps(obj, separators=(",", ":"), sort_keys=True).encode()


# ------------------------------------------------------------------------- toy RSA (sign)

def _is_probable_prime(n: int, rng: random.Random, rounds: int = 24) -> bool:
    if n < 2:
        return False
    for p in (2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37):
        if n % p == 0:
            return n == p
    d, s = n - 1, 0
    while d % 2 == 0:
        d //= 2
        s += 1
    for _ in range(rounds):
        x = pow(rng.randrange(2, n - 1), d, n)
        if x in (1, n - 1):
            continue
        for _ in range(s - 1):
            x = pow(x, 2, n)
            if x == n - 1:
                break
        else:
            return False
    return True


class ToyRSA:
    """Textbook RSA with PKCS#1-v1.5-shaped padding of a SHA-256 digest. EDUCATIONAL ONLY: keys
    come from a seeded non-cryptographic RNG and there is no DigestInfo or side-channel care.
    Use a vetted library (Ed25519, ECDSA P-256 or RSA-PSS) in production."""

    E = 65537

    def __init__(self, n: int, d: int) -> None:
        self.n, self.d = n, d
        self.k = (n.bit_length() + 7) // 8

    @classmethod
    def generate(cls, bits: int = 1024, seed: int = 0) -> "ToyRSA":
        rng = random.Random(seed)

        def prime(b: int) -> int:
            while True:
                c = rng.getrandbits(b) | (1 << (b - 1)) | 1
                if (c - 1) % cls.E and _is_probable_prime(c, rng):
                    return c
        p, q = prime(bits // 2), prime(bits // 2)
        n, phi = p * q, (p - 1) * (q - 1)
        return cls(n, pow(cls.E, -1, phi))

    def _encode(self, msg: bytes) -> int:
        digest = hashlib.sha256(msg).digest()
        em = b"\x00\x01" + b"\xff" * (self.k - len(digest) - 3) + b"\x00" + digest
        return int.from_bytes(em, "big")

    def sign(self, msg: bytes) -> bytes:
        return pow(self._encode(msg), self.d, self.n).to_bytes(self.k, "big")

    def verify(self, msg: bytes, sig: bytes) -> bool:
        if len(sig) != self.k:
            return False
        return pow(int.from_bytes(sig, "big"), self.E, self.n) == self._encode(msg)

    def public_pem(self) -> bytes:
        """What a JWKS endpoint or a config file publishes. Public: anyone may read it."""
        return (b"-----BEGIN TOY RSA PUBLIC KEY-----\n" + format(self.n, "x").encode()
                + b"\n-----END TOY RSA PUBLIC KEY-----\n")


# ----------------------------------------------------------------------- keys and rotation

class Key:
    def __init__(self, kid: str, alg: str, secret: bytes = b"",
                 rsa: Optional[ToyRSA] = None) -> None:
        if alg not in ("HS256", "RS256"):
            raise ValueError(alg)
        self.kid, self.alg, self.secret, self.rsa = kid, alg, secret, rsa
        self.verify_until: Optional[float] = None      # None = no end date (active key)

    def sign(self, msg: bytes) -> bytes:
        if self.alg == "HS256":
            return hmac.new(self.secret, msg, hashlib.sha256).digest()
        return self.rsa.sign(msg)

    def verify(self, msg: bytes, sig: bytes) -> bool:
        if self.alg == "HS256":
            return hmac.compare_digest(hmac.new(self.secret, msg, hashlib.sha256).digest(), sig)
        return self.rsa.verify(msg, sig)

    def material(self) -> bytes:
        """What a naive library would treat as 'the key' for this kid."""
        return self.secret if self.alg == "HS256" else self.rsa.public_pem()


class KeyRing:
    """kid -> Key. One active signing key; retired keys still verify until verify_until, which
    must be >= the longest lifetime of a token they signed (else users get logged out)."""

    def __init__(self, first: Key) -> None:
        self.keys: Dict[str, Key] = {first.kid: first}
        self.active = first.kid

    def rotate(self, new: Key, now: float, grace: float) -> None:
        self.keys[self.active].verify_until = now + grace
        self.keys[new.kid] = new
        self.active = new.kid

    def lookup(self, kid: str, now: float) -> Optional[Key]:
        key = self.keys.get(kid)
        if key is None or (key.verify_until is not None and now > key.verify_until):
            return None
        return key


def issue(ring: KeyRing, claims: Dict, kid: Optional[str] = None) -> str:
    key = ring.keys[kid or ring.active]
    header = {"alg": key.alg, "kid": key.kid, "typ": "JWT"}
    signing_input = b64url(_json(header)) + "." + b64url(_json(claims))
    return signing_input + "." + b64url(key.sign(signing_input.encode()))


def access_claims(sub: str, aud: str, now: float, ttl: float = 900,
                  iss: str = "https://auth.example.com", scope: str = "read") -> Dict:
    return {"iss": iss, "sub": sub, "aud": aud, "iat": int(now), "nbf": int(now),
            "exp": int(now + ttl), "scope": scope}


def verify(token: str, ring: KeyRing, now: float, audience: str,
           issuer: str = "https://auth.example.com", leeway: float = 30) -> Tuple[bool, str]:
    """The verifier you want. Returns (ok, reason). Order matters: nothing in the token is
    trusted until the signature has been checked with a key and algorithm WE chose: look up the
    kid in `ring` (active or in its grace window), require header alg == that key's alg, verify
    the signature, then iss, aud, exp and nbf (with `leeway`). README section 3. Graded by
    security_check.py section 2: "valid HS256/RS256 tokens verify; ...", "expired / nbf / aud /
    iss / unknown kid each rejected ...", "pinned algorithm per kid rejects both forgeries"."""
    try:
        h64, p64, s64 = token.split(".")
        header = json.loads(unb64url(h64))
        sig = unb64url(s64)
    except (ValueError, json.JSONDecodeError):
        return False, "malformed"
    key = ring.lookup(header.get("kid", ""), now)
    if key is None:
        return False, "unknown or retired kid"
    if header.get("alg") != key.alg:
        return False, "alg does not match the key"
    if not key.verify((h64 + "." + p64).encode(), sig):
        return False, "bad signature"
    claims = json.loads(unb64url(p64))
    if claims.get("iss") != issuer:
        return False, "wrong issuer"
    aud = claims.get("aud")
    if audience not in (aud if isinstance(aud, list) else [aud]):
        return False, "wrong audience"
    if now > claims.get("exp", 0) + leeway:
        return False, "expired"
    if now + leeway < claims.get("nbf", 0):
        return False, "not yet valid"
    return True, "ok"


def naive_verify(token: str, ring: KeyRing, now: float) -> Tuple[bool, str]:
    """The verifier from the 2015 JWT library bugs, kept as a negative control:
    trusts header.alg, treats the kid's key material as an HMAC secret for HS256, accepts
    alg=none, compares with ==, checks exp but never aud or iss."""
    h64, p64, s64 = token.split(".")
    header = json.loads(unb64url(h64))
    claims = json.loads(unb64url(p64))
    alg = header.get("alg")
    signing_input = (h64 + "." + p64).encode()
    if alg == "none":
        ok = True
    else:
        key = ring.keys.get(header.get("kid", ""))
        if key is None:
            return False, "unknown kid"
        if alg == "HS256":
            ok = hmac.new(key.material(), signing_input, hashlib.sha256).digest() \
                == unb64url(s64)
        elif alg == "RS256" and key.rsa is not None:
            ok = key.rsa.verify(signing_input, unb64url(s64))
        else:
            ok = False
    if not ok:
        return False, "bad signature"
    if now > claims.get("exp", 0):
        return False, "expired"
    return True, "ok"


def forge_alg_none(claims: Dict, kid: str = "") -> str:
    return b64url(_json({"alg": "none", "kid": kid, "typ": "JWT"})) + "." + \
        b64url(_json(claims)) + "."


def forge_key_confusion(public_pem: bytes, claims: Dict, kid: str) -> str:
    """Sign with HS256 using the server's PUBLIC RSA key as the HMAC secret."""
    signing_input = b64url(_json({"alg": "HS256", "kid": kid, "typ": "JWT"})) + "." + \
        b64url(_json(claims))
    sig = hmac.new(public_pem, signing_input.encode(), hashlib.sha256).digest()
    return signing_input + "." + b64url(sig)


# --------------------------------------------------------- timing leak of an early-exit ==

def leaky_compare(a: bytes, b: bytes) -> Tuple[bool, int]:
    steps = 0
    for x, y in zip(a, b):
        steps += 1
        if x != y:
            return False, steps
    return len(a) == len(b), steps + 1


def constant_compare(a: bytes, b: bytes) -> Tuple[bool, int]:
    diff = len(a) ^ len(b)
    for x, y in zip(a, b):
        diff |= x ^ y
    return diff == 0, len(a) + 1


def recover_mac_by_timing(oracle, length: int = 32) -> Tuple[bytes, int]:
    """Byte by byte: try all 256 values, keep the one the oracle takes longest to reject.
    `oracle(candidate) -> steps`. Returns (recovered, queries)."""
    known, queries = b"", 0
    for i in range(length):
        best, best_steps = 0, -1
        for v in range(256):
            cand = known + bytes([v]) + b"\x00" * (length - i - 1)
            steps = oracle(cand)
            queries += 1
            if steps > best_steps:
                best, best_steps = v, steps
        known += bytes([best])
    return known, queries


# ------------------------------------------------------- refresh tokens: rotate + detect reuse

class RefreshTokenService:
    """Server-side refresh tokens grouped in families (one per login). With rotation every
    refresh returns a NEW token and marks the old one used. With reuse detection, presenting a
    used token means two parties hold the same family (one is a thief): revoke the family."""

    def __init__(self, rotate: bool = True, detect_reuse: bool = True,
                 family_ttl: float = 30 * 86400, seed: int = 0) -> None:
        self.rotate, self.detect_reuse, self.family_ttl = rotate, detect_reuse, family_ttl
        self.rng = random.Random(seed)
        self.tokens: Dict[str, Tuple[str, bool]] = {}           # token -> (family, used)
        self.families: Dict[str, Tuple[str, float, bool]] = {}  # family -> (user, exp, revoked)
        self.revocations = 0

    def _new_token(self, family: str) -> str:
        tok = f"rt_{self.rng.getrandbits(128):032x}"
        self.tokens[tok] = (family, False)
        return tok

    def login(self, user: str, now: float) -> str:
        family = f"fam_{self.rng.getrandbits(64):016x}"
        self.families[family] = (user, now + self.family_ttl, False)
        return self._new_token(family)

    def refresh(self, token: str, now: float) -> Tuple[str, Optional[str]]:
        """Returns (status, new refresh token). Status: ok, unknown, expired, revoked,
        reuse_detected (family revoked now), used (rotation without reuse detection)."""
        if token not in self.tokens:
            return "unknown", None
        family, used = self.tokens[token]
        user, exp, revoked = self.families[family]
        if revoked:
            return "revoked", None
        if now > exp:
            return "expired", None
        if used:
            if self.detect_reuse:
                self.families[family] = (user, exp, True)
                self.revocations += 1
                return "reuse_detected", None
            return "used", None
        if not self.rotate:
            return "ok", token
        self.tokens[token] = (family, True)
        return "ok", self._new_token(family)


def theft_simulation(mode: str, seed: int, interval: float = 900.0, access_ttl: float = 900.0,
                     horizon: float = 7 * 86400.0) -> float:
    """A thief copies the victim's refresh token at a random moment of their working day and
    refreshes every `interval` around the clock; the victim refreshes every `interval` while
    online (09:00-17:00) and logs in again when refresh fails. Returns hours of attacker access.
    mode: static (no rotation), rotate (no reuse detection), rotate+reuse."""
    rng = random.Random(seed)
    svc = RefreshTokenService(rotate=(mode != "static"), detect_reuse=(mode == "rotate+reuse"),
                              seed=seed)
    day = 86400.0
    victim_tok = svc.login("victim", 9 * 3600.0)
    t_steal = 9 * 3600.0 + rng.uniform(0, 8 * 3600.0)

    def online(t: float) -> bool:
        return 9 * 3600.0 <= t % day < 17 * 3600.0

    events: List[Tuple[float, str]] = []
    t = 9 * 3600.0 + interval
    while t < t_steal:                         # the victim's refreshes before the theft
        _, victim_tok = svc.refresh(victim_tok, t)
        t += interval
    stolen = victim_tok
    phase = t - t_steal                        # victim's next refresh is at t
    lag = rng.uniform(0, 60)                   # the thief starts within a minute
    for k in range(int(horizon / interval) + 2):
        events.append((t_steal + lag + k * interval, "thief"))
        events.append((t_steal + phase + k * interval, "victim"))
    events.sort()
    thief_tok: Optional[str] = stolen
    access_until, access = t_steal + access_ttl, 0.0
    last = t_steal
    for when, who in events:
        if when > t_steal + horizon:
            break
        if who == "victim":
            if not online(when):
                continue
            status, new = svc.refresh(victim_tok, when)
            victim_tok = new if status == "ok" else svc.login("victim", when)
        elif thief_tok is not None:
            status, new = svc.refresh(thief_tok, when)
            access += max(0.0, min(access_until, when) - last)
            last = when
            if status == "ok":
                thief_tok, access_until = new, when + access_ttl
            else:
                thief_tok = None
    end = min(access_until, t_steal + horizon)
    access += max(0.0, end - last)
    return access / 3600.0


def revocation_exposure(ttl: float, revoke_times: List[float]) -> float:
    """Tokens are issued every `ttl` seconds (a client refreshing on expiry); a revocation at
    time r leaves the current token usable until its exp. Mean remaining validity."""
    return sum(ttl - (r % ttl) for r in revoke_times) / len(revoke_times)


# --------------------------------------------------------------------- replay protection

class ReplayGuard:
    """Accept a signed request once: |now - ts| <= window AND nonce never seen. Nonces only
    need remembering for `window` seconds, because older timestamps are rejected anyway, so
    memory is bounded by (request rate x 2 x window)."""

    def __init__(self, window: float = 300.0) -> None:
        self.window = window
        self.seen: Dict[str, float] = {}
        self.expiry: List[Tuple[float, str]] = []
        self.peak = 0

    def accept(self, nonce: str, ts: float, now: float) -> Tuple[bool, str]:
        while self.expiry and self.expiry[0][0] < now - self.window:
            _, old = heapq.heappop(self.expiry)
            self.seen.pop(old, None)
        if abs(now - ts) > self.window:
            return False, "stale"
        if nonce in self.seen:
            return False, "replay"
        self.seen[nonce] = ts
        heapq.heappush(self.expiry, (max(ts, now), nonce))
        self.peak = max(self.peak, len(self.seen))
        return True, "ok"


def _demo() -> None:
    now = 1_700_000_000.0
    ring = KeyRing(Key("k1", "HS256", secret=b"k1-secret-0123456789abcdef"))
    tok = issue(ring, access_claims("alice", "billing", now))
    print("1. A token (HS256):\n  ", tok[:70] + "...")
    for label, args in (("valid", (tok, "billing", now)), ("wrong audience", (tok, "admin", now)),
                        ("expired", (tok, "billing", now + 3600))):
        print(f"   verify {label:15}: {verify(args[0], ring, args[2], args[1])}")

    print("\n2. Rotation with a 1-hour grace window")
    ring.rotate(Key("k2", "HS256", secret=b"k2-secret-fedcba9876543210"), now, grace=3600)
    print("   old-kid token, 10 min later:", verify(tok, ring, now + 600, "billing"))
    print("   old-kid token, 2 h later:   ", verify(tok, ring, now + 7200, "billing"))

    rsa = ToyRSA.generate(1024, seed=7)
    ring_rs = KeyRing(Key("rs1", "RS256", rsa=rsa))
    evil = access_claims("mallory", "billing", now, scope="admin")
    print("\n3. Forgeries against an RS256 service")
    for label, forged in (("alg=none", forge_alg_none(evil, "rs1")),
                          ("HS256 with public key", forge_key_confusion(rsa.public_pem(), evil,
                                                                        "rs1"))):
        print(f"   {label:22} naive: {naive_verify(forged, ring_rs, now)}  "
              f"ours: {verify(forged, ring_rs, now, 'billing')}")

    print("\n4. A stolen refresh token: hours of attacker access over 7 days (200 seeds)")
    for mode in ("static", "rotate", "rotate+reuse"):
        hours = [theft_simulation(mode, s) for s in range(200)]
        print(f"   {mode:13} mean {sum(hours) / len(hours):6.1f} h   max {max(hours):6.1f} h")


if __name__ == "__main__":
    _demo()
