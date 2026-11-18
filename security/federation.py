"""
Enterprise identity for a B2B SaaS: federation (SAML 2.0 or OpenID Connect), one identity
provider (IdP) per tenant, and the account lifecycle (just-in-time vs SCIM provisioning).

A tenant's IdP signs a statement about a user ("this is alice, in group admins, for service
provider X, valid 5 minutes"); your service provider (SP) verifies it and logs the user in.
SAML carries it as an XML assertion signed with XML-DSig; OIDC as a JWT ID token. The
structure is the same, and so are the ways to get it wrong:

  IdP.issue()                a signed response: assertion elements with IDs, and a signature that
                             REFERENCES one element by ID (as XML-DSig does)
  naive_acs()                the assertion consumer service most real bugs lived in: it verifies
                             the referenced element, then reads the FIRST assertion (XML signature
                             wrapping, Somorovsky et al., USENIX Security 2012), and links accounts
                             by the email claim from any configured IdP
  ServiceProvider.acs()      exactly one assertion and it is the signed one; the issuer is the
                             IdP of the tenant this login started for; signature; THEN the
                             InResponseTo: a random 128-bit request ID bound to this browser's
                             session, consumed once; audience, recipient, expiry and a one-time
                             replay cache; accounts keyed by (tenant, issuer, subject), and email
                             domains only if verified
  ServiceProvider.discover() home-realm discovery: email domain -> tenant -> IdP, using only
                             domains the tenant proved it owns (a DNS TXT record)
  lifecycle_simulation()     a year of joiners and leavers: JIT (create on first login, never
                             delete) vs SCIM (the IdP pushes "active: false" within minutes)

Run:
    python security/federation.py
"""
from __future__ import annotations

import copy
import json
import math
import random
import secrets
from typing import Dict, List, Optional, Set, Tuple

from tokens import ToyRSA

Assertion = Dict[str, object]
Response = Dict[str, object]


def canonical(assertion: Assertion) -> bytes:
    """The bytes the signature covers (XML-DSig canonicalizes the referenced element)."""
    return json.dumps(assertion, sort_keys=True, separators=(",", ":")).encode()


class IdP:
    def __init__(self, issuer: str, seed: int) -> None:
        self.issuer = issuer
        self.key = ToyRSA.generate(512, seed=seed)
        self.counter = 0

    def issue(self, subject: str, email: str, groups: List[str], audience: str, recipient: str,
              in_response_to: str, now: float, ttl: float = 300.0) -> Response:
        self.counter += 1
        assertion: Assertion = {
            "id": f"_{self.issuer}-{self.counter}", "issuer": self.issuer, "subject": subject,
            "email": email, "groups": groups, "audience": audience, "recipient": recipient,
            "in_response_to": in_response_to, "not_on_or_after": now + ttl}
        return {"assertions": [assertion],
                "signature": {"ref": assertion["id"], "value": self.key.sign(canonical(assertion))}}


class Tenant:
    def __init__(self, name: str, idp: IdP) -> None:
        self.name, self.idp_issuer, self.idp_key = name, idp.issuer, idp.key
        self.claimed: Set[str] = set()
        self.verified: Set[str] = set()


class ServiceProvider:
    SKEW = 60.0

    def __init__(self, entity_id: str = "https://app.example.com",
                 acs_url: str = "https://app.example.com/sso/acs") -> None:
        self.entity_id, self.acs_url = entity_id, acs_url
        self.tenants: Dict[str, Tenant] = {}
        self.outstanding: Dict[str, Tuple[str, str]] = {}  # request id -> (tenant, session)
        self.seen: Dict[str, float] = {}               # assertion id -> expiry (replay cache)
        self.accounts: Dict[Tuple[str, str, str], Dict[str, object]] = {}

    # -------------------------------------------------------------- tenants and discovery

    def add_tenant(self, tenant: Tenant) -> None:
        self.tenants[tenant.name] = tenant

    def verify_domain(self, tenant: str, domain: str, txt_records: Dict[str, str]) -> bool:
        """The tenant proves ownership by publishing a token we gave it in DNS."""
        t = self.tenants[tenant]
        t.claimed.add(domain)
        if txt_records.get(domain) == f"app-verify={tenant}":
            t.verified.add(domain)
            return True
        return False

    def discover(self, email: str) -> Optional[str]:
        domain = email.rsplit("@", 1)[-1]
        owners = [n for n, t in self.tenants.items() if domain in t.verified]
        return owners[0] if len(owners) == 1 else None

    def start_login(self, tenant: str, session: str) -> str:
        """Begin SP-initiated SSO from the browser session `session` (its session cookie, or a
        value the SP also put in RelayState). The AuthnRequest ID is 128 random bits, so it can't
        be guessed, and it is bound to that session: a response is accepted only in the browser
        that asked for it. SAML IDs must not start with a digit, hence the underscore."""
        rid = "_" + secrets.token_hex(16)
        self.outstanding[rid] = (tenant, session)
        return rid

    # -------------------------------------------------------------- the safe ACS

    def acs(self, response: Response, now: float, session: str
            ) -> Tuple[bool, str, Optional[Tuple]]:
        """Validate a SAML-style response POSTed by the browser whose session is `session`;
        returns (ok, reason, account key or None). Order: exactly one assertion, the signed one;
        issuer = the IdP of the tenant the request ID was issued for; signature; only then
        consume InResponseTo, which must be THIS session's request (else login CSRF); audience,
        recipient, expiry, replay cache. README section 5, enterprise federation. Graded by
        security_check.py section 8: "legitimate SSO ...", "safe ACS rejects ...", "login CSRF"."""
        assertions = response.get("assertions", [])
        sig = response.get("signature", {})
        if len(assertions) != 1:
            return False, "exactly one assertion allowed", None
        a = assertions[0]
        if a.get("id") != sig.get("ref"):
            return False, "assertion is not the signed element", None
        rid = str(a.get("in_response_to"))
        pending = self.outstanding.get(rid)
        if pending is None:
            return False, "unsolicited or replayed InResponseTo", None
        tenant_name, started_in = pending
        tenant = self.tenants[tenant_name]
        if a.get("issuer") != tenant.idp_issuer:
            return False, "issuer is not this tenant's IdP", None
        if not tenant.idp_key.verify(canonical(a), sig.get("value", b"")):
            return False, "bad signature", None
        # Consume only now: forged or unsigned junk naming a victim's request ID can't burn it.
        if started_in != session:
            return False, "InResponseTo belongs to another browser session", None
        del self.outstanding[rid]
        if a.get("audience") != self.entity_id or a.get("recipient") != self.acs_url:
            return False, "wrong audience or recipient", None
        if now > float(a["not_on_or_after"]) + self.SKEW:
            return False, "expired", None
        self.seen = {k: v for k, v in self.seen.items() if v + self.SKEW >= now}
        if a["id"] in self.seen:
            return False, "replayed assertion", None
        self.seen[str(a["id"])] = float(a["not_on_or_after"])
        key = (tenant_name, tenant.idp_issuer, str(a["subject"]))
        domain = str(a["email"]).rsplit("@", 1)[-1]
        acct = self.accounts.setdefault(key, {"groups": [], "email": None})
        acct["groups"] = list(a["groups"])
        acct["email"] = a["email"] if domain in tenant.verified else None
        return True, "ok", key


def naive_acs(sp: ServiceProvider, response: Response, now: float
              ) -> Tuple[bool, str, Optional[Tuple]]:
    """Verifies whichever element the signature references, then trusts assertions[0]; links
    users to accounts by email across every tenant; no replay cache."""
    sig = response.get("signature", {})
    signed = [a for a in response.get("assertions", []) if a.get("id") == sig.get("ref")]
    if not signed:
        return False, "no signed element", None
    issuers = {t.idp_issuer: t for t in sp.tenants.values()}
    tenant = issuers.get(str(signed[0].get("issuer")))
    if tenant is None or not tenant.idp_key.verify(canonical(signed[0]), sig.get("value", b"")):
        return False, "bad signature", None
    a = response["assertions"][0]                       # BUG: not necessarily the signed one
    if a.get("audience") != sp.entity_id or now > float(a["not_on_or_after"]) + sp.SKEW:
        return False, "wrong audience or expired", None
    for key, acct in sp.accounts.items():               # BUG: link by email, any tenant
        if acct.get("email") == a.get("email"):
            return True, "ok", key
    return True, "ok", (tenant.name, tenant.idp_issuer, str(a["subject"]))


def wrap_attack(signed_response: Response, subject: str, email: str,
                groups: List[str]) -> Response:
    """XML signature wrapping: keep the genuine signed assertion (so the signature still
    verifies), and put a forged one first, where a naive SP reads."""
    evil = copy.deepcopy(signed_response)
    forged = dict(evil["assertions"][0])
    forged.update(id="_evil", subject=subject, email=email, groups=groups)
    evil["assertions"] = [forged] + evil["assertions"]
    return evil


# ----------------------------------------------------------------------------- lifecycle


def lifecycle_simulation(mode: str, seed: int = 0, employees: int = 1000, days: int = 365,
                         attrition: float = 0.15, session_days: float = 30.0,
                         token_share: float = 0.2, token_days: float = 365.0,
                         scim_delay_min: float = 40.0) -> Dict[str, float]:
    """A tenant with `employees` people, `attrition` of them leaving per year (replaced by
    joiners). App users (70%) sign in via SSO on ~60% of days; an app session ends after
    `session_days` without use (an idle timeout), and a leaver stops using the app, so their last
    session dies `session_days` after their last sign-in. (A leaver who keeps using a SLIDING
    session would extend it forever: sliding sessions also need an absolute maximum lifetime.)
    `token_share` of app users mint a personal API token valid
    `token_days`. On termination HR disables the person in the IdP immediately.
      jit:  the app creates an account at first sign-in and never hears about leavers
      scim: the IdP pushes active=false within `scim_delay_min` minutes; the app disables the
            account, revokes its sessions and API tokens
    Returns orphaned accounts, leavers still able to get in more than 1 h after leaving (and how
    many through an API token), and post-termination access in hours."""
    rng = random.Random(seed)
    people: List[Dict[str, float]] = []

    def hire(t: float) -> None:
        people.append({"start": t, "end": math.inf, "app": rng.random() < 0.7,
                       "token": rng.random() < token_share, "account": 0.0, "last_login": -1.0,
                       "token_at": -1.0})

    for _ in range(employees):
        hire(-rng.uniform(30, 1000))
    rate = attrition / 365.0
    for day in range(days):
        for p in list(people):
            if p["end"] == math.inf and rng.random() < rate:
                p["end"] = day + rng.random()
                hire(p["end"] + rng.uniform(1, 14))
        for p in people:
            t = day + rng.uniform(0.35, 0.7)
            if p["app"] and p["start"] <= t < p["end"] and rng.random() < 0.6:
                p["account"] = 1.0                    # JIT: created at first sign-in
                p["last_login"] = t
                if p["token"] and p["token_at"] < 0:
                    p["token_at"] = t
        if mode == "scim":
            for p in people:
                if p["app"] and p["start"] <= day:
                    p["account"] = 1.0                  # SCIM: provisioned before first sign-in
    leavers = [p for p in people if p["end"] < days and p["account"] > 0]
    access, orphans = [], 0
    for p in leavers:
        if mode == "scim":
            cut = p["end"] + rng.uniform(0, scim_delay_min) / 1440.0
            access.append((cut - p["end"]) * 24.0)
            continue
        orphans += 1
        until = p["end"]
        if p["last_login"] >= 0:
            until = max(until, p["last_login"] + session_days)
        if p["token_at"] >= 0:
            until = max(until, p["token_at"] + token_days)
        access.append(max(0.0, min(until, days) - p["end"]) * 24.0)
    over_1h = sum(1 for h in access if h > 1.0)
    via_token = sum(1 for p in leavers if mode == "jit" and p["token_at"] >= 0)
    return {"leavers": len(leavers), "orphans": orphans, "over_1h": over_1h,
            "via_token": via_token,
            "mean_h": sum(access) / max(1, len(access)), "max_h": max(access, default=0.0)}


# ----------------------------------------------------------------------------- demo


def build_world(seed: int = 1) -> Tuple[ServiceProvider, IdP, IdP]:
    sp = ServiceProvider()
    idp_a, idp_b = IdP("https://idp.acme.example", seed), IdP("https://idp.mallory.example",
                                                              seed + 1)
    for name, idp, domain in (("acme", idp_a, "acme.com"), ("mallory-inc", idp_b, "mallory.io")):
        sp.add_tenant(Tenant(name, idp))
        sp.verify_domain(name, domain, {domain: f"app-verify={name}"})
    sp.verify_domain("mallory-inc", "acme.com", {})     # claims acme.com, cannot prove it
    return sp, idp_a, idp_b


def _demo() -> None:
    sp, idp_a, idp_b = build_world()
    now = 1_700_000_000.0
    print("1. Home-realm discovery from verified domains")
    for email in ("ceo@acme.com", "eve@mallory.io", "x@unknown.org"):
        print(f"   {email:16s} -> {sp.discover(email)}")

    print("\n2. A legitimate SP-initiated login, then four attacks")
    rid = sp.start_login("acme", session="ceo-browser")
    resp = idp_a.issue("u-ceo", "ceo@acme.com", ["admins"], sp.entity_id, sp.acs_url, rid, now)
    print("   ceo login:          ", sp.acs(copy.deepcopy(resp), now, "ceo-browser"))
    rid = sp.start_login("acme", session="mallory-browser")
    mine = idp_a.issue("u-mallory", "mallory@acme.com", ["staff"], sp.entity_id, sp.acs_url,
                       rid, now)
    evil = wrap_attack(mine, "u-ceo", "ceo@acme.com", ["admins"])
    print("   signature wrapping: naive", naive_acs(sp, evil, now)[1:],
          "| safe", sp.acs(evil, now, "mallory-browser")[:2])
    rid = sp.start_login("mallory-inc", session="mallory-browser")
    cross = idp_b.issue("u-x", "ceo@acme.com", ["admins"], sp.entity_id, sp.acs_url, rid, now)
    print("   other tenant's IdP: naive", naive_acs(sp, cross, now)[1:],
          "| safe", sp.acs(copy.deepcopy(cross), now, "mallory-browser"))
    print("   replay of the ceo response: safe",
          sp.acs(copy.deepcopy(resp), now + 5, "ceo-browser")[:2])
    rid = sp.start_login("acme", session="mallory-browser")
    own = idp_a.issue("u-mallory", "mallory@acme.com", ["staff"], sp.entity_id, sp.acs_url,
                      rid, now)
    print("   login CSRF (mallory's own response auto-posted from the CEO's browser): naive",
          naive_acs(sp, own, now)[1:],
          "| safe", sp.acs(copy.deepcopy(own), now, "ceo-browser")[:2])

    print("\n3. One year, 1,000 employees, 15% attrition: JIT vs SCIM (mean of 10 seeds)")
    for mode in ("jit", "scim"):
        runs = [lifecycle_simulation(mode, seed=s) for s in range(10)]
        avg = {k: sum(r[k] for r in runs) / len(runs) for k in runs[0]}
        print(f"   {mode:4s}: {avg['leavers']:.0f} leavers with accounts, {avg['orphans']:.0f} "
              f"orphaned, {avg['over_1h']:.0f} still able to get in 1 h after leaving "
              f"({avg['via_token']:.0f} via API tokens); "
              f"mean {avg['mean_h']:.1f} h, worst {max(r['max_h'] for r in runs):.1f} h")


if __name__ == "__main__":
    _demo()
