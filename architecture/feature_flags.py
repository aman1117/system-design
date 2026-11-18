"""
Feature flags and dynamic configuration, from scratch.

What it builds:
  - bucket(salt, unit_id): deterministic, consistent bucketing. SHA-256 of "salt.unit_id",
    top 53 bits / 2^53 -> a number in [0, 1) that is the same for that (flag, user) pair on
    every machine, in every process and in every language that has SHA-256.
  - Flag + evaluate(): kill switch first, then targeting rules in order (first match wins),
    then a percentage rollout: ON iff bucket < percent / 100. The bucket never changes and
    the threshold only grows, so raising 5% -> 20% adds users and never removes one.
  - Per-flag salts make two flags' cohorts independent. Without a salt every 10% flag lands
    on the SAME 10% of users (`unsalted_bucket`, the negative control), and every
    experiment on them is confounded with every other.
  - validate(): config is code. A payload is checked (types, ranges, known operators, unique
    salts, a size limit) BEFORE any evaluator sees it.
  - ConfigServer / FlagClient: poll-based distribution with last-known-good (LKG) caching:
    the client keeps serving its last valid config when the control plane is down or
    publishes garbage, persists it to local disk, and boots from disk when the server is
    unreachable. NaiveClient applies whatever arrives and boots with compiled-in defaults.
  - propagation_delays(): how long a kill switch takes to reach N clients, poll vs push.

Key idea: a flag separates deploy (ship the code dark) from release (turn it on, for whom,
when), so a release becomes a fast, reversible, measurable config change. That config
change needs the same validation and staged rollout as code, because it is code.

Run:
    python architecture/feature_flags.py
"""
from __future__ import annotations

import hashlib
import json
import math
import random
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Sequence, Set, Tuple

Context = Dict[str, object]
BucketFn = Callable[[str, str], float]

# ---------------------------------------------------------------- bucketing


def bucket(salt: str, unit_id: str) -> float:
    """Uniform in [0, 1). Only 53 bits: a float can't hold 64, and (2^64 - 1) / 2^64
    rounds to exactly 1.0, a bucket no rollout below 100% could ever exclude."""
    digest = hashlib.sha256(f"{salt}.{unit_id}".encode()).digest()
    return (int.from_bytes(digest[:8], "big") >> 11) / float(1 << 53)


def unsalted_bucket(salt: str, unit_id: str) -> float:
    """Negative control: ignores the flag, so all flags share one ordering of users."""
    return bucket("", unit_id)


def sum_of_chars_bucket(salt: str, unit_id: str) -> float:
    """Negative control: a 'hash' that is deterministic but far from uniform."""
    return (sum(f"{salt}.{unit_id}".encode()) % 1000) / 1000.0


def rerolled_bucket(salt: str, unit_id: str, percent: float) -> float:
    """Negative control: the stage is part of the hash, so each stage re-rolls everyone."""
    return bucket(f"{salt}@{percent:g}", unit_id)


def in_rollout(salt: str, unit_id: str, percent: float, reroll: bool = False) -> bool:
    b = rerolled_bucket(salt, unit_id, percent) if reroll else bucket(salt, unit_id)
    return b < percent / 100.0


# ---------------------------------------------------------------- flags and evaluation

OPS = ("in", "not_in", "gte", "lt")


@dataclass(frozen=True)
class Rule:
    attribute: str
    op: str
    values: Tuple
    serve: bool

    def matches(self, ctx: Context) -> bool:
        v = ctx.get(self.attribute)
        if v is None:
            return False
        if self.op == "in":
            return v in self.values
        if self.op == "not_in":
            return v not in self.values
        if self.op == "gte":
            return v >= self.values[0]
        return v < self.values[0]


@dataclass
class Flag:
    key: str
    salt: str
    percent: float = 0.0
    rules: List[Rule] = field(default_factory=list)
    killed: bool = False
    unit: str = "user_id"


def evaluate(flag: Flag, ctx: Context, bucket_fn: BucketFn = bucket) -> Tuple[bool, str]:
    """Kill switch > targeting rules (first match) > percentage rollout. Returns the
    decision and the reason, which belongs in the exposure log of an experiment."""
    if flag.killed:
        return False, "kill switch"
    for i, rule in enumerate(flag.rules):
        if rule.matches(ctx):
            return rule.serve, f"rule {i}"
    unit = ctx.get(flag.unit)
    if unit is None:
        return False, "no unit id"
    return bucket_fn(flag.salt, str(unit)) < flag.percent / 100.0, "rollout"


# ---------------------------------------------------------------- config as code

MAX_FLAGS = 200


def validate(payload: object) -> List[str]:
    """Every reason to refuse this payload; [] means it is safe to apply."""
    if not isinstance(payload, dict):
        return ["payload is not an object"]
    errors = []
    if not isinstance(payload.get("version"), int):
        errors.append("version must be an integer")
    flags = payload.get("flags")
    if not isinstance(flags, dict):
        return errors + ["flags must be an object"]
    if len(flags) > MAX_FLAGS:
        errors.append(f"{len(flags)} flags > limit {MAX_FLAGS}")
    salts: Set[str] = set()
    for key, f in flags.items():
        if not isinstance(f, dict):
            errors.append(f"{key}: not an object")
            continue
        salt, pct = f.get("salt"), f.get("percent")
        if not isinstance(salt, str) or not salt:
            errors.append(f"{key}: salt must be a non-empty string")
        elif salt in salts:
            errors.append(f"{key}: salt reused (cohorts would be correlated)")
        else:
            salts.add(salt)
        if isinstance(pct, bool) or not isinstance(pct, (int, float)) or not 0 <= pct <= 100:
            errors.append(f"{key}: percent must be a number in [0, 100], got {pct!r}")
        if not isinstance(f.get("killed", False), bool):
            errors.append(f"{key}: killed must be a boolean")
        for i, r in enumerate(f.get("rules", [])):
            if not isinstance(r, dict) or r.get("op") not in OPS \
                    or not isinstance(r.get("attribute"), str) \
                    or not isinstance(r.get("values"), list) or not r["values"] \
                    or not isinstance(r.get("serve"), bool):
                errors.append(f"{key}: rule {i} malformed")
    return errors


def parse(payload: dict) -> Dict[str, Flag]:
    return {key: Flag(key, f["salt"], f["percent"],
                      [Rule(r["attribute"], r["op"], tuple(r["values"]), r["serve"])
                       for r in f.get("rules", [])],
                      f.get("killed", False), f.get("unit", "user_id"))
            for key, f in payload["flags"].items()}


# ---------------------------------------------------------------- distribution and LKG


class Unavailable(Exception):
    pass


class ConfigServer:
    """The control plane: an ordered list of published payloads (JSON text, as on the
    wire) and the minutes during which it is down."""

    def __init__(self) -> None:
        self.published: List[Tuple[float, str]] = []
        self.outages: List[Tuple[float, float]] = []

    def publish(self, at: float, payload: dict) -> None:
        self.published.append((at, json.dumps(payload)))

    def fetch(self, now: float) -> str:
        if any(a <= now < b for a, b in self.outages):
            raise Unavailable("control plane down")
        live = [text for at, text in self.published if at <= now]
        if not live:
            raise Unavailable("nothing published yet")
        return live[-1]


class FlagClient:
    """In-process SDK: validate, then apply, then persist as last-known-good."""

    def __init__(self, server: ConfigServer, disk: Dict[str, str]) -> None:
        self.server, self.disk = server, disk
        self.flags: Dict[str, Flag] = {}
        self.version: object = "defaults"
        self.rejected = 0

    def boot(self, now: float) -> None:
        try:
            self.poll(now)
        except Unavailable:
            if "lkg" in self.disk:
                self._apply(json.loads(self.disk["lkg"]), self.disk["lkg"])

    def poll(self, now: float) -> None:
        text = self.server.fetch(now)
        try:
            payload = json.loads(text)
        except ValueError:
            payload = None
        if validate(payload):
            self.rejected += 1
            return
        if self.version == "defaults" or payload["version"] > self.version:
            self._apply(payload, text)

    def _apply(self, payload: dict, text: str) -> None:
        self.flags, self.version = parse(payload), payload["version"]
        self.disk["lkg"] = text

    def is_on(self, key: str, ctx: Context) -> bool:
        flag = self.flags.get(key)
        return evaluate(flag, ctx)[0] if flag else False


class NaiveClient:
    """Negative control: the same evaluator, but it applies whatever arrives without
    validating, keeps nothing on disk, and boots with compiled-in defaults (every flag off)
    when the server is unreachable."""

    def __init__(self, server: ConfigServer, disk: Dict[str, str]) -> None:
        self.server = server
        self.flags: Dict[str, Flag] = {}
        self.version: object = "defaults"
        self.rejected = 0

    def boot(self, now: float) -> None:
        try:
            self.poll(now)
        except Unavailable:
            self.flags, self.version = {}, "defaults"

    def poll(self, now: float) -> None:
        payload = json.loads(self.server.fetch(now))
        self.flags, self.version = parse(payload), payload["version"]

    def is_on(self, key: str, ctx: Context) -> bool:
        flag = self.flags.get(key)
        return evaluate(flag, ctx)[0] if flag else False


def scenario_server() -> Tuple[ConfigServer, Set[object], float]:
    """Minute 0: 5%; 20: 20%; 40: a generator bug publishes percent = null (like 'blank
    fields'); 60: fixed, 50%; 70-100: control plane down, with a fleet restart at 80;
    110: kill switch. Returns the server, the valid versions and the kill time."""
    def cfg(version, percent, killed=False):
        return {"version": version, "flags": {
            "new_checkout": {"salt": "nc-7f3a", "percent": percent, "killed": killed,
                             "rules": [{"attribute": "employee", "op": "in",
                                        "values": [True], "serve": True}]},
            "search_v2": {"salt": "s2-91bc", "percent": 100}}}
    server = ConfigServer()
    server.publish(0, cfg(1, 5))
    server.publish(20, cfg(2, 20))
    server.publish(40, cfg(3, None))
    server.publish(60, cfg(4, 50))
    server.publish(110, cfg(5, 50, killed=True))
    server.outages.append((70, 100))
    return server, {1, 2, 4, 5}, 110.0


def run_fleet(client_cls, n_clients: int = 20, requests_per_min: int = 50,
              minutes: int = 130, restart_at: int = 80, seed: int = 0) -> Dict[str, float]:
    """Each client polls once a minute at its own phase and serves requests every minute.
    Counts requests that raise, requests decided by compiled-in defaults although a valid
    config exists, and minutes until every client honours the kill switch."""
    rng = random.Random(seed)
    server, valid, kill_at = scenario_server()
    disks = [dict() for _ in range(n_clients)]
    phases = [rng.random() for _ in range(n_clients)]
    clients = [client_cls(server, disks[i]) for i in range(n_clients)]
    for i, c in enumerate(clients):
        c.boot(phases[i] * 0.01)
    out = {"requests": 0, "errors": 0, "defaults": 0, "invalid": 0, "rejected": 0,
           "kill_latency": float("nan")}
    killed_everywhere = None
    for minute in range(minutes):
        for i, c in enumerate(clients):
            t = minute + phases[i]
            if minute == restart_at:
                out["rejected"] += c.rejected
                clients[i] = c = client_cls(server, disks[i])
                c.boot(t)
            else:
                try:
                    c.poll(t)
                except Unavailable:
                    pass
            for _ in range(requests_per_min):
                ctx = {"user_id": f"u{rng.randrange(100_000)}", "employee": rng.random() < 0.01}
                out["requests"] += 1
                try:
                    c.is_on("new_checkout", ctx)
                except (TypeError, KeyError):
                    out["errors"] += 1
                if c.version == "defaults":
                    out["defaults"] += 1
                elif c.version not in valid:
                    out["invalid"] += 1
        if killed_everywhere is None and minute >= kill_at and \
                all(c.version == 5 for c in clients):
            killed_everywhere = minute + 1
    out["rejected"] += sum(c.rejected for c in clients)
    if killed_everywhere is not None:
        out["kill_latency"] = killed_everywhere - kill_at
    return out


# ---------------------------------------------------------------- propagation


def propagation_delays(n: int, mode: str, poll_s: float = 30.0, seed: int = 0,
                       disconnected: float = 0.02, reconnect_s: float = 120.0) -> List[float]:
    """Seconds until each of n clients applies a change published at t = 0.
    poll: the next poll is uniform in [0, P) after the change, plus a fetch (~50 ms).
    push: a streamed update (~200 ms through a fan-out tree); a disconnected client learns
    on reconnect, uniform in [0, reconnect_s). push+poll: the disconnected ones also keep
    polling every P as a backstop, whichever comes first."""
    rng = random.Random(seed)
    out = []
    for _ in range(n):
        fetch = rng.lognormvariate(math.log(0.05), 0.5)
        poll = rng.uniform(0, poll_s) + fetch
        if mode == "poll":
            out.append(poll)
            continue
        if rng.random() >= disconnected:
            out.append(rng.lognormvariate(math.log(0.2), 0.5))
            continue
        reconnect = rng.uniform(0, reconnect_s) + fetch
        out.append(reconnect if mode == "push" else min(reconnect, poll))
    return out


# ---------------------------------------------------------------- statistics helpers


def chi_square(counts: Sequence[int]) -> float:
    expected = sum(counts) / len(counts)
    return sum((c - expected) ** 2 / expected for c in counts)


def chi2_critical(df: int, z: float = 3.09) -> float:
    """Wilson-Hilferty approximation of the chi-square quantile; z = 3.09 is p = 0.001."""
    a = 2.0 / (9 * df)
    return df * (1 - a + z * math.sqrt(a)) ** 3


def bucket_counts(bucket_fn: BucketFn, n_users: int, bins: int = 100,
                  salt: str = "nc-7f3a") -> List[int]:
    counts = [0] * bins
    for i in range(n_users):
        counts[int(bucket_fn(salt, f"user-{i}") * bins)] += 1
    return counts


def rollout_cohorts(stages: Sequence[float], n_users: int, reroll: bool,
                    salt: str = "nc-7f3a") -> List[Set[int]]:
    return [{i for i in range(n_users) if in_rollout(salt, f"user-{i}", p, reroll)}
            for p in stages]


def removed_between_stages(cohorts: List[Set[int]]) -> List[int]:
    """Users who had the feature at one stage and lost it at the next (should be 0)."""
    return [len(a - b) for a, b in zip(cohorts, cohorts[1:])]


def cohort_overlap(p_a: float, p_b: float, n_users: int, bucket_fn: BucketFn
                   ) -> Tuple[float, float]:
    """P(user in flag B | user in flag A) and the phi correlation of the two indicators."""
    a = [bucket_fn("flag-a", f"user-{i}") < p_a for i in range(n_users)]
    b = [bucket_fn("flag-b", f"user-{i}") < p_b for i in range(n_users)]
    na, nb = sum(a), sum(b)
    nab = sum(1 for x, y in zip(a, b) if x and y)
    pa, pb, pab = na / n_users, nb / n_users, nab / n_users
    var = pa * (1 - pa) * pb * (1 - pb)
    phi = (pab - pa * pb) / math.sqrt(var) if var > 0 else 0.0
    return nab / na, phi


def main() -> None:
    n = 100_000
    print("1. Bucketing: 100,000 users into 100 bins (expected 1,000 each)")
    crit = chi2_critical(99)
    for name, fn in (("sha256(salt.user)", bucket), ("sum of characters", sum_of_chars_bucket)):
        counts = bucket_counts(fn, n)
        print(f"   {name:18s} min/max per bin {min(counts):5d}/{max(counts):5d}, "
              f"chi-square {chi_square(counts):10.1f} (critical at p=0.001: {crit:.1f})")

    print("\n2. Staged rollout 1% -> 5% -> 20% -> 50% -> 100%, 50,000 users")
    stages = [1, 5, 20, 50, 100]
    for reroll in (False, True):
        cohorts = rollout_cohorts(stages, 50_000, reroll)
        sizes = "/".join(f"{len(c):,}" for c in cohorts)
        print(f"   {'re-rolled per stage' if reroll else 'fixed bucket       '}: cohort sizes "
              f"{sizes}; users removed at each raise "
              f"{removed_between_stages(cohorts)}")

    print("\n3. Two independent 10% experiments, 50,000 users: P(in B | in A) should be 10%")
    for name, fn in (("per-flag salt", bucket), ("no salt", unsalted_bucket)):
        cond, phi = cohort_overlap(0.10, 0.10, 50_000, fn)
        cond2, phi2 = cohort_overlap(0.10, 0.20, 50_000, fn)
        print(f"   {name:13s}: B at 10%: P(B|A) {cond:6.1%}, phi {phi:+.3f};  "
              f"B at 20%: P(B|A) {cond2:6.1%}, phi {phi2:+.3f}")

    print("\n4. Fleet of 20 clients through a bad push, an outage + restart, a kill switch")
    for cls in (FlagClient, NaiveClient):
        r = run_fleet(cls)
        print(f"   {cls.__name__:11s}: {r['requests']:,} requests, {r['errors']:,} errors, "
              f"{r['invalid']:,} served by the bad push, {r['defaults']:,} by compiled-in "
              f"defaults, {r['rejected']} bad polls rejected, kill switch on every client "
              f"{r['kill_latency']:.0f} min after publish")

    print("\n5. Time for a kill switch to reach 10,000 clients (s)")
    for mode in ("poll", "push", "push+poll"):
        d = sorted(propagation_delays(10_000, mode, 30.0, 1))
        print(f"   {mode:9s} (poll every 30 s): p50 {d[4999]:6.2f}  p99 {d[9899]:6.2f}  "
              f"max {d[-1]:6.2f}")
    print("   poll load: 1,000,000 clients / 30 s = "
          f"{1_000_000 / 30:,.0f} requests/s on the config service")


if __name__ == "__main__":
    main()
