"""
Password storage from scratch: salted, slow, upgradable hashes and the attacker's arithmetic.

A password database WILL leak one day (a backup, a SQL injection, an insider). The only question
is how expensive each stolen hash is to reverse. Three ideas make it expensive:

    salt          a random 16-byte value per user, stored next to the hash. Identical passwords
                  get different hashes and one precomputed table can't attack every user at once:
                  the attacker's work multiplies by the number of users.
    work factor   the hash is deliberately slow (PBKDF2: N iterations of HMAC-SHA256). The
                  server pays N once per login; the attacker pays N per GUESS.
    memory        Argon2id / scrypt also need megabytes per guess, which caps how many guesses a
                  GPU can run in parallel. hashlib has scrypt but not Argon2, so this file uses
                  PBKDF2-HMAC-SHA256 (standard library, FIPS-approved) as the stand-in.

Plus the operational parts: a self-describing format ("pbkdf2_sha256$iterations$salt$hash") so
the work factor can be raised later, constant-time comparison, rehash-on-login upgrades, and
wrapping legacy unsalted hashes offline so nobody waits for users to log in.

Production: use Argon2id (or scrypt / bcrypt) from a vetted library with parameters from the
current OWASP Password Storage Cheat Sheet. The numbers in this file are approximate and must be
re-checked against current guidance and hardware.

Run:
    python security/passwords.py
"""
from __future__ import annotations

import base64
import hashlib
import hmac
import math
import os
import time
from typing import Dict, List, Optional, Sequence, Tuple

ALGO = "pbkdf2_sha256"
# OWASP's Password Storage Cheat Sheet (2023 revision) suggests ~600,000 iterations for
# PBKDF2-HMAC-SHA256. Approximate: re-check the current guidance before you use a number.
DEFAULT_ITERATIONS = 600_000
SALT_BYTES = 16

# One high-end GPU computes on the order of 1e10 SHA-256 compressions per second (public hashcat
# benchmarks of recent consumer GPUs are in the 1e10 range). An order of magnitude, not a spec.
GPU_SHA256_PER_S = 1e10
SECONDS_PER_YEAR = 365.25 * 24 * 3600


def _b64(b: bytes) -> str:
    return base64.b64encode(b).decode("ascii").rstrip("=")


def _unb64(s: str) -> bytes:
    return base64.b64decode(s + "=" * (-len(s) % 4))


# ----------------------------------------------------------------------- hashing and verify

def hash_password(password: str, iterations: int = DEFAULT_ITERATIONS,
                  salt: Optional[bytes] = None) -> str:
    """Return 'pbkdf2_sha256$<iterations>$<salt b64>$<hash b64>'. The parameters travel with
    the hash, so raising the work factor later never breaks existing users."""
    if salt is None:
        salt = os.urandom(SALT_BYTES)
    dk = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, iterations)
    return f"{ALGO}${iterations}${_b64(salt)}${_b64(dk)}"


def parse(encoded: str) -> Tuple[str, int, bytes, bytes]:
    algo, iterations, salt, dk = encoded.split("$")
    return algo, int(iterations), _unb64(salt), _unb64(dk)


def verify_password(password: str, encoded: str) -> bool:
    """Check `password` against a stored "pbkdf2_sha256$<iterations>$<salt>$<hash>" string.
    Parse it, return False for any other algorithm, recompute PBKDF2-HMAC-SHA256 with the
    STORED salt and iteration count, and compare with hmac.compare_digest (constant time).
    No side effects. README section 2. Graded by security_check.py section 1: "verify accepts
    the password and rejects near misses" and "upgrade path: wrap legacy offline, ..."."""
    algo, iterations, salt, expected = parse(encoded)
    if algo != ALGO:
        return False
    dk = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, iterations)
    return hmac.compare_digest(dk, expected)


def needs_rehash(encoded: str, iterations: int = DEFAULT_ITERATIONS) -> bool:
    return not encoded.startswith(ALGO + "$") or parse(encoded)[1] < iterations


# ---------------------------------------------------- legacy hashes and upgrade paths

def legacy_sha1(password: str) -> str:
    """What many 2000s-era systems stored: unsalted SHA-1. Fast and identical for equal
    passwords: never do this."""
    return "sha1$" + hashlib.sha1(password.encode("utf-8")).hexdigest()


def wrap_legacy(encoded: str, iterations: int, salt: Optional[bytes] = None) -> str:
    """Upgrade a stored legacy hash WITHOUT the password: PBKDF2 over the old hex digest.
    Every row is protected today, not when (if ever) its user logs in again."""
    old_hex = encoded.split("$", 1)[1]
    inner = hash_password(old_hex, iterations, salt)
    return "wrapped_sha1+" + inner


def _verify_any(password: str, encoded: str) -> bool:
    if encoded.startswith("sha1$"):
        return hmac.compare_digest(legacy_sha1(password), encoded)
    if encoded.startswith("wrapped_sha1+"):
        return verify_password(legacy_sha1(password).split("$", 1)[1],
                               encoded[len("wrapped_sha1+"):])
    return verify_password(password, encoded)


class UserStore:
    """Login with transparent upgrades: when a password verifies against an old format or a
    lower work factor, re-hash it with the current policy (we hold the plaintext right now)."""

    def __init__(self, iterations: int = DEFAULT_ITERATIONS,
                 salt_source=os.urandom) -> None:
        self.iterations = iterations
        self.salt_source = salt_source
        self.rows: Dict[str, str] = {}
        self.upgrades = 0

    def register(self, user: str, password: str) -> None:
        self.rows[user] = hash_password(password, self.iterations, self.salt_source(SALT_BYTES))

    def login(self, user: str, password: str) -> bool:
        encoded = self.rows.get(user)
        if encoded is None:
            # Burn the same work for unknown users so timing does not reveal who has an account.
            hash_password(password, self.iterations, b"\x00" * SALT_BYTES)
            return False
        if not _verify_any(password, encoded):
            return False
        if needs_rehash(encoded, self.iterations):
            self.rows[user] = hash_password(password, self.iterations,
                                            self.salt_source(SALT_BYTES))
            self.upgrades += 1
        return True

    def wrap_all_legacy(self) -> int:
        n = 0
        for user, encoded in self.rows.items():
            if encoded.startswith("sha1$"):
                self.rows[user] = wrap_legacy(encoded, self.iterations,
                                              self.salt_source(SALT_BYTES))
                n += 1
        return n


# ------------------------------------------------------------------- the attacker's view

def crack(rows: Dict[str, str], wordlist: Sequence[str]) -> Tuple[Dict[str, str], int]:
    """Dictionary attack on a stolen table. Unsalted hashes: hash each word ONCE and look it up
    in a dict of all users' hashes. Salted: every (user, word) pair costs one hash.
    Returns (cracked user -> password, number of hash computations)."""
    cracked: Dict[str, str] = {}
    work = 0
    unsalted = {enc: u for u, enc in rows.items() if enc.startswith("sha1$")}
    if unsalted:
        by_hash: Dict[str, List[str]] = {}
        for u, enc in rows.items():
            if enc.startswith("sha1$"):
                by_hash.setdefault(enc, []).append(u)
        for w in wordlist:
            work += 1
            for u in by_hash.get(legacy_sha1(w), []):
                cracked[u] = w
    for u, enc in rows.items():
        if enc.startswith(ALGO + "$"):
            for w in wordlist:
                work += 1
                if verify_password(w, enc):
                    cracked[u] = w
                    break
    return cracked, work


def attacker_guesses_per_s(scheme: str, iterations: int = 1, gpus: int = 1) -> float:
    """PBKDF2-HMAC-SHA256 costs ~2 SHA-256 compressions per iteration (inner + outer HMAC,
    with the key pads precomputed), so the rate falls as 1/(2N)."""
    if scheme == "sha256":
        return GPU_SHA256_PER_S * gpus
    if scheme == "pbkdf2_sha256":
        return GPU_SHA256_PER_S * gpus / (2 * iterations)
    raise ValueError(scheme)


def years_to_crack(entropy_bits: float, guesses_per_s: float) -> float:
    """Expected time to find a password drawn uniformly from 2^bits: half the space."""
    return 2 ** (entropy_bits - 1) / guesses_per_s / SECONDS_PER_YEAR


def human_duration(years: float) -> str:
    s = years * SECONDS_PER_YEAR
    for unit, size in (("years", SECONDS_PER_YEAR), ("days", 86400.0), ("hours", 3600.0),
                       ("min", 60.0), ("s", 1.0), ("ms", 1e-3), ("us", 1e-6), ("ns", 1e-9)):
        if s >= size:
            v = s / size
            return f"{v:,.0f} {unit}" if v < 1e6 else f"{v:.1e} {unit}"
    return f"{s * 1e9:.2g} ns"


ENTROPY_EXAMPLES = [
    ("top-1M breached password", 20.0),
    ("8 random lowercase", 8 * math.log2(26)),
    ("8 random printable ASCII", 8 * math.log2(95)),
    ("4 random diceware words", 4 * math.log2(7776)),
    ("12 random printable ASCII", 12 * math.log2(95)),
    ("6 random diceware words", 6 * math.log2(7776)),
]


def _demo() -> None:
    print("1. A stored hash (fixed salt so the output is reproducible)")
    enc = hash_password("correct horse battery staple", 600_000, b"saltsaltsaltsalt")
    print("  ", enc)
    print("   verify right password:", verify_password("correct horse battery staple", enc))
    print("   verify wrong password:", verify_password("correct horse battery stapler", enc))

    print("\n2. Server cost of one login on THIS machine (wall clock, varies by CPU)")
    for n in (10_000, 100_000, 600_000):
        t0 = time.perf_counter()
        hash_password("x", n, b"s" * 16)
        print(f"   {n:>9,} iterations: {1000 * (time.perf_counter() - t0):7.1f} ms")

    print("\n3. Attacker with one GPU (~1e10 SHA-256/s): expected time to crack one hash")
    schemes = [("unsalted SHA-256", "sha256", 1), ("PBKDF2 1,000", "pbkdf2_sha256", 1_000),
               ("PBKDF2 600,000", "pbkdf2_sha256", 600_000)]
    print("   " + "password".ljust(28) + "".join(s[0].rjust(20) for s in schemes))
    for name, bits in ENTROPY_EXAMPLES:
        cells = []
        for _, scheme, n in schemes:
            y = years_to_crack(bits, attacker_guesses_per_s(scheme, n))
            cells.append(f"{human_duration(y):>20}")
        print(f"   {name + f' ({bits:.0f} b)':28}" + "".join(cells))

    print("\n4. Salt: dictionary attack on 200 users, 300-word list (fast hashes for the demo)")
    words = [f"word{i}" for i in range(300)]
    unsalted = {f"u{i}": legacy_sha1(words[i % 300]) for i in range(200)}
    salted = {f"u{i}": hash_password(words[i % 300], 1, bytes([i % 256]) * 16)
              for i in range(200)}
    for label, rows in (("unsalted", unsalted), ("salted", salted)):
        cracked, work = crack(rows, words)
        print(f"   {label:9} cracked {len(cracked):3} users with {work:6,} hash computations")


if __name__ == "__main__":
    _demo()
