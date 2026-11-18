"""
Abuse at the login form: a credential-stuffing simulation with layered defences, and the
k-anonymity range query that lets you check passwords against a breach corpus without sending
them anywhere.

Credential stuffing: an attacker replays (email, password) pairs leaked from SOME OTHER site,
counting on password reuse. It is not brute force: each account is tried about once, from
thousands of IPs, so the defences people reach for first behave very differently:

    per-account lockout   useless against stuffing (one try per account) and a DoS lever
    per-IP rate limit     stops a 100-IP botnet, not 20,000 residential proxies
    breached-password     forces users whose password is in a known breach to change it, so
    check (k-anonymity)   the stolen pair stops working before the attacker arrives
    risk-based challenge  a site-wide failure-ratio alarm turns on CAPTCHA / step-up for logins
                          from unrecognised devices
    MFA                   a correct password is no longer enough

The k-anonymity range API (the Pwned Passwords design): the client sends the first 5 hex chars
of SHA-1(password) (20 bits), the server returns every suffix in that bucket, the client
compares locally. The server learns only which of 2^20 buckets, each holding many hashes.

All attacker and user parameters below are MODEL ASSUMPTIONS chosen to be plausible, not
measurements of any real site. The point is the relative effect of each layer.

Run:
    python security/abuse.py
"""
from __future__ import annotations

import collections
import hashlib
import random
from typing import Deque, Dict, Iterable, List, Set, Tuple


# ------------------------------------------------------------- k-anonymity breach lookups

def sha1_hex(password: str) -> str:
    return hashlib.sha1(password.encode("utf-8")).hexdigest().upper()


class PwnedRangeServer:
    """Stores SHA-1 hashes bucketed by prefix; answers range queries; logs what it sees."""

    def __init__(self, passwords: Iterable[str], prefix_len: int = 5) -> None:
        self.prefix_len = prefix_len
        self.buckets: Dict[str, Dict[str, int]] = collections.defaultdict(dict)
        for pw in passwords:
            h = sha1_hex(pw)
            bucket = self.buckets[h[:prefix_len]]
            bucket[h[prefix_len:]] = bucket.get(h[prefix_len:], 0) + 1
        self.seen_queries: List[str] = []

    def range(self, prefix: str) -> Dict[str, int]:
        self.seen_queries.append(prefix)
        return self.buckets.get(prefix, {})

    def bucket_sizes(self) -> List[int]:
        return [len(b) for b in self.buckets.values()]


def is_breached(password: str, server: PwnedRangeServer) -> bool:
    """Client side: only the prefix leaves the machine; the comparison happens locally."""
    h = sha1_hex(password)
    return h[server.prefix_len:] in server.range(h[:server.prefix_len])


def expected_bucket_size(corpus_size: int, prefix_hex: int = 5) -> float:
    return corpus_size / 16 ** prefix_hex


# ------------------------------------------------------------- credential-stuffing model

ATTACK_HOURS = 6.0
IP_FAIL_LIMIT = 10               # failed logins per IP per hour before the IP is blocked
ACCOUNT_FAIL_LIMIT = 5           # failed logins per account per hour before lockout
ALARM_WINDOW_S = 300.0
ALARM_RATIO = 0.30               # site-wide failure ratio that turns on challenges
CAPTCHA_SOLVE = 0.30             # fraction of challenges the attacker's tooling passes
MFA_ENROLLED = 0.50
KNOWN_DEVICE = 0.90              # legit logins that present a recognised device cookie


class World:
    def __init__(self, seed: int, n_users: int = 50_000, combo: int = 60_000,
                 reuse: float = 0.02, corpus_coverage: float = 0.8) -> None:
        rng = random.Random(seed)
        self.passwords: Dict[int, str] = {}
        self.mfa: Set[int] = set()
        corpus: List[str] = [f"leaked-noise-{i}" for i in range(50_000)]
        common = [f"Summer{y}!" for y in range(2000, 2030)] + ["123456", "password1"]
        corpus += common
        for u in range(n_users):
            self.passwords[u] = (rng.choice(common) if rng.random() < 0.1
                                 else f"unique-{seed}-{u}-{rng.getrandbits(40)}")
            if rng.random() < MFA_ENROLLED:
                self.mfa.add(u)
        targets = rng.sample(range(n_users), combo // 2)
        self.combos: List[Tuple[int, str]] = []
        for u in targets:
            if rng.random() < reuse:             # the user reused the leaked password here
                pw = f"breached-{seed}-{u}"
                self.passwords[u] = pw
                if rng.random() < corpus_coverage:
                    corpus.append(pw)
            else:
                pw = f"other-site-{u}-{rng.getrandbits(32)}"
            self.combos.append((u, pw))
        for i in range(combo - len(self.combos)):
            self.combos.append((n_users + i, f"x-{i}"))  # emails with no account here
        rng.shuffle(self.combos)
        self.corpus = corpus
        self.n_users = n_users

    def valid_pairs(self) -> int:
        return sum(1 for u, pw in self.combos if self.passwords.get(u) == pw)


def credential_stuffing(defences: Set[str], botnet_ips: int, seed: int = 0,
                        n_users: int = 50_000, combo: int = 60_000) -> Dict[str, float]:
    """Simulate a 6-hour attack plus normal logins. Returns counters: compromised accounts,
    attacker attempts that reached the (expensive) password hash, legit users blocked, legit
    users challenged, forced password resets."""
    world = World(seed, n_users=n_users, combo=combo)
    rng = random.Random(seed + 1)
    forced_resets = 0
    if "breach_check" in defences:
        server = PwnedRangeServer(world.corpus)
        for u in range(world.n_users):
            if is_breached(world.passwords[u], server):
                world.passwords[u] = f"reset-{u}-{rng.getrandbits(32)}"
                forced_resets += 1

    horizon = ATTACK_HOURS * 3600
    events: List[Tuple[float, str, int, str, str, bool]] = []
    for u, pw in world.combos:
        events.append((rng.uniform(0, horizon), "attacker", u, pw,
                       f"bot{rng.randrange(botnet_ips)}", False))
    nat_ips = [f"corp-nat-{i}" for i in range(20)]
    for u in rng.sample(range(world.n_users), world.n_users // 4):
        t = rng.uniform(0, horizon)
        ip = rng.choice(nat_ips) if rng.random() < 0.05 else f"home-{u}"
        device = rng.random() < KNOWN_DEVICE
        if rng.random() < 0.08:                  # a typo first
            events.append((t, "legit", u, "typo", ip, device))
            t += 10
        events.append((t, "legit", u, world.passwords[u], ip, device))
    events.sort(key=lambda e: e[0])

    ip_fails: Dict[str, Deque[float]] = collections.defaultdict(collections.deque)
    acct_fails: Dict[int, Deque[float]] = collections.defaultdict(collections.deque)
    recent: Deque[Tuple[float, bool]] = collections.deque()
    recent_failures = 0
    out = collections.Counter()
    blocked_users: Set[int] = set()
    challenged_users: Set[int] = set()

    def recent_fail(dq: Deque[float], now: float, window: float) -> int:
        while dq and dq[0] < now - window:
            dq.popleft()
        return len(dq)

    for t, who, u, pw, ip, device in events:
        while recent and recent[0][0] < t - ALARM_WINDOW_S:
            recent_failures -= recent.popleft()[1]
        if "ip_limit" in defences and recent_fail(ip_fails[ip], t, 3600) >= IP_FAIL_LIMIT:
            if who == "legit":
                blocked_users.add(u)
            continue
        if "account_lockout" in defences and \
                recent_fail(acct_fails[u], t, 3600) >= ACCOUNT_FAIL_LIMIT:
            if who == "legit":
                blocked_users.add(u)
            continue
        alarm = len(recent) >= 50 and recent_failures / len(recent) > ALARM_RATIO
        if "challenge" in defences and alarm and not device:
            if who == "legit":
                challenged_users.add(u)
            elif rng.random() > CAPTCHA_SOLVE:
                continue
        if who == "attacker":
            out["hash_computations"] += 1
        ok = world.passwords.get(u) == pw
        if ok and "mfa" in defences and u in world.mfa and not device:
            ok = who == "legit"                  # the thief has no second factor
        recent.append((t, not ok))
        recent_failures += not ok
        if not ok:
            ip_fails[ip].append(t)
            acct_fails[u].append(t)
        elif who == "attacker":
            out["compromised"] += 1
    out["legit_blocked"] = len(blocked_users)
    out["legit_challenged"] = len(challenged_users)
    out["forced_resets"] = forced_resets
    out["valid_pairs"] = world.valid_pairs()
    return dict(out)


LAYERS = [
    ("none", set()),
    ("account lockout", {"account_lockout"}),
    ("+ per-IP limit", {"account_lockout", "ip_limit"}),
    ("+ breach check", {"account_lockout", "ip_limit", "breach_check"}),
    ("+ challenge", {"account_lockout", "ip_limit", "breach_check", "challenge"}),
    ("+ MFA (50% enrolled)", {"account_lockout", "ip_limit", "breach_check", "challenge",
                              "mfa"}),
]


def _demo() -> None:
    corpus = [f"pw{i}" for i in range(200_000)]
    server = PwnedRangeServer(corpus, prefix_len=3)
    sizes = server.bucket_sizes()
    print("1. k-anonymity range queries (200,000 hashes, 3-hex prefixes = 4,096 buckets)")
    print(f"   bucket size min {min(sizes)}  mean {sum(sizes) / len(sizes):.1f}  max {max(sizes)}")
    print("   is 'pw123' breached?", is_breached("pw123", server),
          " is 'tr0ub4dor&3x' breached?", is_breached("tr0ub4dor&3x", server))
    print("   what the server saw:", server.seen_queries)
    print(f"   with ~1e9 hashes and 5-hex prefixes: ~{expected_bucket_size(1e9):.0f} per bucket")

    print("\n2. Credential stuffing: 60,000 leaked pairs in 6 h against 50,000 accounts")
    for ips in (100, 20_000):
        print(f"   botnet of {ips:,} IPs")
        print("   " + "defences".ljust(24) + "compromised  reached hash  legit blocked"
              "  legit challenged  forced resets")
        for label, d in LAYERS:
            r = credential_stuffing(d, ips)
            print(f"   {label:24}{r.get('compromised', 0):11}  {r.get('hash_computations', 0):12,}"
                  f"  {r['legit_blocked']:13}  {r['legit_challenged']:16}"
                  f"  {r['forced_resets']:13}")


if __name__ == "__main__":
    _demo()
