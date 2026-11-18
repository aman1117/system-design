"""
Graceful shutdown from scratch: what a rolling deploy does to requests when an instance is
killed abruptly, when it only drains, and when it goes lame duck first.

The key idea: stopping an instance races two things. The platform tells the load balancer to
stop sending it traffic, and that news takes time to arrive (Kubernetes endpoint updates reaching
kube-proxy and ingress controllers, a cloud load balancer's deregistration, every client-side
balancer's next refresh). Meanwhile the process receives SIGTERM. If it exits at once, its
in-flight requests die AND the requests the load balancer still routes to it are refused. If it
only stops accepting and drains, in-flight work finishes, but the still-arriving requests are
refused. Lame-duck mode fixes the race: on SIGTERM keep serving (readiness already failing, so
no NEW routing decisions pick it) for a pre-stop delay longer than the propagation delay, then
stop accepting, finish in-flight work within the grace period, and exit.

    kill        stop accepting = exit = T                              (no SIGTERM handling)
    drain       stop accepting = T, exit when idle or at T + grace
    lame_duck   stop accepting = T + pre_stop, exit when idle or at T + grace
                (Kubernetes: a preStop sleep, then SIGTERM; the grace period, 30 s by
                default, counts from the start of termination, preStop included)

A request is *refused* if it reaches an instance that stopped accepting while the balancer still
routes to it, and *killed* if the process exits before it completes. `lb_retry` lets the
balancer retry a refused connection on another instance: safe, because the request never
started; a killed in-flight request is not safely retryable unless it is idempotent.

Run:
    python reliability/draining.py
"""
from __future__ import annotations

import random
from dataclasses import dataclass
from typing import Dict, List, Optional, Tuple


@dataclass
class Shutdown:
    mode: str = "lame_duck"          # kill | drain | lame_duck
    pre_stop: float = 0.0            # seconds the instance keeps accepting after termination
    grace: float = 30.0              # seconds from termination until SIGKILL
    lb_retry: bool = False           # balancer retries refused connections elsewhere once


def service_time(rng: random.Random) -> float:
    """Mostly short API calls, plus 3% long requests (uploads, reports, streams) of 2-8 s."""
    if rng.random() < 0.03:
        return rng.uniform(2.0, 8.0)
    return 0.02 + rng.expovariate(1 / 0.1)


def rolling_deploy(policy: Shutdown, n_instances: int = 4, rate: float = 200.0,
                   step: float = 30.0, propagation: Tuple[float, float] = (1.0, 3.0),
                   seed: int = 0) -> Dict[str, float]:
    """Replace every instance once, `step` seconds apart, with a surge instance ready before
    each old one is terminated (maxSurge=1, maxUnavailable=0), under Poisson traffic.
    Returns counts of served, refused and killed requests, plus the expected refusals of a
    draining instance (rate share x propagation delay) for the check."""
    rng = random.Random(seed)
    duration = step * (n_instances + 1)
    # per instance: in LB rotation from `up` until `lb_until`; refuses new work from `stop`;
    # SIGKILLed at `grace_end`; `term` is when termination began
    inst: List[Dict[str, float]] = [{"up": 0.0, "lb_until": float("inf"), "stop": float("inf"),
                                     "term": float("inf"), "grace_end": float("inf")}
                                    for _ in range(n_instances)]
    expected_refused = 0.0
    for k in range(n_instances):
        t_term = step * (k + 1)
        inst.append({"up": t_term, "lb_until": float("inf"), "stop": float("inf"),
                     "term": float("inf"), "grace_end": float("inf")})
        old = inst[k]
        prop = rng.uniform(*propagation)
        old["term"], old["lb_until"] = t_term, t_term + prop
        old["stop"] = {"kill": t_term, "drain": t_term,
                       "lame_duck": t_term + policy.pre_stop}[policy.mode]
        old["grace_end"] = t_term if policy.mode == "kill" else t_term + policy.grace
        # the surge instance is already in rotation, so each of n + 1 instances gets rate/(n + 1)
        expected_refused += rate / (n_instances + 1) * max(0.0, old["lb_until"] - old["stop"])

    def routable(t: float) -> List[int]:
        return [i for i, s in enumerate(inst) if s["up"] <= t < s["lb_until"]]

    served = refused = killed = retried = 0
    t = 0.0
    while True:
        t += rng.expovariate(rate)
        if t >= duration:
            break
        targets = routable(t)
        i = rng.choice(targets)
        if t >= inst[i]["stop"]:
            others = [j for j in targets if t < inst[j]["stop"]]
            if policy.lb_retry and others:
                i, retried = rng.choice(others), retried + 1
            else:
                refused += 1
                continue
        done = t + service_time(rng)
        if done > inst[i]["grace_end"]:
            killed += 1
        else:
            served += 1
    total = served + refused + killed
    return {"served": served, "refused": refused, "killed": killed, "total": total,
            "failed": refused + killed, "retried": retried,
            "expected_refused": expected_refused}


POLICIES = [("kill on SIGTERM", Shutdown("kill")),
            ("drain only", Shutdown("drain")),
            ("drain + LB retries refused", Shutdown("drain", lb_retry=True)),
            ("lame duck, preStop 5 s", Shutdown("lame_duck", pre_stop=5.0)),
            ("lame duck, preStop 1 s", Shutdown("lame_duck", pre_stop=1.0)),
            ("lame duck, grace 6 s", Shutdown("lame_duck", pre_stop=5.0, grace=6.0))]


def table(seeds: int = 5) -> List[Tuple[str, float, float, float]]:
    """(policy, refused, killed, requests) per rolling deploy, averaged over seeds."""
    out = []
    for name, pol in POLICIES:
        r = [rolling_deploy(pol, seed=s) for s in range(seeds)]
        out.append((name, sum(x["refused"] for x in r) / seeds,
                    sum(x["killed"] for x in r) / seeds, sum(x["total"] for x in r) / seeds))
    return out


def pre_stop_sweep(pre_stops: List[float], propagation: Tuple[float, float],
                   seeds: int = 5) -> List[float]:
    """Failed requests per deploy as the pre-stop delay grows, for one propagation range."""
    return [sum(rolling_deploy(Shutdown("lame_duck", pre_stop=p), propagation=propagation,
                               seed=s)["failed"] for s in range(seeds)) / seeds
            for p in pre_stops]


def main() -> None:
    print("Rolling deploy of 4 instances at 200 req/s (3% of requests take 2-8 s); the load")
    print("balancer learns of each termination 1-3 s late. Per deploy, mean of 5 seeds:\n")
    print(f"  {'shutdown policy':<30}{'refused':>9}{'killed':>9}{'failed %':>10}")
    for name, refused, killed, total in table():
        print(f"  {name:<30}{refused:>9.1f}{killed:>9.1f}{100 * (refused + killed) / total:>10.3f}")
    print("\nLame duck: failed requests per deploy vs preStop delay")
    pre = [0.0, 0.5, 1.0, 2.0, 3.0, 4.0]
    for prop in ((0.5, 1.0), (1.0, 3.0)):
        vals = pre_stop_sweep(pre, prop)
        print(f"  propagation {prop[0]}-{prop[1]} s: "
              + ", ".join(f"{p:g} s -> {v:.1f}" for p, v in zip(pre, vals)))


if __name__ == "__main__":
    main()
