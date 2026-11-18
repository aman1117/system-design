"""
Correctness checks for everything in observability/: every sketch, encoder, sampler and
alert rule is compared with a brute-force reference, a closed-form formula or an invariant,
over seeded random trials. Negative controls show that the broken variants fail.

  1. Percentiles and histograms: bucket merge == histogram of the union; histogram_quantile
     lands in the right bucket; the mean of per-host p99s is NOT the p99 (negative control)
  2. DDSketch and HDR: relative error <= alpha for every quantile of 5 distributions;
     merge == sketch of the union; collapsing keeps the tail exact-to-alpha; fixed buckets
     break the relative-error bound (negative control)
  3. Gorilla: decode(encode(x)) == x bit for bit (NaN payloads, -0.0, inf, every timestamp
     code), compression ratios on realistic series
  4. Metrics: increase() survives counter resets (last - first does not); exposition format
     invariants; cardinality == brute-force enumeration
  5. Tracing: traceparent round trip and validation; propagation forms one tree per trace;
     critical path from timestamps == brute-force longest path; head vs tail sampling;
     independent per-service sampling breaks traces (negative control)
  6. SLOs: the SRE workbook burn-rate table; budget consumed = burn * window / period;
     detection time == closed form; no page on a noisy healthy month (the naive threshold
     pages hundreds of times: negative control); multiwindow alerts reset fast
  7. Wide events: dynamic sampling keeps every error, weighted counts are unbiased, and only
     it finds the needle
  8. Logging pipeline: scrub() removes every planted secret and keeps look-alikes (the naive
     regex does neither: negative control); full-text and label-only queries == grep
  9. Experiments: chi-square tail == closed forms; hash assignment is uniform and independent
     across salts (a reused salt is not: negative control); the SRM gate catches a lossy
     treatment; peeking false positives == the grid recursion == simulation (and are far
     above 5%: negative control); Pocock/O'Brien-Fleming constants == published tables;
     CUPED variance == (1 - rho^2) x plain, unbiased, while an in-experiment covariate erases
     the effect (negative control); the sample-size formula delivers 80% power; the delta-method
     variance of a per-page-view ratio == its simulated spread, while a per-page-view binomial
     SE inflates A/A false positives (negative control); Benjamini-Hochberg == adjusted-p
     reference and holds the FDR, while 20 uncorrected metrics find false wins (negative control)

Run:
    python observability/observability_check.py
"""
from __future__ import annotations

import itertools
import math
import random
import time

from events import (NEEDLE_CUSTOMER, dynamic_sample, estimate_counts, exact_counts,
                    find_needle, make_events, uniform_sample)
from experiments import (assign, benjamini_hochberg, bh_adjusted, boundaries, chi2_sf,
                         crossing_probability, cuped_experiments, false_positive_rate,
                         group_sequential_constant, independence_test,
                         multiple_metrics_simulation, normal_cdf, peeking_simulation,
                         power_simulation, ratio_aa_experiments, required_sample_size,
                         srm_scenario, srm_test, two_look_reference, variance_of)
from gorilla import bits_per_point, bits_to_float, decode, encode, float_to_bits, \
    realistic_series
from logs import FullTextIndex, LabelIndex, grep, make_logs, naive_scrub, scrub, scrub_quality
from metrics import Counter, Histogram, Registry, increase, naive_increase, scrape, \
    series_count
from sketches import (DDSketch, FixedBucketHistogram, HDRHistogram, average_of_quantiles,
                      exact_quantile, fleet_latencies, latency_sample, relative_error)
from slo import (BUDGET, PERIOD_MIN, STRATEGIES, WORKBOOK_PAGE, AlertRule, Incident,
                 budget_consumed, burn_rate_for, detection_time_formula, episodes, evaluate,
                 make_timeline)
from tracing import (SpanContext, Tracer, critical_path, critical_path_nodes, execute,
                     format_traceparent, head_sample, independent_sample, instantiate,
                     longest_path_bruteforce, parse_traceparent, random_call_tree, root_of,
                     simulate_traces, tail_sample)

RESULTS = []
QS = (0.0, 0.01, 0.1, 0.25, 0.5, 0.75, 0.9, 0.95, 0.99, 0.999, 1.0)


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def check_histograms():
    print("\n1. Percentiles and fixed-bucket histograms")
    rng = random.Random(1)
    same, in_bucket, trials = True, True, 0
    for trial in range(30):
        parts = [latency_sample(rng, rng.randint(50, 500), kind)
                 for kind in ("lognormal", "exponential", "bimodal")]
        merged = FixedBucketHistogram()
        for p in parts:
            h = FixedBucketHistogram()
            for x in p:
                h.add(x)
            merged.merge(h)
        union = FixedBucketHistogram()
        allx = [x for p in parts for x in p]
        for x in allx:
            union.add(x)
        same &= merged.counts == union.counts and merged.count == union.count
        for q in (0.5, 0.9, 0.99):
            est, true = union.quantile(q), exact_quantile(allx, q)
            b = union.bounds
            i_est = sum(1 for u in b if u < est)
            i_true = sum(1 for u in b if u < true)
            # interpolation stays inside the bucket that holds the true quantile (or its
            # neighbour, since rank q*n and floor(q*(n-1)) can straddle a bucket edge)
            in_bucket &= abs(i_est - i_true) <= 1
            trials += 1
    report("merged bucket counts == histogram of the union", same, "30 trials x 3 hosts")
    report("histogram_quantile() lands in the true quantile's bucket", in_bucket,
           f"{trials} quantiles; error is bounded by the bucket width, not by alpha")

    groups = fleet_latencies()
    union = [x for g in groups for x in g]
    avg, true = average_of_quantiles(groups, 0.99), exact_quantile(union, 0.99)
    merged = DDSketch(0.01)
    for g in groups:
        s = DDSketch(0.01)
        for x in g:
            s.add(x)
        merged.merge(s)
    est = merged.quantile(0.99)
    report("negative control: mean of per-host p99s is not the fleet p99",
           relative_error(avg, true) > 0.10 and relative_error(est, true) <= 0.01,
           f"mean of p99s {avg * 1e3:.0f} ms vs true {true * 1e3:.0f} ms "
           f"({relative_error(avg, true):.0%} off); merged sketches {est * 1e3:.0f} ms")


def check_sketches():
    print("\n2. DDSketch and HDR histogram")
    rng = random.Random(2)
    worst, n_q = 0.0, 0
    kinds = ("lognormal", "exponential", "uniform", "pareto", "bimodal")
    for alpha in (0.005, 0.01, 0.05):
        for kind in kinds:
            xs = latency_sample(rng, 5000, kind)
            s = DDSketch(alpha)
            for x in xs:
                s.add(x)
            for q in QS:
                err = relative_error(s.quantile(q), exact_quantile(xs, q)) / alpha
                worst = max(worst, err)
                n_q += 1
    report("DDSketch: |estimate - exact| <= alpha * exact for every quantile",
           worst <= 1.0 + 1e-9,
           f"{n_q} quantiles, 5 distributions, alpha 0.5%/1%/5%: worst = {worst:.3f} alpha")

    equal = True
    for trial in range(20):
        parts = [latency_sample(rng, rng.randint(1, 800), rng.choice(kinds)) for _ in range(4)]
        sketches = []
        for p in parts:
            s = DDSketch(0.01)
            for x in p:
                s.add(x)
            sketches.append(s)
        order = list(range(4))
        rng.shuffle(order)
        merged = DDSketch(0.01)
        for i in order:
            merged.merge(sketches[i])
        whole = DDSketch(0.01)
        for x in itertools.chain(*parts):
            whole.add(x)
        equal &= merged.bins == whole.bins and merged.count == whole.count
    report("DDSketch: merge (any order) == sketch of the union, bucket for bucket", equal,
           "20 trials x 4 sketches")

    xs = latency_sample(rng, 20_000, "lognormal")
    full, capped = DDSketch(0.01), DDSketch(0.01, max_buckets=120)
    for x in xs:
        full.add(x)
        capped.add(x)
    tail_ok = all(relative_error(capped.quantile(q), exact_quantile(xs, q)) <= 0.01
                  for q in (0.75, 0.9, 0.99, 0.999))
    low_err = relative_error(capped.quantile(0.01), exact_quantile(xs, 0.01))
    report("DDSketch collapsing: 120 buckets keep p75..p99.9 within alpha, p1 pays",
           tail_ok and capped.collapsed and low_err > 0.01,
           f"{full.num_buckets()} -> {capped.num_buckets()} buckets, p1 error {low_err:.0%}")

    worst_hdr = 0.0
    for p_bits in (5, 7, 10):
        h = HDRHistogram(p_bits)
        vals = [int(x * 1e6) for x in latency_sample(rng, 5000, "pareto")]
        for v in vals:
            h.add(v)
        bound = 2 ** -(p_bits + 1)
        for q in QS:
            err = relative_error(h.quantile(q), exact_quantile(vals, q)) / bound
            worst_hdr = max(worst_hdr, err)
    report("HDR: relative error <= 2^-(p+1) for every quantile", worst_hdr <= 1.0,
           f"p = 5, 7, 10 on Pareto latencies in us: worst = {worst_hdr:.3f} x bound")

    xs = latency_sample(rng, 20_000, "pareto")
    prom, dd = FixedBucketHistogram(), DDSketch(0.01)
    for x in xs:
        prom.add(x)
        dd.add(x)
    errs = {q: relative_error(prom.quantile(q), exact_quantile(xs, q)) for q in (0.99, 0.999)}
    report("negative control: default Prometheus buckets break a 1% relative-error bound",
           max(errs.values()) > 0.05,
           f"Pareto tail: p99 off {errs[0.99]:.0%}, p99.9 off {errs[0.999]:.0%}; DDSketch "
           f"{relative_error(dd.quantile(0.999), exact_quantile(xs, 0.999)):.2%}")


def check_gorilla():
    print("\n3. Gorilla compression")
    rng = random.Random(3)
    specials = [0.0, -0.0, float("inf"), float("-inf"), 5e-324, 1.7976931348623157e308,
                bits_to_float(0x7FF8000000000001), bits_to_float(0xFFF0000000DEAD01), 1.0, 1.0]
    exact, stats_all, n_points = True, {}, 0
    for trial in range(60):
        t = rng.randrange(1 << 40)
        pts = []
        for i in range(rng.randint(1, 300)):
            pts.append((t, rng.choice(specials) if rng.random() < 0.2 else
                        rng.choice((rng.random(), float(rng.randint(0, 9)), rng.gauss(0, 1e6)))))
            jump = rng.choice((0, 0, 0, 1, -1, 50, -60, 200, -250, 2000, -2000, 100000))
            t += 60 + rng.randint(-5, 5) if i == 0 else max(0, 60 + jump)
        st = {}
        back = decode(encode(pts, st))
        exact &= [(a, float_to_bits(b)) for a, b in back] == \
            [(a, float_to_bits(b)) for a, b in pts]
        for k, v in st.items():
            stats_all[k] = stats_all.get(k, 0) + v
        n_points += len(pts)
    paths = [k for k in ("dod_zero", "dod_7bit", "dod_9bit", "dod_12bit", "dod_32bit",
                         "value_same", "value_reuse_window", "value_new_window")
             if stats_all.get(k)]
    report("decode(encode(x)) == x bit for bit (NaN payloads, -0.0, inf, subnormals)", exact,
           f"60 blocks, {n_points:,} points")
    report("every timestamp and value code path exercised", len(paths) == 8,
           ", ".join(f"{k}={stats_all[k]}" for k in paths[:5]))

    series = realistic_series()
    bpp = {name: bits_per_point(pts)[0] for name, pts in series.items()}
    ts_bits = bits_per_point(series["constant (up, limits)"])[1]["timestamp_bits"] / 719
    ok = (bpp["constant (up, limits)"] < 4 and bpp["integer gauge (connections)"] < 8
          and bpp["counter (requests_total)"] < 32 and ts_bits < 2.5
          and bpp["random float64 (worst case)"] > 50)
    report("compression on realistic series (raw = 128 bits/point)", ok,
           ", ".join(f"{k.split(' (')[0]} {v:.1f}" for k, v in bpp.items())
           + f" bits/pt; timestamps {ts_bits:.2f} bits")


def check_metrics():
    print("\n4. Metric types, counter resets and cardinality")
    good = bad = 0
    worst_good, best_bad = 0.0, 1.0
    for seed in range(10):
        samples, truth = scrape(seed=seed, restarts=1 + seed % 4)
        e1 = abs(increase(samples) - truth) / truth
        e2 = abs(naive_increase(samples) - truth) / truth
        worst_good, best_bad = max(worst_good, e1), min(best_bad, e2)
    report("increase() with reset detection matches the requests served", worst_good < 0.01,
           f"10 scrapes, 1-4 restarts: worst error {worst_good:.2%} (crash-lost requests)")
    report("negative control: last - first ignores restarts", best_bad > 0.2,
           f"best case still {best_bad:.0%} off")

    reg = Registry()
    c = reg.register(Counter("req_total", "r"))
    h = reg.register(Histogram("lat_seconds", "l", [0.1, 0.5, 1.0]))
    rng = random.Random(4)
    n = {"a": 0, "b": 0}
    for _ in range(500):
        svc = rng.choice("ab")
        n[svc] += 1
        c.inc(svc=svc)
        h.observe(rng.expovariate(2.0), svc=svc)
    text = reg.render()
    lines = [l for l in text.splitlines() if l.startswith("lat_seconds_bucket")]
    mono, inf_ok = True, True
    for svc in "ab":
        vals = [float(l.split()[-1]) for l in lines if f'svc="{svc}"' in l]
        mono &= all(x <= y for x, y in zip(vals, vals[1:]))
        inf_ok &= vals[-1] == n[svc] and f'req_total{{svc="{svc}"}} {n[svc]}' in text
    report("exposition: cumulative buckets monotone, +Inf == _count == counter", mono and inf_ok,
           f"{len(text.splitlines())} lines, {h.series()} histogram series")

    labels = {"service": 3, "endpoint": 4, "status": 5, "region": 2}
    brute = len(list(itertools.product(*[range(v) for v in labels.values()])))
    report("cardinality == product of label cardinalities", series_count(labels) == brute,
           f"{brute} series; one more label of 1,000 values -> {series_count(labels) * 1000:,}")


def check_tracing():
    print("\n5. Tracing: propagation, critical path and sampling")
    rng = random.Random(5)
    rt = all(parse_traceparent(format_traceparent(SpanContext(t, s, f))) ==
             SpanContext(t, s, f)
             for t, s, f in ((rng.getrandbits(128) | 1, rng.getrandbits(64) | 1,
                              rng.random() < 0.5) for _ in range(500)))
    bad = ["00-" + "0" * 32 + "-00f067aa0ba902b7-01",
           "00-4bf92f3577b34da6a3ce929d0e0e4736-" + "0" * 16 + "-01",
           "ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
           "00-4BF92F3577B34DA6A3CE929D0E0E4736-00f067aa0ba902b7-01",
           "00-4bf92f3577b34da6a3ce929d0e0e473-00f067aa0ba902b7-01", "garbage"]
    rejected = all(parse_traceparent(b) is None for b in bad)
    report("traceparent: 500 round trips; malformed headers rejected", rt and rejected,
           f"{len(bad)} invalid: zero ids, version ff, uppercase, short id, garbage")

    traces, plans = simulate_traces(3000, seed=6)
    tree_ok = True
    for tr in traces:
        ids = {s.span_id for s in tr}
        roots = [s for s in tr if s.parent_id is None]
        tree_ok &= (len(roots) == 1 and all(s.trace_id == roots[0].trace_id for s in tr)
                    and all(s.parent_id in ids for s in tr if s.parent_id is not None)
                    and len(tr) == 10)
    report("propagation: one root, one trace id, every parent exists", tree_ok,
           f"{len(traces):,} traces x 10 spans")

    same_len = same_set = True
    sizes = []
    for i in range(150):
        r = random.Random(100 + i)
        plan = instantiate(random_call_tree(r, depth=3, max_stages=2, max_fanout=2), r)
        tracer = Tracer(i)
        execute(plan, 0.0, None, tracer)
        length, nodes = longest_path_bruteforce(plan)
        segs = critical_path(tracer.spans)
        root = root_of(tracer.spans)
        same_len &= abs(sum(b - a for _, a, b in segs) - length) < 1e-9 \
            and abs(root.duration - length) < 1e-9
        same_set &= critical_path_nodes(tracer.spans) == nodes
        sizes.append(len(tracer.spans))
    report("critical path length == brute-force longest path == root duration", same_len,
           f"150 random call trees, {min(sizes)}-{max(sizes)} spans")
    report("critical path spans == brute-force longest path spans", same_set,
           "uses span timestamps only, no knowledge of the call graph")

    n = len(traces)
    errors = [tr for tr in traces if any(s.error for s in tr)]
    slow = sorted(root_of(tr).duration for tr in traces)[int(0.99 * n)]
    p = 0.25
    head = head_sample(traces, p)
    head_err = sum(1 for tr in head if any(s.error for s in tr))
    sd_all = math.sqrt(n * p * (1 - p))
    sd_err = math.sqrt(len(errors) * p * (1 - p))
    report("head sampling keeps ~p of traces and ~p of error traces",
           abs(len(head) - n * p) < 4 * sd_all and abs(head_err - len(errors) * p) < 4 * sd_err,
           f"p = {p}: {len(head) / n:.1%} of traces, {head_err}/{len(errors)} errors")
    tail = tail_sample(traces, 0.01, slow)
    tail_err = sum(1 for tr in tail if any(s.error for s in tr))
    tail_slow = sum(1 for tr in tail if root_of(tr).duration > slow)
    n_slow = sum(1 for tr in traces if root_of(tr).duration > slow)
    report("tail sampling keeps 100% of error and slow traces", tail_err == len(errors)
           and tail_slow == n_slow, f"{tail_err}/{len(errors)} errors, {tail_slow}/{n_slow} "
           f"slower than p99 {slow:.0f} ms, at {len(tail) / n:.1%} of the volume")
    any_kept, complete = independent_sample(traces, 0.5)
    report("negative control: per-service coin flips leave almost no complete trace",
           complete / n < 0.005 and any_kept / n > 0.99,
           f"{complete / n:.2%} complete (0.5^10 = {0.5 ** 10:.2%}), "
           f"{any_kept / n:.1%} partial")


def check_slo():
    print("\n6. SLOs, error budgets and burn-rate alerts")
    table = [(0.02, 60, 14.4), (0.05, 360, 6.0), (0.10, 3 * 1440, 1.0)]
    ok = all(abs(burn_rate_for(f, w) - b) < 1e-9 for f, w, b in table)
    report("SRE workbook table: 2% in 1h -> 14.4x, 5% in 6h -> 6x, 10% in 3d -> 1x", ok,
           " | ".join(f"{f:.0%}*720h/{w // 60}h = {burn_rate_for(f, w):g}" for f, w, b in table))

    worst = 0.0
    for burn, window in ((14.4, 60), (6.0, 360), (1.0, 4320), (100.0, 5)):
        start = 5000
        tl = make_timeline(noise=False, background=0.0,
                           incidents=[Incident(start, window, burn * BUDGET)])
        worst = max(worst, abs(tl.budget_used(start, start + window)
                               - budget_consumed(burn, window)))
    report("budget consumed in the simulation == burn * window / period", worst < 1e-12,
           f"4 burn/window pairs, worst difference {worst:.1e}")

    rule = WORKBOOK_PAGE[0]
    det_ok, cells = True, []
    for e in (1.0, 0.1, 0.03):
        start = 2000
        tl = make_timeline(noise=False, background=0.0, minutes=4000,
                           incidents=[Incident(start, 300, e)])
        first = next(m for m, f in enumerate(evaluate(tl, [rule])) if f)
        measured = first - start + 1                  # minute m covers [m, m+1)
        expected = detection_time_formula(rule.burn, rule.long_min, e)
        det_ok &= math.ceil(expected - 1e-9) == measured
        used = tl.budget_used(start, first + 1)
        cells.append(f"{e:.0%}: {measured} min (formula {expected:.2f}), budget {used:.1%}")
    report("1h/5m @14.4x detection time == ceil(14.4 * 0.1% * 60 min / e)", det_ok,
           "; ".join(cells))

    tl = make_timeline(seed=11)
    pages = {name: len(episodes(evaluate(tl, rules))) for name, rules in STRATEGIES.items()
             if name.startswith(("workbook", "ratio > SLO"))}
    wb = pages["workbook: 1h/5m@14.4 + 6h/30m@6"]
    naive = pages["ratio > SLO over 5m"]
    report("healthy but noisy month (diurnal traffic, deploy blips): workbook rules never page",
           wb == 0, f"{tl.budget_used():.0%} of budget used by background errors and blips")
    report("negative control: 'error ratio > 0.1% over 5 min' pages on that same month",
           naive >= 30, f"{naive} pages in 30 days, none of them actionable")

    inc = Incident(3000, 90, 0.05)
    tl = make_timeline(noise=False, background=0.0001, minutes=6000, incidents=[inc])
    resets = {}
    for name, rules in (("multi", [rule]), ("single", [AlertRule("1h", 60, 0, 14.4)])):
        eps = episodes(evaluate(tl, rules))
        resets[name] = eps[-1][1] - inc.end
    report("short window makes the alert reset fast after the incident ends",
           resets["multi"] <= rule.short_min and resets["single"] >= 30,
           f"1h/5m stops {resets['multi']} min after the fix; 1h alone keeps paging "
           f"{resets['single']} min")


def check_events():
    print("\n7. Wide events and dynamic sampling")
    events = make_events()
    errors = sum(1 for e in events if e["status"] >= 500)
    dyn = dynamic_sample(events, 200)
    uni = uniform_sample(events, 20)
    kept_err_dyn = sum(1 for e in dyn if e["status"] >= 500)
    kept_err_uni = sum(1 for e in uni if e["status"] >= 500)
    report("dynamic sampling keeps every error at ~the cost of uniform 1/20",
           kept_err_dyn == errors and len(dyn) < 1.2 * len(uni),
           f"dynamic {len(dyn):,} events, {kept_err_dyn}/{errors} errors; uniform "
           f"{len(uni):,} events, {kept_err_uni}/{errors} errors")
    truth = exact_counts(events, "endpoint")
    est = estimate_counts(dyn, "endpoint")
    total_err = abs(sum(est.values()) - len(events)) / len(events)
    busy = [k for k, v in truth.items() if v > 5000]
    worst = max(abs(est[k] - truth[k]) / truth[k] for k in busy)
    report("sum of sample_rate estimates counts (unbiased)", total_err < 0.03 and worst < 0.2,
           f"total off {total_err:.1%}; worst busy endpoint off {worst:.1%}")
    top_dyn = find_needle(dyn)[0]
    top_uni = find_needle(uni)
    report("only the dynamically sampled events find the needle customer",
           top_dyn[2] == NEEDLE_CUSTOMER and all(s[2] != NEEDLE_CUSTOMER for s in top_uni[:3]),
           f"dynamic: {top_dyn[1]}={top_dyn[2]} lift {top_dyn[0]:.0f}x; uniform top: "
           f"{top_uni[0][1]}={top_uni[0][2]}")


def check_logs():
    print("\n8. Logging pipeline: scrubbing at the agent, full-text vs label-only indexes")
    records, pii, decoys = make_logs(8000, seed=3)
    lines = [line for _, line in records]
    good = scrub_quality(lines, pii, decoys, scrub)
    bad = scrub_quality(lines, pii, decoys, naive_scrub)
    report("scrub() removes every planted secret and keeps every Luhn-invalid order id",
           good["leaked"] == 0 and good["decoys_kept"] == good["decoys"],
           f"leaked {good['leaked']}/{good['planted']:,}, order ids kept "
           f"{good['decoys_kept']:,}/{good['decoys']:,}")
    report("negative control: the naive regex leaks PII AND redacts order ids",
           bad["leaked"] > 0 and bad["decoys_kept"] == 0,
           f"leaked {bad['leaked']:,}/{bad['planted']:,} (IPs, spaced cards, tokens); order ids "
           f"kept {bad['decoys_kept']}/{bad['decoys']:,}")
    fti, lab = FullTextIndex(lines), LabelIndex(records, chunk_bytes=16 * 1024)
    rng = random.Random(4)
    needles = [lines[rng.randrange(len(lines))].split("req=")[1].split()[0] for _ in range(30)]
    needles += ["upstream timeout", "status=500", "route=/api/v1/pay", "svc=auth level=warn"]
    same_ft = same_lab = True
    for needle in needles:
        truth = grep(lines, needle)
        same_ft &= fti.search(needle)[0] == truth
        for sel in ({}, {"svc": "auth"}, {"level": "error"}):
            want = [i for i in truth if all(records[i][0][k] == v for k, v in sel.items())]
            same_lab &= lab.query(sel, needle)[0] == want
    report("full-text search and label-select + grep both equal brute-force grep",
           same_ft and same_lab, f"{len(needles)} needles x 3 label selectors")
    raw = sum(len(x) + 1 for x in lines)
    _, read = fti.search(needles[0])
    _, chunks, scanned = lab.query({}, needles[0])
    report("label-only: tiny index, but an unlabelled needle scans every byte",
           lab.index_bytes() < 0.01 * fti.index_bytes() and scanned >= raw - len(lines)
           and fti.index_bytes() > 0.2 * raw,
           f"label index {lab.index_bytes() / 1e3:.1f} KB vs inverted index "
           f"{fti.index_bytes() / 1e6:.2f} MB ({fti.index_bytes() / raw:.0%} of raw); needle: "
           f"{read} B of postings vs {scanned / 1e6:.2f} MB scanned")


def check_experiments():
    print("\n9. Experimentation statistics: assignment, SRM, peeking, CUPED")
    worst = 0.0
    for i in range(1, 400):
        x = i * 0.1
        worst = max(worst, abs(chi2_sf(x, 1) - math.erfc(math.sqrt(x / 2))),
                    abs(chi2_sf(x, 2) - math.exp(-x / 2)),
                    abs(chi2_sf(x, 4) - math.exp(-x / 2) * (1 + x / 2)))
    report("chi2_sf (incomplete gamma) == closed forms for df 1, 2, 4", worst < 1e-12,
           f"max abs error {worst:.1e} over x in (0, 40)")

    pvals, sticky = [], True
    for s in range(120):
        counts = [0, 0]
        for u in range(1500):
            counts[assign(f"u{u}", f"exp{s}")] += 1
        pvals.append(srm_test(counts, [0.5, 0.5])[1])
        sticky &= assign("u7", f"exp{s}") == assign("u7", f"exp{s}")
    pvals.sort()
    ks = max(max(abs((i + 1) / len(pvals) - p), abs(i / len(pvals) - p))
             for i, p in enumerate(pvals))
    report("hash assignment: sticky, and SRM p-values under a correct split are uniform",
           sticky and ks < 1.63 / math.sqrt(len(pvals)),
           f"120 experiments x 1,500 users: KS distance {ks:.3f} (1% critical "
           f"{1.63 / math.sqrt(len(pvals)):.3f}); {sum(p < 0.05 for p in pvals)} below 0.05")
    table, reused = [[0, 0], [0, 0]], [[0, 0], [0, 0]]
    for u in range(20_000):
        a = assign(f"u{u}", "exp-A")
        table[a][assign(f"u{u}", "exp-B")] += 1
        reused[a][assign(f"u{u}", "exp-A")] += 1
    _, _, p_ind = independence_test(table)
    stat_bad, _, p_bad = independence_test(reused)
    report("different salts give independent assignments; a reused salt does not "
           "(negative control)", p_ind > 0.01 and p_bad < 1e-100,
           f"2x2 chi-square p = {p_ind:.2f} with two salts; reused salt chi2 = {stat_bad:,.0f}, "
           f"every treatment user of A is in treatment of B")

    s = srm_scenario()
    report("SRM gate catches a no-op treatment that silently loses 2% of its users",
           s["p_srm"] < 1e-3 and s["p_effect"] < 0.05 and s["lift"] > 0,
           f"{s['control']:,} vs {s['treatment']:,}: SRM p = {s['p_srm']:.1e}; without the gate "
           f"you would ship a 'win' of {s['lift']:+.2%} (p = {s['p_effect']:.0e})")

    one = crossing_probability([1.959964])
    two, two_ref = crossing_probability([1.959964] * 2), two_look_reference(1.959964)
    report("grid recursion == closed form (1 look) and direct integral (2 looks)",
           abs(one - 2 * (1 - normal_cdf(1.959964))) < 3e-4 and abs(two - two_ref) < 5e-4,
           f"1 look {one:.4f} vs 0.0500; 2 looks {two:.4f} vs {two_ref:.4f}")
    first = peeking_simulation(experiments=4000)
    rows, within = [], True
    for k in (5, 10, 20):
        exact, sim = crossing_probability([1.959964] * k), false_positive_rate(first, k)
        within &= abs(sim - exact) < 3 * math.sqrt(exact * (1 - exact) / len(first))
        rows.append(f"{k} looks {sim:.3f} vs {exact:.3f}")
    report("peeking: simulated A/A false positives == recursion (within 3 sigma)", within,
           "; ".join(rows))
    report("negative control: checking daily at 1.96 for 20 days is not a 5% test",
           false_positive_rate(first, 20) > 4 * 0.05,
           f"{false_positive_rate(first, 20):.1%} of A/A tests declared a winner")
    published = {("pocock", 2): 2.178, ("pocock", 5): 2.413, ("obrien-fleming", 5): 2.040}
    got = {key: group_sequential_constant(*key) for key in published}
    poc = boundaries("pocock", 5, got[("pocock", 5)])
    fp_poc = false_positive_rate(peeking_simulation(looks=5, bounds=poc, seed=1), 5)
    report("Pocock / O'Brien-Fleming constants == published tables; simulated alpha ~5%",
           all(abs(got[k] - v) < 0.005 for k, v in published.items())
           and abs(fp_poc - 0.05) < 3 * math.sqrt(0.05 * 0.95 / 4000),
           ", ".join(f"{k[0]} K={k[1]} {got[k]:.3f} ({v})" for k, v in published.items())
           + f"; Pocock K=5 simulated {fp_poc:.3f}")

    rows, ok, cover, estimates = [], True, 0, []
    for rho in (0.0, 0.5, 0.7, 0.9):
        runs = cuped_experiments(rho, reps=2000, seed=100 + int(rho * 10))
        ratio = variance_of([r["cuped"] for r in runs]) / variance_of([r["plain"] for r in runs])
        ok &= abs(ratio - (1 - rho * rho)) < 0.02 + 0.12 * (1 - rho * rho)
        rows.append(f"rho {rho}: {ratio:.2f} vs {1 - rho * rho:.2f}")
        cover += sum(abs(r["cuped"] - 0.3) < 1.96 * r["se_cuped"] for r in runs)
        estimates += [r["cuped"] for r in runs]
    report("CUPED: var(adjusted) / var(plain) == 1 - rho^2", ok, "; ".join(rows))
    mean_est, total = sum(estimates) / len(estimates), len(estimates)
    se_mean = math.sqrt(variance_of(estimates) / total)
    report("CUPED stays unbiased and its 95% intervals cover the true effect",
           abs(mean_est - 0.3) < 3 * se_mean and 0.93 <= cover / total <= 0.97,
           f"mean of {total:,} estimates {mean_est:.4f} +- {se_mean:.4f} (truth 0.300, "
           f"{(mean_est - 0.3) / se_mean:+.1f} sigma), coverage {cover / total:.1%}")
    bad = cuped_experiments(0.7, post_treatment=True)
    mean_bad = sum(r["cuped"] for r in bad) / len(bad)
    report("negative control: an in-experiment covariate erases the effect it mediates",
           mean_bad < 0.1, f"true effect 0.300, CUPED on in-experiment sessions estimates "
                           f"{mean_bad:.3f}")
    n = required_sample_size(3.0, 0.6)
    n_cuped = math.ceil(n * (1 - 0.7 ** 2))
    pw, pw_c = power_simulation(n, 0.7, 0.6, False, reps=300), \
        power_simulation(n_cuped, 0.7, 0.6, True, reps=300, seed=1)
    report("sample-size formula gives 80% power; CUPED needs (1 - rho^2) of the users",
           abs(pw - 0.8) < 0.07 and abs(pw_c - 0.8) < 0.07,
           f"n = {n}/arm (16 s^2/d^2 = 400): power {pw:.2f}; CUPED at rho 0.7, n = {n_cuped}: "
           f"{pw_c:.2f}")

    runs = ratio_aa_experiments(experiments=400)
    ratios = [r[k] for r in runs for k in ("r_t", "r_c")]
    spread = variance_of(ratios)
    delta_var = sum(r[k] for r in runs for k in ("var_t", "var_c")) / len(ratios)

    def aa_false_positives(key):
        return sum(abs(r["r_t"] - r["r_c"]) / math.sqrt(r[f"{key}_t"] + r[f"{key}_c"])
                   > 1.959964 for r in runs) / len(runs)

    fp_delta, fp_naive = aa_false_positives("var"), aa_false_positives("naive")
    sigma_fp = math.sqrt(0.05 * 0.95 / len(runs))
    report("delta method: variance of a per-page-view ratio == its spread over 800 simulated "
           "arms; A/A false positives ~5%",
           abs(delta_var / spread - 1) < 3 * math.sqrt(2 / len(ratios))
           and abs(fp_delta - 0.05) < 3 * sigma_fp,
           f"delta / empirical variance {delta_var / spread:.3f}; A/A false positives "
           f"{fp_delta:.1%} over {len(runs)} tests")
    naive_ratio = math.sqrt(sum(r["naive_t"] for r in runs) / len(runs) / delta_var)
    report("negative control: treating page views as independent trials inflates A/A false "
           "positives", fp_naive > 0.05 + 6 * sigma_fp,
           f"binomial SE is {naive_ratio:.2f}x the delta-method SE: {fp_naive:.1%} false "
           f"positives")

    rng, same = random.Random(91), True
    for _ in range(2000):
        m = rng.randrange(1, 30)
        p = [rng.random() ** rng.choice((1, 3)) for _ in range(m)]
        q = rng.choice((0.01, 0.05, 0.1))
        same &= benjamini_hochberg(p, q) == [i for i, a in enumerate(bh_adjusted(p)) if a <= q]
    mm = multiple_metrics_simulation()
    report("Benjamini-Hochberg == adjusted-p reference (2,000 random sets); FDR <= q, power "
           "above Bonferroni", same and mm["bh"]["fdr"] <= 0.05 + 3 * math.sqrt(0.05 / 2000)
           and mm["bh"]["power"] > mm["bonf"]["power"] + 0.05,
           f"20 metrics, 4 real: FDR {mm['bh']['fdr']:.1%}, power {mm['bh']['power']:.0%} vs "
           f"Bonferroni {mm['bonf']['power']:.0%}")
    report("negative control: 20 uncorrected metrics at 5% 'find' a false win in most experiments",
           mm["none"]["fwer"] > 0.4, f"P(any false win) {mm['none']['fwer']:.0%} "
                                     f"(1 - 0.95^16 = {1 - 0.95 ** 16:.0%}), FDR "
                                     f"{mm['none']['fdr']:.1%}")


def main():
    t0 = time.time()
    check_histograms()
    check_sketches()
    check_gorilla()
    check_metrics()
    check_tracing()
    check_slo()
    check_events()
    check_logs()
    check_experiments()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Observability check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
