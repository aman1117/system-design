"""
Wide structured events and dynamic sampling: logs you can afford and still query.

A metric answers questions you predicted ("error rate per endpoint"). An incident asks the
ones you did not ("which customer, on which build, behind which feature flag?"). The answer
needs **high-cardinality fields** (customer id, build id) that would explode a metrics
system (metrics.cardinality_ladder), so you emit one wide, structured event per request with
every field you have, and you sample to pay for it.

Uniform sampling (keep 1 in N) throws away rare events with the common ones. **Dynamic
sampling** picks a rate per key: rare keys (errors, rare endpoints) are kept at rate 1, busy
keys at rate count/target. Every kept event carries its `sample_rate`, so

    estimated count = sum of sample_rate over kept events      (unbiased)

  make_events()              synthetic request events with a hidden problem (one customer
                             on one build gets 503s)
  uniform_sample / dynamic_sample   the two policies; both record sample_rate
  estimate_counts()          weighted group-by over the kept events
  find_needle()              group the errors by every field: which value is over-represented?

Run:
    python observability/events.py
"""
from __future__ import annotations

import json
import math
import random
from typing import Dict, List, Sequence, Tuple

Event = Dict[str, object]
NEEDLE_CUSTOMER = "cust_4242"
NEEDLE_BUILD = "build_7f3a"


def make_events(n: int = 60_000, seed: int = 0) -> List[Event]:
    rng = random.Random(seed)
    endpoints = [f"/api/v1/{name}" for name in (
        "search", "items", "cart", "checkout", "login", "profile", "orders", "reviews",
        "recommend", "inventory", "price", "ship", "pay", "refund", "admin/export")]
    weights = [30, 25, 15, 5, 8, 5, 4, 3, 2, 1, 1, 0.5, 0.3, 0.1, 0.05]
    builds = ["build_1c2d", "build_9e01", NEEDLE_BUILD]
    out = []
    for i in range(n):
        customer = f"cust_{rng.randrange(5000):04d}" if rng.random() > 0.0015 \
            else NEEDLE_CUSTOMER
        ev: Event = {
            "ts": 1_700_000_000 + i * 0.05,
            "endpoint": rng.choices(endpoints, weights)[0],
            "customer_id": customer,
            "build_id": rng.choice(builds),
            "region": rng.choice(("us-east", "us-west", "eu-west", "ap-south")),
            "flag_new_cart": rng.random() < 0.2,
            "duration_ms": round(math.exp(rng.gauss(math.log(40), 0.7)), 1),
        }
        p_err = 0.003
        if customer == NEEDLE_CUSTOMER and ev["build_id"] == NEEDLE_BUILD:
            p_err = 0.6
        ev["status"] = 503 if rng.random() < p_err else 200
        out.append(ev)
    return out


def key_of(ev: Event) -> Tuple[object, object]:
    return ev["endpoint"], ev["status"]


def uniform_sample(events: Sequence[Event], rate: int, seed: int = 1) -> List[Event]:
    rng = random.Random(seed)
    return [dict(ev, sample_rate=rate) for ev in events if rng.random() < 1 / rate]


def dynamic_sample(events: Sequence[Event], target_per_key: int, seed: int = 1
                   ) -> List[Event]:
    """Per key (endpoint, status): rate = max(1, count / target). Errors (status >= 500)
    are always kept. In production the counts come from the previous window."""
    counts: Dict[Tuple[object, object], int] = {}
    for ev in events:
        counts[key_of(ev)] = counts.get(key_of(ev), 0) + 1
    rng = random.Random(seed)
    kept = []
    for ev in events:
        rate = 1 if int(ev["status"]) >= 500 else max(1, counts[key_of(ev)] // target_per_key)
        if rng.random() < 1 / rate:
            kept.append(dict(ev, sample_rate=rate))
    return kept


def estimate_counts(kept: Sequence[Event], field: str) -> Dict[object, float]:
    est: Dict[object, float] = {}
    for ev in kept:
        est[ev[field]] = est.get(ev[field], 0.0) + float(ev["sample_rate"])
    return est


def exact_counts(events: Sequence[Event], field: str) -> Dict[object, float]:
    out: Dict[object, float] = {}
    for ev in events:
        out[ev[field]] = out.get(ev[field], 0.0) + 1
    return out


def find_needle(kept: Sequence[Event], fields: Sequence[str] = (
        "customer_id", "build_id", "region", "endpoint", "flag_new_cart"),
                min_errors: int = 3) -> List[Tuple[float, str, object]]:
    """For each field value: share of (weighted) errors / share of (weighted) traffic.
    The 'BubbleUp' idea: the values most over-represented among errors are the suspects."""
    errors = [ev for ev in kept if int(ev["status"]) >= 500]
    total_w = sum(float(ev["sample_rate"]) for ev in kept)
    err_w = sum(float(ev["sample_rate"]) for ev in errors)
    suspects = []
    for f in fields:
        all_c, err_c = estimate_counts(kept, f), estimate_counts(errors, f)
        seen = exact_counts(errors, f)
        for value, ec in err_c.items():
            lift = (ec / err_w) / (all_c[value] / total_w)
            if seen[value] >= min_errors:      # evidence = errors actually kept, not weight
                suspects.append((lift, f, value))
    return sorted(suspects, key=lambda s: -s[0])


def event_bytes(ev: Event) -> int:
    return len(json.dumps(ev, separators=(",", ":")))


def _demo() -> None:
    events = make_events()
    errors = sum(1 for e in events if e["status"] == 503)
    size = sum(event_bytes(e) for e in events) / len(events)
    print(f"{len(events):,} request events, {errors} errors, ~{size:.0f} bytes each as JSON")
    for name, kept in (("uniform 1/20", uniform_sample(events, 20)),
                       ("dynamic (200/key)", dynamic_sample(events, 200))):
        kept_err = sum(1 for e in kept if e["status"] == 503)
        est_total = sum(float(e["sample_rate"]) for e in kept)
        est_err = estimate_counts(kept, "status").get(503, 0.0)
        top = find_needle(kept)[:3]
        print(f"  {name:17s} keeps {len(kept):5d} events ({len(kept) / len(events):5.1%}), "
              f"{kept_err:3d}/{errors} errors; est. total {est_total:,.0f}, est. errors "
              f"{est_err:,.0f}")
        print(f"  {'':17s} top suspects: " + ", ".join(
            f"{f}={v} (lift {lift:.0f}x)" for lift, f, v in top))


if __name__ == "__main__":
    _demo()
