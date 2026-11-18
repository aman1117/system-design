"""
Draw every figure in observability/README.md from the module's own code (real simulation
results, deterministic seeds). Writes observability/images/*.png in ~50 s.

Run:
    python observability/make_figures.py
"""
from __future__ import annotations

import math
import os
import random

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from gorilla import bits_per_point, realistic_series  # noqa: E402
from experiments import (binomial_sampler, boundaries, crossing_probability,  # noqa: E402
                         cuped_experiments, false_positive_rate, group_sequential_constant,
                         peeking_simulation, variance_of)
from metrics import cardinality_ladder  # noqa: E402
from sketches import (DDSketch, FixedBucketHistogram, HDRHistogram,  # noqa: E402
                      average_of_quantiles, exact_quantile, exponential_bounds,
                      fleet_latencies, latency_sample, linear_bounds, relative_error)
from slo import (BUDGET, STRATEGIES, WORKBOOK_PAGE, WORKBOOK_TICKET, AlertRule,  # noqa: E402
                 Incident, compare_strategies, detection_time_formula, evaluate,
                 make_timeline, median)
from tracing import (Tracer, checkout_service, critical_path, critical_path_nodes,  # noqa: E402
                     execute, head_sample, independent_sample, instantiate, root_of,
                     simulate_traces, tail_sample)

HERE = os.path.dirname(os.path.abspath(__file__))
IMG = os.path.join(HERE, "images")
DPI = 120


def save(fig, name):
    fig.tight_layout()
    path = os.path.join(IMG, name)
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def fig_averaged_percentiles():
    groups = fleet_latencies()
    p99s = [exact_quantile(g, 0.99) * 1e3 for g in groups]
    union = [x for g in groups for x in g]
    true = exact_quantile(union, 0.99) * 1e3
    avg = average_of_quantiles(groups, 0.99) * 1e3
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    colors = ["tab:red"] + ["tab:blue"] * (len(groups) - 1)
    a.bar(range(len(groups)), p99s, color=colors)
    a.axhline(avg, color="tab:orange", ls="--", lw=2, label=f"mean of host p99s = {avg:.0f} ms")
    a.axhline(true, color="black", lw=2, label=f"true fleet p99 = {true:.0f} ms")
    a.set_xticks(range(len(groups)))
    a.set_xticklabels([f"h{i}\n{len(g)}" for i, g in enumerate(groups)], fontsize=8)
    a.set_xlabel("host (and requests served); h0 is degraded")
    a.set_ylabel("p99 latency (ms)")
    a.set_title("Per-host p99s: their mean is not the fleet's p99")
    a.legend(loc="upper right", fontsize=9)

    shares = [0.02, 0.05, 0.1, 0.2, 0.3, 0.5, 0.75, 1.0, 1.5, 2.0]
    means, trues = [], []
    for s in shares:
        g = fleet_latencies(bad_share=s)
        means.append(average_of_quantiles(g, 0.99) * 1e3)
        trues.append(exact_quantile([x for h in g for x in h], 0.99) * 1e3)
    b.plot(shares, trues, "o-", color="black", label="true p99 of all requests")
    b.plot(shares, means, "s--", color="tab:orange", label="mean of the 10 host p99s")
    b.set_xscale("log")
    b.set_xlabel("traffic of the degraded host relative to a healthy one (log)")
    b.set_ylabel("p99 latency (ms)")
    b.set_title("The error depends on the traffic mix: too low, then too high")
    b.legend(fontsize=9)
    b.grid(alpha=0.3)
    save(fig, "averaged_percentiles.png")


def fig_sketch_error_vs_memory():
    rng = random.Random(21)
    data = {"lognormal (median 50 ms)": latency_sample(rng, 30_000, "lognormal"),
            "Pareto (heavy tail)": latency_sample(rng, 30_000, "pareto")}
    qs = (0.5, 0.9, 0.99, 0.999)
    fig, axes = plt.subplots(1, 2, figsize=(12.5, 4.8), sharey=True)
    for ax, (label, xs) in zip(axes, data.items()):
        exact = {q: exact_quantile(xs, q) for q in qs}

        def worst(est):
            return max(relative_error(est(q), exact[q]) for q in qs)

        rows = {"Prometheus exponential buckets": [], "Prometheus linear buckets (0-2 s)": [],
                "HDR histogram (buckets used)": [], "DDSketch (buckets used)": []}
        for n in (8, 12, 16, 24, 32, 48, 64, 96, 128, 256):
            factor = (10 / 0.001) ** (1 / (n - 1))
            h = FixedBucketHistogram(exponential_bounds(0.001, factor, n))
            lin = FixedBucketHistogram(linear_bounds(2.0 / n, 2.0 / n, n))
            for x in xs:
                h.add(x)
                lin.add(x)
            rows["Prometheus exponential buckets"].append((n + 1, worst(h.quantile)))
            rows["Prometheus linear buckets (0-2 s)"].append((n + 1, worst(lin.quantile)))
        for p in (2, 3, 4, 5, 6, 7, 8):
            h = HDRHistogram(p)
            for x in xs:
                h.add(int(x * 1e6))
            rows["HDR histogram (buckets used)"].append(
                (len(h.counts), worst(lambda q: h.quantile(q) / 1e6)))
        for alpha in (0.2, 0.1, 0.05, 0.02, 0.01, 0.005, 0.002):
            s = DDSketch(alpha)
            for x in xs:
                s.add(x)
            rows["DDSketch (buckets used)"].append((s.num_buckets(), worst(s.quantile)))
        styles = {"Prometheus exponential buckets": "o-",
                  "Prometheus linear buckets (0-2 s)": "x-",
                  "HDR histogram (buckets used)": "^-", "DDSketch (buckets used)": "s-"}
        for name, pts in rows.items():
            ax.plot([p[0] for p in pts], [p[1] for p in pts], styles[name], label=name)
        prom = FixedBucketHistogram()
        for x in xs:
            prom.add(x)
        ax.plot([12], [worst(prom.quantile)], "*", ms=16, color="tab:red",
                label="Prometheus default buckets (12)")
        ax.set_xscale("log")
        ax.set_yscale("log")
        ax.set_xlabel("buckets (memory)")
        ax.set_title(f"{label}: worst error over p50/p90/p99/p99.9")
        ax.grid(alpha=0.3, which="both")
    axes[0].set_ylabel("worst relative error")
    axes[0].legend(fontsize=8, loc="lower left")
    save(fig, "sketch_error_vs_memory.png")


def fig_gorilla_bits():
    series = realistic_series()
    names, ts, vals, codes = [], [], [], []
    for name, pts in series.items():
        bpp, st = bits_per_point(pts)
        n = len(pts) - 1
        names.append(name.replace(" (", "\n("))
        header = bpp - (st["timestamp_bits"] + st["value_bits"]) / len(pts)
        ts.append(st["timestamp_bits"] / len(pts) + header)
        vals.append(st["value_bits"] / len(pts))
        codes.append([st.get("value_same", 0) / n, st.get("value_reuse_window", 0) / n,
                      st.get("value_new_window", 0) / n])
    fig, (a, b) = plt.subplots(1, 2, figsize=(13, 4.8), gridspec_kw={"width_ratios": [3, 2]})
    x = np.arange(len(names))
    a.bar(x, ts, color="tab:gray", label="timestamp (+ block header)")
    a.bar(x, vals, bottom=ts, color="tab:blue", label="value")
    for i in range(len(names)):
        total = ts[i] + vals[i]
        a.text(i, total + 2, f"{total:.1f} bits\n{128 / total:.0f}x", ha="center", fontsize=8)
    a.axhline(128, color="black", ls=":", label="raw: 64-bit time + 64-bit float = 128")
    a.axhline(1.37 * 8, color="tab:green", ls="--",
              label="Gorilla paper, Facebook production mix: 1.37 B = 11 bits")
    a.set_xticks(x)
    a.set_xticklabels(names, fontsize=8)
    a.set_ylabel("bits per point")
    a.set_ylim(0, 140)
    a.set_title("Gorilla encoding, 720 points at a 60 s scrape (3% jitter)")
    a.legend(fontsize=8, loc="center left")
    codes = np.array(codes)
    labels = ["'0': same value (1 bit)", "'10': reuse previous window",
              "'11': new window (+13 bits header)"]
    left = np.zeros(len(names))
    for j, (lab, col) in enumerate(zip(labels, ("tab:green", "tab:blue", "tab:orange"))):
        b.barh(x, codes[:, j], left=left, color=col, label=lab)
        left += codes[:, j]
    b.set_yticks(x)
    b.set_yticklabels(names, fontsize=8)
    b.set_ylim(len(names) - 0.5, -2.3)
    b.set_xlabel("share of points")
    b.set_title("Which XOR code each value took")
    b.legend(fontsize=7, loc="upper center", ncol=1)
    save(fig, "gorilla_bits.png")


def fig_cardinality():
    ladder = cardinality_ladder()
    fig, ax = plt.subplots(figsize=(11, 4.8))
    names = [l[0] for l in ladder]
    counts = [l[1] for l in ladder]
    colors = ["tab:blue"] * (len(ladder) - 1) + ["tab:red"]
    ax.bar(range(len(ladder)), counts, color=colors)
    ax.set_yscale("log")
    for i, (_, n, gib) in enumerate(ladder):
        mem = f"{gib * 1024:.1f} MiB" if gib < 1 else f"{gib:,.0f} GiB"
        ax.text(i, n * 1.6, f"{n:,.0f}\n{mem}", ha="center", fontsize=8)
    ax.set_xticks(range(len(ladder)))
    ax.set_xticklabels(names, fontsize=8, rotation=15)
    ax.set_ylabel("time series (log)")
    ax.set_ylim(1, 1e13)
    ax.set_title("One latency histogram (14 series per label set): every label multiplies "
                 "(memory at an assumed 4 KiB/series)")
    ax.grid(alpha=0.3, axis="y")
    save(fig, "cardinality.png")


def fig_critical_path():
    plan = instantiate(checkout_service(), random.Random(4))
    tracer = Tracer(11)
    execute(plan, 0.0, None, tracer)
    spans = sorted(tracer.spans, key=lambda s: (s.start, -s.end))
    segs = critical_path(tracer.spans)
    on = critical_path_nodes(tracer.spans)
    fig, (a, b) = plt.subplots(1, 2, figsize=(13, 4.8), gridspec_kw={"width_ratios": [3, 2]})
    for i, s in enumerate(spans):
        a.barh(i, s.duration, left=s.start, color="#c6dbef", edgecolor="tab:blue")
        for span, lo, hi in segs:
            if span is s:
                a.barh(i, hi - lo, left=lo, color="tab:red", height=0.5)
    a.set_yticks(range(len(spans)))
    a.set_yticklabels([("* " if s.node in on else "") + f"{s.service}.{s.name}" for s in spans],
                      fontsize=8)
    a.invert_yaxis()
    a.set_xlabel("time since the request arrived (ms)")
    a.set_title(f"One checkout trace ({root_of(spans).duration:.1f} ms): critical path in red")

    traces, _ = simulate_traces(4000, seed=2)
    share, total = {}, 0.0
    for tr in traces:
        dur = root_of(tr).duration
        total += dur
        for span, lo, hi in critical_path(tr):
            share[span.service] = share.get(span.service, 0.0) + (hi - lo)
    items = sorted(share.items(), key=lambda kv: kv[1])
    print("    critical-path share: " + ", ".join(f"{k} {v / total:.0%}" for k, v in items[::-1]))
    b.barh([k for k, _ in items], [v / total for _, v in items], color="tab:red")
    for i, (_, v) in enumerate(items):
        b.text(v / total + 0.005, i, f"{v / total:.0%}", va="center", fontsize=8)
    b.set_xlabel("share of total end-to-end latency on the critical path")
    b.set_title("4,000 traces: where the time goes")
    b.set_xlim(0, max(v / total for _, v in items) * 1.2)
    save(fig, "critical_path.png")


def fig_sampling():
    traces, _ = simulate_traces(20_000, seed=1)
    n = len(traces)
    errors = sum(1 for tr in traces if any(s.error for s in tr))
    slow = sorted(root_of(tr).duration for tr in traces)[int(0.99 * n)]
    ps = [0.001, 0.003, 0.01, 0.03, 0.1, 0.3, 1.0]
    head_vol, head_err, tail_vol, tail_err = [], [], [], []
    for p in ps:
        h = head_sample(traces, p)
        t = tail_sample(traces, p, slow)
        head_vol.append(len(h) / n)
        head_err.append(sum(1 for tr in h if any(s.error for s in tr)) / errors)
        tail_vol.append(len(t) / n)
        tail_err.append(sum(1 for tr in t if any(s.error for s in tr)) / errors)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.6))
    a.plot(head_vol, head_err, "o-", label="head sampling (decided at the root)")
    a.plot(tail_vol, tail_err, "s-", color="tab:red",
           label="tail sampling (keep errors + slower than p99, then p)")
    for p, x, y in zip(ps, head_vol, head_err):
        a.annotate(f"p={p:g}", (x, y), textcoords="offset points", xytext=(4, -10), fontsize=7)
    a.set_xscale("log")
    a.set_xlabel("traces stored (fraction of all traces, log)")
    a.set_ylabel("error traces kept")
    a.set_title(f"{n:,} traces, {errors} errors ({errors / n:.1%}): what you keep")
    a.legend(fontsize=8, loc="center left")
    a.grid(alpha=0.3, which="both")

    pp = np.linspace(0.05, 1.0, 20)
    for k in (3, 10, 30):
        b.plot(pp, pp ** k, label=f"independent coin per service, {k} spans: p^{k}")
    b.plot(pp, pp, "k--", label="propagated decision (traceparent flag): p")
    sim_p = [0.6, 0.7, 0.8, 0.9, 0.95]
    sim = [independent_sample(traces, p, seed=3)[1] / n for p in sim_p]
    b.plot(sim_p, sim, "o", color="tab:orange", mfc="none",
           label="measured: checkout traces (10 spans)")
    b.set_xlabel("per-service sampling probability p")
    b.set_ylabel("fraction of requests with a COMPLETE trace")
    b.set_title("Why the sampling decision must travel with the context")
    b.legend(fontsize=8)
    b.grid(alpha=0.3)
    save(fig, "sampling.png")


def fig_burn_rate_detection():
    rules = WORKBOOK_PAGE + WORKBOOK_TICKET + [AlertRule("5m @1x (naive)", 5, 0, 1.0)]
    es = np.logspace(math.log10(0.0011), 0, 200)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.8))
    colors = ("tab:red", "tab:orange", "tab:blue", "tab:gray")
    for r, c in zip(rules, colors):
        t = [detection_time_formula(r.burn, r.long_min, e) for e in es]
        a.plot(es * 100, t, color=c, label=f"{r.name}: threshold {r.threshold:.2%}")
        used = [r.burn * r.long_min / 43200 * 100 if math.isfinite(x) else np.nan for x in t]
        b.plot(es * 100, used, color=c, label=r.name)
    for r, c in zip(rules[:2], colors):
        sim_e, sim_t = [], []
        for e in (1.0, 0.3, 0.1, 0.03, 0.02, 0.01):
            if e < r.threshold:
                continue
            tl = make_timeline(noise=False, background=0.0, minutes=r.long_min * 3,
                               incidents=[Incident(r.long_min, r.long_min * 2, e)])
            first = next((m for m, f in enumerate(evaluate(tl, [r])) if f), None)
            if first is not None:
                sim_e.append(e * 100)
                sim_t.append(first - r.long_min + 1)
        a.plot(sim_e, sim_t, "o", color=c, mfc="none")
    a.set_xscale("log")
    a.set_yscale("log")
    a.set_xlabel("error ratio during the incident (%)")
    a.set_ylabel("minutes until the alert fires")
    a.set_title("Detection time = burn x budget x window / error ratio\n(circles: simulated, "
                "1-min resolution)")
    a.legend(fontsize=8)
    a.grid(alpha=0.3, which="both")
    b.set_xscale("log")
    b.set_yscale("log")
    b.set_xlabel("error ratio during the incident (%)")
    b.set_ylabel("% of the 30-day budget spent when it fires")
    b.set_title("Budget spent at detection is a constant per rule\n(2%, 5%, 10%: the SRE "
                "workbook table)")
    b.legend(fontsize=8)
    b.grid(alpha=0.3, which="both")
    save(fig, "burn_rate_detection.png")


def fig_burn_rate_timeline():
    start = 10 * 1440 + 480
    incidents = [Incident(start, 35, 0.04), Incident(start + 300, 300, 0.01)]
    tl = make_timeline(seed=5, incidents=incidents)
    lo, hi = start - 120, start + 660
    mins = np.arange(lo, hi)
    per_min = [tl.errors[m] / tl.requests[m] for m in mins]
    r5 = [tl.ratio(m, 5) for m in mins]
    r60 = [tl.ratio(m, 60) for m in mins]
    r30 = [tl.ratio(m, 30) for m in mins]
    r360 = [tl.ratio(m, 360) for m in mins]
    fig, (a, b) = plt.subplots(2, 1, figsize=(12, 6.4), sharex=True,
                               gridspec_kw={"height_ratios": [3, 1.3]})
    hours = (mins - start) / 60
    a.plot(hours, np.array(per_min) * 100, color="lightgray", lw=0.8, label="per minute")
    a.plot(hours, np.array(r5) * 100, color="tab:pink", lw=1, label="5 min window")
    a.plot(hours, np.array(r60) * 100, color="tab:red", lw=2, label="1 h window")
    a.plot(hours, np.array(r30) * 100, color="tab:cyan", lw=1, label="30 min window")
    a.plot(hours, np.array(r360) * 100, color="tab:blue", lw=2, label="6 h window")
    a.axhline(14.4 * BUDGET * 100, color="tab:red", ls="--", lw=1, label="14.4x = 1.44%")
    a.axhline(6 * BUDGET * 100, color="tab:blue", ls="--", lw=1, label="6x = 0.6%")
    a.set_ylabel("error ratio (%)")
    a.set_ylim(0, 5)
    a.set_title("A 35-min outage at 4% errors, then a 5-hour slow burn at 1%")
    a.legend(fontsize=8, ncol=4, loc="upper right")
    a.grid(alpha=0.3)
    sets = [("1h @14.4x alone", [AlertRule("1h", 60, 0, 14.4)]),
            ("1h/5m @14.4x", [WORKBOOK_PAGE[0]]),
            ("6h/30m @6x", [WORKBOOK_PAGE[1]])]
    for row, (name, rules) in enumerate(sets):
        f = evaluate(tl, rules)
        on = [f[m] for m in mins]
        fired = [m for m in mins if f[m]]
        for inc in incidents:
            hit = [m for m in fired if inc.start <= m < inc.end + 60]
            if hit:
                last = max(hit)
                print(f"    {name:16s} incident at {(inc.start - start) / 60:.0f} h: fires "
                      f"+{hit[0] - inc.start + 1} min (budget spent "
                      f"{tl.budget_used(inc.start, hit[0] + 1):.1%}), stops "
                      f"{last + 1 - inc.end:+d} min after the end")
            else:
                print(f"    {name:16s} incident at {(inc.start - start) / 60:.0f} h: no page "
                      f"(it spent {tl.budget_used(inc.start, inc.end):.1%})")
        b.fill_between(hours, row - 0.35, row + 0.35, where=on, color="tab:red", step="post")
    for inc in incidents:
        b.axvspan((inc.start - start) / 60, (inc.end - start) / 60, color="gold", alpha=0.3)
    b.set_yticks(range(len(sets)))
    b.set_yticklabels([s[0] for s in sets], fontsize=8)
    b.set_xlabel("hours since the outage started (yellow = incident in progress)")
    b.set_title("When each rule pages (red)", fontsize=10)
    save(fig, "burn_rate_timeline.png")


def fig_alert_strategies():
    totals = compare_strategies()
    names = list(STRATEGIES)
    fig, axes = plt.subplots(1, 4, figsize=(13, 4.4), sharey=True)
    y = np.arange(len(names))
    data = [("pages in 6 months", [totals[k].pages for k in names], "tab:gray", "{:.0f}"),
            ("precision (pages that were real)", [totals[k].precision for k in names],
             "tab:green", "{:.0%}"),
            ("recall (incidents >= 2% budget paged)", [totals[k].recall for k in names],
             "tab:blue", "{:.0%}"),
            ("median reset after the fix (min)", [median(totals[k].reset_minutes)
                                                  for k in names], "tab:red", "{:.0f}")]
    for ax, (title, vals, col, fmt) in zip(axes, data):
        ax.barh(y, vals, color=col)
        for i, v in enumerate(vals):
            ax.text(v, i, " " + fmt.format(v), va="center", fontsize=8)
        ax.set_title(title, fontsize=9)
        ax.set_xlim(0, max(vals) * 1.35 if max(vals) > 0 else 1)
    axes[0].set_yticks(y)
    axes[0].set_yticklabels(names, fontsize=8)
    axes[0].invert_yaxis()
    fig.suptitle("Alert rules on the same 6 simulated months (12 random incidents each, "
                 "diurnal traffic, deploy blips)", fontsize=10)
    save(fig, "alert_strategies.png")


def fig_peeking():
    looks = list(range(1, 21))
    exact = [crossing_probability([1.959964] * k) for k in looks]
    first = peeking_simulation(experiments=4000)
    sim_k = [1, 2, 3, 5, 7, 10, 15, 20]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.8))
    a.plot(looks, [e * 100 for e in exact], "-", color="tab:red",
           label="peeking at |z| > 1.96: exact (grid recursion)")
    a.plot(sim_k, [false_positive_rate(first, k) * 100 for k in sim_k], "o", color="tab:red",
           mfc="none", label="peeking: 4,000 simulated A/A tests")
    pocock = {k: group_sequential_constant("pocock", k) for k in (2, 5, 10)}
    for k, c in pocock.items():
        fp = false_positive_rate(peeking_simulation(looks=k, bounds=[c] * k, seed=1), k)
        a.plot(k, fp * 100, "s", color="tab:green",
               label="Pocock boundary (simulated)" if k == 2 else None)
        a.annotate(f"c = {c:.3f}", (k, fp * 100), textcoords="offset points", xytext=(5, 6),
                   fontsize=8, color="tab:green")
    a.axhline(5, color="k", ls="--", lw=1, label="the 5% you think you have")
    a.set_xlabel("number of looks (one z-test per day)")
    a.set_ylabel("false positive rate (%), no real effect")
    a.set_title("Peeking turns a 5% test into a 25% test")
    a.set_xticks([1, 2, 5, 10, 15, 20])
    a.set_ylim(0, 30)
    a.legend(fontsize=8, loc="upper left")
    a.grid(alpha=0.3)

    rng = random.Random(11)
    draw = binomial_sampler(1000, 0.05)
    days = np.arange(1, 21)
    crossed_n = back_n = 0
    for _ in range(60):
        ct = cc = 0
        path = []
        for d in days:
            ct += draw(rng)
            cc += draw(rng)
            n = d * 1000
            p = (ct + cc) / (2 * n)
            path.append((ct - cc) / n / math.sqrt(p * (1 - p) * 2 / n))
        crossed = any(abs(z) > 1.959964 for z in path)
        if crossed:
            crossed_n += 1
            back_n += abs(path[-1]) < 1.959964
            b.plot(days, path, color="tab:red", lw=1.2)
        else:
            b.plot(days, path, color="tab:gray", lw=0.5, alpha=0.5)
    print(f"    peeking paths: {crossed_n}/60 crossed 1.96 on some day, {back_n} end inside")
    c20 = group_sequential_constant("pocock", 20)
    obf20 = boundaries("obrien-fleming", 20, group_sequential_constant("obrien-fleming", 20))
    for sign in (1, -1):
        b.axhline(sign * 1.959964, color="k", ls="--", lw=1,
                  label="1.96 (fixed-horizon threshold)" if sign > 0 else None)
        b.axhline(sign * c20, color="tab:green", lw=1.2,
                  label=f"Pocock, 20 looks: {c20:.2f}" if sign > 0 else None)
        b.plot(days, [sign * x for x in obf20], color="tab:blue", lw=1.2,
               label="O'Brien-Fleming, 20 looks" if sign > 0 else None)
    b.set_ylim(-5, 5)
    b.set_xticks([1, 5, 10, 15, 20])
    b.set_xlabel("day of the A/A test (1,000 users per arm per day)")
    b.set_ylabel("z statistic (treatment - control)")
    b.set_title(f"60 A/A tests: {crossed_n} (red) were 'significant' on some day,\n"
                f"{back_n} of them end back inside 1.96")
    b.legend(fontsize=8, loc="lower right")
    b.grid(alpha=0.3)
    save(fig, "peeking.png")


def fig_cuped():
    rhos = [i / 10 for i in range(10)]
    ratios = []
    for rho in rhos:
        runs = cuped_experiments(rho, seed=int(rho * 10))
        ratios.append(variance_of([r["cuped"] for r in runs]) /
                      variance_of([r["plain"] for r in runs]))
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.8))
    grid = np.linspace(0, 0.95, 100)
    a.plot(grid, 1 - grid ** 2, "-", color="tab:blue", label="theory: 1 - rho^2")
    a.plot(rhos, ratios, "o", color="tab:blue", mfc="none",
           label="measured: 500 experiments x 100 users/arm each")
    a.axhline(0.5, color="tab:gray", ls=":", lw=1)
    a.annotate("Bing: ~50% (Deng et al. 2013)\n= half the users for the same power",
               (0.71, 0.5), textcoords="offset points", xytext=(-150, -40), fontsize=8,
               arrowprops=dict(arrowstyle="->", color="tab:gray"))
    a.set_xlabel("correlation between pre-period X and in-experiment Y (rho)")
    a.set_ylabel("variance of the effect estimate,\nCUPED / plain (= users needed)")
    a.set_title("CUPED removes the part of Y that X already predicted")
    a.legend(fontsize=8, loc="lower left")
    a.grid(alpha=0.3)

    plain = cuped_experiments(0.7, seed=7)
    bad = cuped_experiments(0.7, post_treatment=True)
    bins = np.linspace(-1.2, 1.6, 36)
    b.hist([r["plain"] for r in plain], bins=bins, alpha=0.45, color="tab:gray",
           label="plain difference in means")
    b.hist([r["cuped"] for r in plain], bins=bins, alpha=0.6, color="tab:blue",
           label="CUPED, pre-period covariate (rho 0.7)")
    b.hist([r["cuped"] for r in bad], bins=bins, histtype="step", lw=1.8, color="tab:red",
           label="CUPED on an IN-experiment covariate")
    b.axvline(0.3, color="k", ls="--", lw=1, label="true effect 0.3")
    b.set_xlabel("estimated treatment effect (500 experiments, 100 users/arm)")
    b.set_ylabel("experiments")
    b.set_title("Same truth: CUPED narrows the estimate;\na post-treatment covariate erases it")
    b.legend(fontsize=8, loc="upper left")
    b.grid(alpha=0.3)
    save(fig, "cuped.png")


def main():
    os.makedirs(IMG, exist_ok=True)
    fig_averaged_percentiles()
    fig_sketch_error_vs_memory()
    fig_gorilla_bits()
    fig_cardinality()
    fig_critical_path()
    fig_sampling()
    fig_burn_rate_detection()
    fig_burn_rate_timeline()
    fig_alert_strategies()
    fig_peeking()
    fig_cuped()


if __name__ == "__main__":
    main()
