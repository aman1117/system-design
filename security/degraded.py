"""
When the security plane fails: what each request does while the identity provider, its JWKS
endpoint, the authorization service, the KMS or the certificate authority is down, and how a
cache with BOUNDED staleness turns a dependency outage into a non-event without turning
revocation into a suggestion.

  Cache                       per-key TTL cache with an optional stale-if-error window: a fresh
                              entry is used; an expired one is refreshed; if the refresh fails
                              (outage) the entry is still used until TTL + stale; then the
                              caller must fail closed (reject) or fail open (allow unverified)
  verifier_outage(...)        token verification against a JWKS endpoint with an outage:
                              legitimate requests rejected, forged tokens accepted
  revocation_staleness(...)   the price: a revoked permission or key is honoured at most
                              TTL + stale after the change, and at most TTL while the source is up
  key_rollover(...)           JWKS key rotation: when may the issuer sign with the new key, and
                              when may it unpublish the old one? (fails iff lead < TTL without
                              refetch-on-unknown-kid, or removal < token lifetime)
  kms_outage(...)             reads during a KMS outage succeed iff the object's data key is still
                              usable in the DEK cache; checked against a direct count
  cert_expiry_fraction(...)   CA outage of D hours, certificates of lifetime L renewed at r L:
                              simulated fleet vs the closed form max(0, D - (1 - r) L) / (r L)

Run:
    python security/degraded.py
"""
from __future__ import annotations

import bisect
import random
from typing import Callable, Dict, List, Optional, Tuple


class Cache:
    """fetch(key, now) returns a value or raises ConnectionError while the source is down."""

    def __init__(self, fetch: Callable[[str, float], object], ttl: float, stale: float = 0.0
                 ) -> None:
        self.fetch, self.ttl, self.stale = fetch, ttl, stale
        self.entries: Dict[str, Tuple[object, float]] = {}

    def get(self, key: str, now: float, force: bool = False) -> Tuple[Optional[object], str]:
        hit = self.entries.get(key)
        if hit is not None and now - hit[1] < self.ttl and not force:
            return hit[0], "fresh"
        try:
            value = self.fetch(key, now)
            self.entries[key] = (value, now)
            return value, "refreshed"
        except ConnectionError:
            if hit is not None and now - hit[1] < self.ttl + self.stale:
                return hit[0], "stale"
            return None, "miss"


def outage_source(start: float, length: float, value: Callable[[float], object]
                  ) -> Callable[[str, float], object]:
    def fetch(_key: str, now: float) -> object:
        if start <= now < start + length:
            raise ConnectionError("dependency down")
        return value(now)
    return fetch


# ----------------------------------------------------------------------------- JWKS outage


def verifier_outage(ttl: float, stale: float, fail_open: bool, outage_len: float,
                    start: float = 5400.0, horizon: float = 3 * 86400.0, rate: float = 0.05,
                    forged_share: float = 0.01, seed: int = 0) -> Dict[str, float]:
    """One verifier, requests at `rate`/s, an IdP JWKS outage [start, start + outage_len).
    Each request carries a token signed with the published key, or (forged_share) a forgery.
    ttl = 0 means fetch the JWKS on every request. The default start falls half an hour after
    a 1-hour cache's last refresh: the average case."""
    rng = random.Random(seed)
    cache = Cache(outage_source(start, outage_len, lambda now: {"k1"}), ttl, stale)
    t = 0.0
    out = {"requests": 0, "legit_in_outage": 0, "rejected_legit": 0, "forged_accepted": 0,
           "served_stale": 0}
    while t < horizon:
        t += rng.expovariate(rate)
        forged = rng.random() < forged_share
        keys, how = cache.get("jwks", t)
        out["requests"] += 1
        out["legit_in_outage"] += (start <= t < start + outage_len) and not forged
        out["served_stale"] += how == "stale"
        if keys is None:
            accepted = fail_open                       # cannot verify: the policy decides
        else:
            accepted = not forged                      # a forgery fails the signature check
        out["rejected_legit"] += (not accepted) and not forged
        out["forged_accepted"] += accepted and forged
    return out


# ----------------------------------------------------------------------------- staleness


def revocation_staleness(ttl: float, stale: float, outage: bool, trials: int = 300,
                         seed: int = 0) -> float:
    """A permission is revoked at a random time r; if `outage`, the authorization service goes
    down at r for 10 x (ttl + stale). A caller checks every 10 s. Returns the worst delay between
    r and the last time the cached 'allow' was still used."""
    rng = random.Random(seed)
    worst = 0.0
    for _ in range(trials):
        r = rng.uniform(1000, 5000)
        down = 10 * (ttl + stale) if outage else 0.0
        cache = Cache(outage_source(r, down, lambda now, r=r: now < r), ttl, stale)
        t, last_allow = rng.uniform(0, 10), 0.0
        while t < r + down + ttl + stale + 100:
            allowed, _ = cache.get("doc:42#viewer@bob", t)
            if allowed:
                last_allow = t
            t += 10
        worst = max(worst, last_allow - r)
    return worst


# ----------------------------------------------------------------------------- key rollover


def key_rollover(ttl: float, lead: float, remove_after: float, token_ttl: float,
                 refetch_unknown: bool, verifiers: int = 40, seed: int = 0) -> int:
    """At t=0 the issuer publishes k2 next to k1; at t=lead it signs with k2; at
    t=lead+remove_after it unpublishes k1. Verifiers cache the JWKS for `ttl` (random phase),
    see one token a minute, each issued uniformly within the last token_ttl. Returns the
    number of valid tokens rejected."""
    rng = random.Random(seed)

    def jwks(now: float) -> set:
        keys = {"k2"} if now >= 0 else {"k1"}
        if now < lead + remove_after:
            keys.add("k1")
        return keys

    failures = 0
    for _ in range(verifiers):
        cache = Cache(lambda _k, now: jwks(now), ttl)
        phase = rng.uniform(-ttl, 0)
        cache.entries["jwks"] = (jwks(phase), phase)
        t = 0.0
        while t < lead + remove_after + token_ttl + 2 * ttl:
            issued = t - rng.uniform(0, token_ttl)
            kid = "k2" if issued >= lead else "k1"
            keys, _ = cache.get("jwks", t)
            if kid not in keys and refetch_unknown:
                keys, _ = cache.get("jwks", t, force=True)
            failures += kid not in keys
            t += 60
    return failures


# ----------------------------------------------------------------------------- KMS outage


def kms_outage(ttl: float, stale: float, outage_len: float = 4 * 3600.0, objects: int = 2000,
               rate: float = 5.0, start: Optional[float] = None, seed: int = 0
               ) -> Dict[str, float]:
    """Reads of Zipf-popular objects need the unwrapped data key (DEK), cached per object. The
    KMS is down for `outage_len` from `start`. Returns reads during the outage, how many were
    served, and a reference count from the request log: reads whose object's DEK was last
    unwrapped less than TTL + stale earlier. By default the outage starts half a TTL after the
    hot keys' refresh (they were all first read near t = 0): the average case."""
    rng = random.Random(seed)
    start = 6 * 3600.0 + ttl / 2 if start is None else start
    weights = [1 / (i + 1) ** 1.1 for i in range(objects)]
    cum, acc = [], 0.0
    for w in weights:
        acc += w
        cum.append(acc)
    cache = Cache(outage_source(start, outage_len, lambda now: "dek"), ttl, stale)
    t, ok, total, ref_ok = 0.0, 0, 0, 0
    last_fetch: Dict[str, float] = {}
    while t < start + outage_len:
        t += rng.expovariate(rate)
        key = f"obj{bisect.bisect_left(cum, rng.random() * acc)}"
        dek, how = cache.get(key, t)
        if how == "refreshed":
            last_fetch[key] = t
        if start <= t < start + outage_len:
            total += 1
            ok += dek is not None
            f = last_fetch.get(key)
            ref_ok += f is not None and t - f < ttl + stale
    return {"reads": total, "served": ok, "reference": ref_ok}


# ----------------------------------------------------------------------------- CA outage


def cert_expiry_formula(outage_h: float, lifetime_h: float, renew_at: float) -> float:
    return min(1.0, max(0.0, outage_h - (1 - renew_at) * lifetime_h) / (renew_at * lifetime_h))


def cert_expiry_fraction(outage_h: float, lifetime_h: float, renew_at: float = 0.5,
                         fleet: int = 20_000, seed: int = 0) -> float:
    """Each workload renews when its certificate reaches renew_at x lifetime and retries until
    the CA answers. The CA is down for [0, outage_h). Phases are uniform. Fraction of the fleet
    whose certificate expires during the outage."""
    rng = random.Random(seed)
    period = renew_at * lifetime_h
    expired = 0
    for _ in range(fleet):
        renew = rng.uniform(0, period)                    # next renewal attempt
        if renew < outage_h and renew + (1 - renew_at) * lifetime_h < outage_h:
            expired += 1
    return expired / fleet


def _demo() -> None:
    print("1. IdP JWKS endpoint down for 6 hours (a verifier at 0.05 requests/s, 1% forgeries)")
    for name, ttl, stale, fail_open in (
            ("no cache, fail closed", 0.0, 0.0, False),
            ("no cache, fail OPEN", 0.0, 0.0, True),
            ("TTL 1 h, fail closed", 3600.0, 0.0, False),
            ("TTL 1 h + stale-if-error 24 h", 3600.0, 86400.0, False)):
        r = verifier_outage(ttl, stale, fail_open, 6 * 3600.0)
        print(f"   {name:31s} legit rejected {r['rejected_legit']:4d}/{r['legit_in_outage']:4d} in the "
              f"outage, forged accepted {r['forged_accepted']}, served stale {r['served_stale']}")

    print("\n2. The price: how long a revoked permission is still honoured (worst of 300)")
    for ttl, stale in ((60.0, 0.0), (60.0, 3600.0)):
        print(f"   TTL {ttl:.0f} s, stale {stale:.0f} s: source up {revocation_staleness(ttl, stale, False):5.0f} s,"
              f" source down {revocation_staleness(ttl, stale, True):5.0f} s (bound {ttl + stale:.0f})")

    print("\n3. JWKS rotation, verifier cache 1 h, tokens live 1 h: rejected valid tokens")
    for lead, remove, refetch in ((0, 7200, False), (0, 7200, True), (3600, 7200, False),
                                  (3600, 600, False)):
        print(f"   sign with k2 after {lead / 60:3.0f} min, unpublish k1 {remove / 60:3.0f} min later,"
              f" refetch on unknown kid {str(refetch):5s}: "
              f"{key_rollover(3600, lead, remove, 3600, refetch)}")

    print("\n4. KMS down 4 hours; DEK cache in front (5 reads/s over 2,000 Zipf objects)")
    for ttl, stale in ((300.0, 0.0), (3600.0, 0.0), (300.0, 6 * 3600.0)):
        r = kms_outage(ttl, stale)
        print(f"   DEK TTL {ttl / 60:3.0f} min, stale {stale / 3600:.0f} h: {r['served'] / r['reads']:6.1%}"
              f" of {r['reads']:,} reads served")

    print("\n5. CA outage vs certificate lifetime (renew at 50% of lifetime): fleet expired")
    for life in (1.0, 24.0, 24.0 * 90):
        row = ", ".join(f"{d:g} h: {cert_expiry_fraction(d, life):.1%}"
                        for d in (0.25, 0.75, 6, 18, 72))
        print(f"   lifetime {life:6g} h -> {row}")


if __name__ == "__main__":
    _demo()
