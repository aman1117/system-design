"""
Draw every figure in architecture/README.md from the module's own simulations.

  composition.png      availability vs required services; p50/p99 vs remote hops
  saga_outcomes.png    saga outcomes and invariant violations vs network fault rate
  migration.png        divergent keys over time: naive dual write vs CDC + backfill
  blast_radius.png     tenants hit by a bad deploy: global vs waves, shared fleet vs cells;
                       poison-tenant blast radius with cells and shuffle sharding
  replay_snapshot.png  replay cost vs snapshot interval (closed form + measured)
  cost_breakdown.png   monthly bill monolith vs microservices; per-transition orchestration
  multi_region.png     LWW lost writes vs replication delay; failover loss vs lag
  feature_flags.png    bucket uniformity, monotone rollout, salted vs unsalted cohorts,
                       kill-switch propagation poll vs push

Deterministic (seeded), ~20 s.

Run:
    python architecture/make_figures.py
"""
from __future__ import annotations

import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
from matplotlib.lines import Line2D  # noqa: E402

from cells import (GLOBAL, HOST_WAVES, WAVES, affected_over_time, expected_blast,  # noqa: E402
                   p_full_overlap, simulate_rollouts)
from event_sourcing import measured_replay_cost, replay_cost  # noqa: E402
from feature_flags import (bucket, bucket_counts, chi2_critical, chi_square,  # noqa: E402
                           cohort_overlap, propagation_delays, removed_between_stages,
                           rollout_cohorts, sum_of_chars_bucket, unsalted_bucket)
from migration import Config, run_cdc, run_naive  # noqa: E402
from regions import failover_loss, lww_expected, lww_sim  # noqa: E402
from saga import simulate  # noqa: E402
from service_graph import (MICRO, MONOLITH, Workload, chain_latency,  # noqa: E402
                           example_tree, monthly_bill, orchestration_cost, percentile,
                           serial, tree_availability)

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")


def save(fig, name):
    os.makedirs(OUT, exist_ok=True)
    fig.tight_layout()
    path = os.path.join(OUT, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def fig_composition():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    n = np.arange(1, 51)
    for per, style in ((0.999, "-"), (0.9995, "--"), (0.9999, ":")):
        a.plot(n, [serial([per] * k) * 100 for k in n], style, label=f"each service {per:.2%}")
    tree = tree_availability(example_tree())
    a.scatter([6], [tree * 100], color="black", zorder=5,
              label=f"checkout tree: 6 required + 4 optional = {tree:.3%}")
    a.axhline(99.9, color="grey", lw=0.8)
    a.text(30, 99.92, "99.9% SLO", color="grey")
    a.set_xlabel("services on the required path (in series)")
    a.set_ylabel("request availability (%)")
    a.set_title("Availability multiplies along the call path")
    a.set_ylim(94.5, 100.2)
    a.legend(loc="lower left", fontsize=8)

    hops = list(range(0, 11))
    rows = {}
    for remote in (False, True):
        lat = [chain_latency(h, remote, 20000, 1) for h in hops]
        rows[remote] = ([percentile(x, 50) for x in lat], [percentile(x, 99) for x in lat])
    b.plot(hops, rows[False][0], "o-", color="tab:blue")
    b.plot(hops, rows[False][1], "o--", color="tab:blue")
    b.plot(hops, rows[True][0], "s-", color="tab:red")
    b.plot(hops, rows[True][1], "s--", color="tab:red")
    b.set_xlabel("sequential service boundaries crossed by one request")
    b.set_ylabel("latency (ms)")
    b.set_title("Same work, remote hops: p99 jumps once hops x 0.2% slow ~ 1%")
    arch = b.legend(handles=[Line2D([], [], color="tab:blue", marker="o", ls="", label="monolith"),
                             Line2D([], [], color="tab:red", marker="s", ls="",
                                    label="microservices")],
                    title="architecture (colour)", loc="upper left", fontsize=8,
                    title_fontsize=8)
    b.add_artist(arch)
    b.legend(handles=[Line2D([], [], color="black", ls="-", label="p50 (solid)"),
                      Line2D([], [], color="black", ls="--", label="p99 (dashed)")],
             title="percentile (line style)", loc="upper left", bbox_to_anchor=(0.0, 0.78),
             fontsize=8, title_fontsize=8, handlelength=3.5)
    save(fig, "composition.png")


def fig_saga():
    rates = [0.0, 0.05, 0.1, 0.2, 0.3]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    committed, compensated, calls = [], [], []
    bad_idem, bad_log, good = [], [], []
    for p in rates:
        r = simulate(21, n_sagas=300, p_req=p / 2, p_resp=p / 2, p_crash=0.02)
        committed.append(r["counts"]["committed"] / 3)
        compensated.append(r["counts"]["compensated"] / 3)
        calls.append(r["calls"] / 300)
        good.append(len(r["violations"]) / 3)
        bad_idem.append(len(simulate(21, 300, p / 2, p / 2, 0.02, idempotent=False)
                            ["violations"]) / 3)
        bad_log.append(len(simulate(21, 300, p / 2, p / 2, 0.02, durable=False)
                           ["violations"]) / 3)
    x = np.arange(len(rates))
    a.bar(x, committed, color="tab:green", label="committed")
    a.bar(x, compensated, bottom=committed, color="tab:orange", label="compensated")
    a.set_xticks(x)
    a.set_xticklabels([f"{p:.0%}" for p in rates])
    a.set_xlabel("probability a call times out (half lost requests, half lost responses)")
    a.set_ylabel("sagas (%)")
    a.set_title("Correct saga: always all-or-nothing (0 violations)")
    a2 = a.twinx()
    a2.plot(x, calls, "k^-", label="network calls per saga")
    a2.set_ylabel("network calls per saga")
    h1, l1 = a.get_legend_handles_labels()
    h2, l2 = a2.get_legend_handles_labels()
    a.set_ylim(0, 125)
    a.legend(h1 + h2, l1 + l2, loc="upper left", fontsize=8, ncol=3)
    b.plot(rates, good, "o-", color="tab:green", label="idempotency keys + durable log")
    b.plot(rates, bad_idem, "s-", color="tab:red", label="no idempotency keys")
    b.plot(rates, bad_log, "^-", color="tab:purple", label="no durable log (2% crash per write)")
    b.set_xlabel("probability a call times out")
    b.set_ylabel("sagas violating all-or-nothing (%)")
    b.set_title("Remove one ingredient and money or seats leak")
    b.legend(fontsize=8)
    save(fig, "saga_outcomes.png")


def fig_migration():
    cfg = Config()
    naive, cdc = run_naive(cfg, 5), run_cdc(cfg, 5)
    t = np.arange(cfg.ticks)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    a.plot(t, np.array(naive.timeline) + 1, color="tab:red", label="naive dual write + blind "
           "backfill")
    a.plot(t, np.array(cdc.timeline) + 1, color="tab:green", label="CDC + versioned backfill "
           "+ verify")
    a.set_yscale("log")
    for x, label in ((cfg.start, "start"), (naive.backfill_done_tick, "backfill done"),
                     (cfg.cutover, "cutover")):
        a.axvline(x, color="grey", ls=":", lw=1)
        a.text(x + 1, 1500, label, fontsize=8, color="grey")
    a.axvspan(*cfg.cdc_pause, color="tab:green", alpha=0.1)
    a.set_xlabel("time (ticks; 20 app writes per tick)")
    a.set_ylabel("divergent keys + 1 (log scale)")
    a.set_title("Divergence between old and new store, 2,000 keys")
    a.legend(fontsize=8, loc="lower left")

    lo = naive.backfill_done_tick - 2
    b.plot(t[lo:], naive.timeline[lo:], color="tab:red", label="naive: divergent keys")
    b.plot(t[lo:], cdc.timeline[lo:], color="tab:green", label="CDC: divergent keys")
    b2 = b.twinx()
    b2.plot(t[lo:], cdc.lag[lo:], color="tab:green", ls="--", alpha=0.6,
            label="CDC backlog (changes)")
    b2.set_ylabel("CDC backlog (changes not yet applied)")
    b.axvspan(*cfg.cdc_pause, color="tab:green", alpha=0.1)
    b.text(cfg.cdc_pause[0] + 0.5, max(naive.timeline[lo:]) * 0.9, "CDC consumer\ndown",
           fontsize=8)
    b.axvline(cfg.cutover, color="grey", ls=":")
    b.set_xlabel("time (ticks)")
    b.set_ylabel("divergent keys")
    b.set_title("After backfill: lag heals itself, dual-write loss does not")
    h1, l1 = b.get_legend_handles_labels()
    h2, l2 = b2.get_legend_handles_labels()
    b.legend(h1 + h2, l1 + l2, fontsize=8, loc="upper right")
    save(fig, "migration.png")


def fig_blast():
    fig, (a, b, c) = plt.subplots(1, 3, figsize=(13, 4.4))
    x, rb, horizon = 100.0, 15.0, 300
    t = np.arange(0, horizon + 1)
    a.plot(t, np.array(affected_over_time(GLOBAL, x, rb, horizon, cells=True)) * 100,
           color="tab:red", lw=4, alpha=0.5, label="all at once")
    a.plot(t, np.array(affected_over_time(WAVES, x, rb, horizon, cells=False)) * 100,
           color="tab:orange", ls="--", label="waves, shared fleet: every tenant, some requests")
    a.plot(t, np.array(affected_over_time(WAVES, x, rb, horizon, cells=True)) * 100,
           color="tab:green", lw=2,
           label="waves, cells (= % of requests failing in both)")
    a.axvline(x, color="grey", ls=":")
    a.text(x + 20, 25, "detected at t = 100 min,\nrollback takes 15 min", fontsize=8,
           color="grey")
    a.set_xlabel("minutes since the first wave")
    a.set_ylabel("tenants seeing errors (%)")
    a.set_title("One bad deploy, detected after 100 min")
    a.set_ylim(-3, 135)
    a.legend(fontsize=7, loc="upper right")

    ds = [5, 10, 20, 30, 60, 120, 240]
    series = ((GLOBAL, "tab:red", "all at once: 100% of hosts = 100% of tenants"),
              (WAVES, "tab:green", "cells, waves 1/2/4/6/7 of 20: share of cells = of tenants"),
              (HOST_WAVES, "tab:blue", "shared fleet, waves 1/4/15/80% of hosts: share of\n"
                                       "hosts = of requests (tenants hit: 100%)"))
    for plan, color, label in series:
        b.plot(ds, [expected_blast(plan, d, 15)[0] * 100 for d in ds], "-", color=color,
               label=label)
        b.plot(ds, [simulate_rollouts(plan, d, 15, 4000, 1)[0] * 100 for d in ds], "o",
               color=color, ms=4)
    b.set_xscale("log")
    b.set_xlabel("mean time to detect D (minutes, log scale)")
    b.set_ylabel("expected share exposed (%): cells or hosts")
    b.set_title("Expected exposure: closed form (lines), Monte Carlo (dots)", fontsize=10)
    b.set_ylim(-3, 125)
    b.legend(fontsize=7, loc="center left")

    labels = ["shared fleet", "20 cells", "shuffle shard\nn=100, k=5"]
    vals = [1.0, 1 / 20, float(p_full_overlap(100, 5))]
    c.bar(labels, vals, color=["tab:red", "tab:orange", "tab:green"])
    c.set_yscale("log")
    for i, v in enumerate(vals):
        c.text(i, v * 1.5, f"{v:.1e}", ha="center", fontsize=8)
    c.set_ylim(1e-9, 5)
    c.set_ylabel("other tenants fully down (fraction, log)")
    c.set_title("One poison tenant")
    save(fig, "blast_radius.png")


def fig_replay():
    n = 5000
    intervals = [2, 5, 10, 20, 50, 100, 200, 500, 1000]
    closed = [replay_cost(n, s)[0] for s in intervals]
    measured = [measured_replay_cost(1000, s) for s in intervals]
    snaps = [n / s for s in intervals]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    a.plot(intervals, closed, "-", color="tab:blue", label="closed form, stream of 5,000 events")
    a.plot(intervals, [replay_cost(1000, s)[0] for s in intervals], "--", color="tab:cyan",
           label="closed form, stream of 1,000 events")
    a.plot(intervals, measured, "o", color="tab:cyan", label="measured by Repository.load")
    a.axhline(replay_cost(n, 0)[0], color="tab:red", ls=":", label="no snapshots (5,000 events)")
    a.set_xscale("log")
    a.set_yscale("log")
    a.set_xlabel("snapshot every N events")
    a.set_ylabel("events replayed per load (average)")
    a.set_title("Load cost ~ N/2 with snapshots, ~ length/2 without")
    a.legend(fontsize=8)
    reads_per_write = [0.1, 1, 10]
    for r, color in zip(reads_per_write, ("tab:orange", "tab:green", "tab:purple")):
        total = [r * c + 50 * (1 / s) * 1 for c, s in zip(closed, intervals)]
        b.plot(intervals, total, "o-", color=color, label=f"{r:g} loads per event appended")
    b.set_xscale("log")
    b.set_yscale("log")
    b.set_xlabel("snapshot every N events")
    b.set_ylabel("work per event appended (event-applies)")
    b.set_title("Replay work + snapshot writes (a snapshot costs 50)")
    b.legend(fontsize=8)
    save(fig, "replay_snapshot.png")


def fig_cost():
    w = Workload()
    bills = [monthly_bill(arch, w) for arch in (MONOLITH, MICRO)]
    keys = [k for k in bills[0] if k not in ("vcpus", "orchestration")]
    colors = ["tab:blue", "tab:cyan", "tab:orange", "tab:red", "tab:gray"]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.8))
    bottom = np.zeros(2)
    for k, color in zip(keys, colors):
        vals = np.array([bl[k] for bl in bills]) / 1000
        a.bar(["modular monolith", "microservices\n(12 services)"], vals, bottom=bottom,
              color=color, label=k)
        bottom += vals
    for i, tot in enumerate(bottom):
        a.text(i, tot + 0.3, f"${tot:.1f}k/month", ha="center", fontsize=9)
    a.set_ylabel("$ thousand per month")
    a.set_title("2,000 req/s, 30 KB responses (approx. list prices)")
    a.legend(fontsize=8, loc="upper left")
    a.set_ylim(0, bottom.max() * 1.35)
    rps = np.logspace(0, 3, 30)
    compute_monolith = [monthly_bill(MONOLITH, Workload(requests_per_s=r))["compute (app)"]
                        for r in rps]
    for tr, style in ((10, "-"), (50, "--")):
        b.plot(rps, [orchestration_cost(r, tr) for r in rps], style, color="tab:red",
               label=f"workflow service, {tr} transitions per request")
    b.plot(rps, compute_monolith, color="tab:blue", label="in-process: monolith compute (12 vCPU floor, 50% util.)")
    b.set_xscale("log")
    b.set_yscale("log")
    b.set_xlabel("requests per second")
    b.set_ylabel("$ per month (log)")
    b.set_title("Per-step pricing at per-request granularity")
    b.legend(fontsize=8)
    save(fig, "cost_breakdown.png")


def fig_regions():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    delays = [0.02, 0.05, 0.1, 0.2, 0.5, 1.0]
    for rate, color in ((0.1, "tab:blue"), (0.5, "tab:orange"), (2.0, "tab:red")):
        sim = [lww_sim(rate, rate, d, 72000, 3)[1] / 20 for d in delays]
        formula = [lww_expected(rate, rate, d, 3600)[1] for d in delays]
        a.plot(np.array(delays) * 1000, formula, "-", color=color,
               label=f"{rate:g} writes/s per region (formula)")
        a.plot(np.array(delays) * 1000, sim, "o", color=color, ms=4)
    a.set_xscale("log")
    a.set_yscale("log")
    a.set_xlabel("cross-region replication delay (ms)")
    a.set_ylabel("writes silently lost per hour, per key")
    a.set_title("Active-active LWW on one hot key (dots = sim)")
    a.legend(fontsize=8)
    lags = [0.05, 0.1, 0.2, 0.5, 1.0, 2.0]
    for rate, color in ((100, "tab:blue"), (1000, "tab:red")):
        b.plot(lags, [rate * lag for lag in lags], "-", color=color,
               label=f"{rate} writes/s: rate x lag")
        b.plot(lags, [failover_loss(rate, lag, 60, 5)[0] for lag in lags], "o", color=color,
               ms=4)
    b.set_xscale("log")
    b.set_yscale("log")
    b.set_xlabel("mean replication lag (s)")
    b.set_ylabel("writes lost at failover")
    b.set_title("Active-passive: RPO in writes (dots = sim)")
    b.legend(fontsize=8)
    save(fig, "multi_region.png")


def fig_flags():
    fig, axes = plt.subplots(2, 2, figsize=(12, 8.4))
    (a, b), (c, d) = axes
    n = 100_000
    crit = chi2_critical(99)
    for fn, color, name in ((bucket, "tab:green", "sha256(salt.user_id)"),
                            (sum_of_chars_bucket, "tab:red", "sum of characters mod 1000")):
        counts = bucket_counts(fn, n)
        a.step(range(100), np.array(counts) + 1, where="mid", color=color,
               label=f"{name}: chi-square {chi_square(counts):,.0f}")
    a.axhspan(1000 - 3 * 31.5, 1000 + 3 * 31.5, color="tab:green", alpha=0.15,
              label="1,000 ± 3 sd (binomial)")
    a.set_yscale("log")
    a.set_ylim(0.7, 1e6)
    a.set_xlabel("bucket (1% wide)")
    a.set_ylabel("users in bucket + 1 (log)")
    a.set_title(f"Uniformity, 100,000 users: chi-square critical value {crit:.0f} (df 99)",
                fontsize=10)
    a.legend(fontsize=8, loc="upper right")

    stages = [1, 5, 20, 50, 100]
    steps = [f"{x}->{y}%" for x, y in zip(stages, stages[1:])]
    x = np.arange(len(steps))
    for off, reroll, color, name in ((-0.2, False, "tab:green", "fixed bucket < p (monotone)"),
                                     (0.2, True, "tab:red", "re-hash per stage")):
        removed = removed_between_stages(rollout_cohorts(stages, 50_000, reroll))
        b.bar(x + off, removed, width=0.4, color=color, label=name)
        for xi, v in zip(x + off, removed):
            b.text(xi, v + 40, f"{v:,}", ha="center", fontsize=8)
    b.set_xticks(x)
    b.set_xticklabels(steps)
    b.set_xlabel("raise of the rollout percentage")
    b.set_ylabel("users who LOSE the feature (of 50,000)")
    b.set_title("Staged rollout: a raise must only add users")
    b.legend(fontsize=8)

    pbs = [1, 2, 5, 10, 20, 50, 100]
    for fn, color, name in ((bucket, "tab:green", "per-flag salt"),
                            (unsalted_bucket, "tab:red", "same hash for every flag")):
        c.plot(pbs, [cohort_overlap(0.10, pb / 100, 50_000, fn)[0] * 100 for pb in pbs],
               "o-", color=color, label=name)
    c.plot(pbs, pbs, ":", color="grey", label="independence: P(B|A) = P(B)")
    c.set_xscale("log")
    c.set_xlabel("flag B rollout (%, log)")
    c.set_ylabel("P(user in B | user in A) (%)")
    c.set_title("Flag A at 10%: are A's users over-represented in B?")
    c.legend(fontsize=8)

    for mode, color in (("poll", "tab:blue"), ("push", "tab:orange"),
                        ("push+poll", "tab:green")):
        delays = np.sort(propagation_delays(10_000, mode, 30.0, 1))
        d.plot(delays, np.arange(1, len(delays) + 1) / len(delays) * 100, color=color,
               label=f"{mode}: p99 {delays[9899]:.1f} s")
    d.set_xscale("log")
    d.set_xlabel("seconds until a client applies the kill switch (log)")
    d.set_ylabel("clients updated (%)")
    d.set_title("Propagation to 10,000 clients (poll 30 s, 2% of push streams down)",
                fontsize=10)
    d.legend(fontsize=8, loc="upper left")
    save(fig, "feature_flags.png")


def main():
    for fn in (fig_composition, fig_saga, fig_migration, fig_blast, fig_replay, fig_cost,
               fig_regions, fig_flags):
        fn()


if __name__ == "__main__":
    main()
