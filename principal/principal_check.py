"""
Correctness checks for everything in principal/: every calculator is compared with a hand
computation, a brute-force search or a simulation, over many seeded random cases.

  1. cost model: tiered egress == per-GB brute force; hand-computed bills; commitment break-even
     found by scanning; bills monotone in usage; build-vs-buy break-even closed form (with and
     without paying the vendor during the build)
  2. capacity: plan() == smallest fleet found by brute force and respects headroom, N+spares and
     zone loss (policy B); policy A == its brute force and the estimation module's 128 / 170;
     growth fit recovers the truth; binomial overload formula == simulation; sizing
     on the average overloads (negative control)
  3. decision matrix: closed-form flip points == brute-force weight scans; invariances; Monte
     Carlo determinism; a sign-flipped formula is caught (negative control)
  4. mock interview: the 43 problems are well-formed (and match ../interviews/ when it exists);
     every problem is scheduled in exactly one study week; --upto-week/--studied filters;
     phase budgets add up; the level rubric is monotone over all 4^7 score vectors; the
     principal bar's examples; the past-project deep dive drill's budget and probes
  5. estimation drill: the chain == an independent recomputation; the grader's tolerances;
     the news-feed numbers and the celebrity threshold; chat reads derived from writes
     (negative control: independently drawn reads make chat look write-heavy)

Run:
    python principal/principal_check.py
"""
from __future__ import annotations

import itertools
import math
import random
import re
import time

import capacity as cap
import cost_model as cm
import estimation_drill as ed
import mock_interview as mi
import tradeoff_matrix as tm

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def egress_per_gb(gb: int, tiers) -> float:
    """Brute force: walk GB by GB and charge each one the price of the tier it lands in."""
    bounds, start = [], 0
    for size, price in tiers:
        end = math.inf if size is None else start + size
        bounds.append((start, end, price))
        start = end
    total, t = 0.0, 0
    for g in range(gb):
        while not bounds[t][0] <= g < bounds[t][1]:
            t += 1
        total += bounds[t][2]
    return total


def egress_clamp(gb: float, tiers) -> float:
    """Independent formulation: sum over tiers of price * clamp(gb - tier_start, 0, size)."""
    total, start = 0.0, 0.0
    for size, price in tiers:
        width = math.inf if size is None else size
        total += price * min(max(gb - start, 0.0), width)
        start += width
    return total


def check_cost():
    print("\n1. Cost model (approximate 2024 list prices; the arithmetic is what is checked)")
    rng = random.Random(1)
    vols = [rng.randint(1, 160_000) for _ in range(8)] + [10_000, 50_000, 150_000]
    worst = max(abs(cm.tiered_cost(v, cm.INTERNET_EGRESS_TIERS)
                    - egress_per_gb(v, cm.INTERNET_EGRESS_TIERS)) for v in vols)
    report("tiered egress == GB-by-GB brute force", worst < 1e-6,
           f"{len(vols)} volumes up to 160 TB incl. tier edges, max diff ${worst:.2e}")
    worst = 0.0
    for _ in range(500):
        v = rng.uniform(0, 1e7)
        for tiers in (cm.INTERNET_EGRESS_TIERS, cm.CDN_EGRESS_TIERS, cm.OBJECT_STORAGE_TIERS):
            worst = max(worst, abs(cm.tiered_cost(v, tiers) - egress_clamp(v, tiers)))
    report("tiered cost == clamp formulation (3 price lists)", worst < 1e-6,
           f"1,500 cases up to 10 PB, max diff ${worst:.2e}")

    pb = cm.tiered_cost(1_000_000, cm.INTERNET_EGRESS_TIERS)
    hand = 10_000 * 0.09 + 40_000 * 0.085 + 100_000 * 0.07 + 850_000 * 0.05
    bill = cm.monthly_bill(cm.url_shortener())
    hand_compute = (12 * 0.192 + 6 * 0.252) * 730
    report("hand-computed: 1 PB egress and the URL shortener's compute",
           abs(pb - hand) < 1e-6 and abs(bill["compute"] - hand_compute) < 1e-6,
           f"${pb:,.0f} == ${hand:,.0f}; ${bill['compute']:,.2f} == ${hand_compute:,.2f}")

    ok, details = True, []
    for c in ("reserved_1y", "reserved_3y"):
        u = next(i / 1000 for i in range(1001)
                 if cm.cost_at_utilization(1.0, i / 1000, "on_demand")
                 >= cm.cost_at_utilization(1.0, i / 1000, c) - 1e-9)
        ok &= abs(u - cm.commitment_breakeven(c)) <= 1e-3
        details.append(f"{c} {100 * u:.1f}%")
    report("commitment break-even utilization == scan", ok, ", ".join(details))

    fields = ["block_gb", "object_gb", "object_gets", "object_puts", "internet_egress_gb",
              "cdn_egress_gb", "cdn_requests", "cross_az_gb"]
    bad = 0
    for _ in range(300):
        a = cm.Architecture("r", {"general_hr": rng.randint(0, 50), "memory_hr": rng.randint(0, 50)},
                            **{f: rng.uniform(0, 2e6) for f in fields})
        before = sum(cm.monthly_bill(a, rng.choice(list(cm.COMMITMENT_FACTOR))).values())
        f = rng.choice(fields)
        setattr(a, f, getattr(a, f) * rng.uniform(1.0, 3.0))
        after = sum(cm.monthly_bill(a, "on_demand").values())
        bad += after < before - 1e-9
    report("more usage never lowers the bill", bad == 0, f"300 random architectures, {bad} violations")

    ok = True
    for _ in range(200):
        years, run, infra = rng.uniform(1, 6), rng.uniform(0.5, 3), rng.uniform(0, 20_000)
        buy = rng.uniform(20_000, 120_000)
        vendor = rng.random() < 0.5
        _, _, be = cm.build_vs_buy(years, run, infra, buy, 240, vendor_during_build=vendor)
        bm = max(1, math.ceil(12 * years / 3))
        eng = cm.ENGINEER_YEAR / 12
        r = run * eng + infra
        built = (3 * eng + (buy if vendor else 0.0)) * bm
        cond = lambda m: built + (m - bm) * r <= m * buy + 1e-6  # noqa: E731
        if cond(bm + 1):
            closed = bm + 1
        elif buy > r:
            m = math.ceil((built - bm * r) / (buy - r) - 1e-9)
            closed = m if m <= 240 else None
        else:
            closed = None
        ok &= be == closed
    be0 = cm.build_vs_buy(3, 1.5, 8_000, 45_000, 240)[2]
    be1 = cm.build_vs_buy(3, 1.5, 8_000, 45_000, 240, vendor_during_build=True)[2]
    report("build-vs-buy break-even month == closed form, with and without paying the vendor "
           "during the build", ok and (be0, be1) == (49, 143),
           f"200 random cases, 20-year horizon; README example: month {be0}, or {be1} if the "
           f"vendor is paid for the 12 build months")

    flat = 1_000_000 * 0.09
    report("negative control: flat-rate egress fails the brute-force comparison",
           abs(flat - pb) > 1.0, f"flat ${flat:,.0f} vs tiered ${pb:,.0f}: +{100 * (flat / pb - 1):.0f}%")


def smallest_fleet(peak, per, target, spares, zones, zone_loss, emerg):
    k = 1
    while True:
        total = k * zones
        ok = (total - spares) * per * target >= peak - 1e-9
        if zone_loss and zones > 1:
            ok &= (zones - 1) * k * per * emerg >= peak - 1e-9
        if ok:
            return k
        k += 1


def check_capacity():
    print("\n2. Capacity planning")
    rng = random.Random(2)
    mism = 0
    for _ in range(2000):
        kw = dict(target_util=rng.choice([0.5, 0.6, 0.7, 0.8]), spares=rng.randint(0, 3),
                  zones=rng.randint(1, 4), survive_zone_loss=rng.random() < 0.7,
                  emergency_util=rng.choice([0.8, 0.85, 0.9]))
        peak, per = rng.uniform(100, 200_000), rng.choice([250, 500, 1000, 4000])
        p = cap.plan(peak, per, **kw)
        k = smallest_fleet(peak, per, kw["target_util"], kw["spares"], kw["zones"],
                           kw["survive_zone_loss"], kw["emergency_util"])
        mism += p.per_zone != k
    report("plan() == smallest fleet by brute force (headroom, N+spares, zone loss)", mism == 0,
           f"2,000 random cases, {mism} mismatches")

    mism = 0
    for _ in range(1000):
        u, spares, zones = rng.choice([0.5, 0.6, 0.7]), rng.randint(0, 3), rng.randint(2, 4)
        peak, per = rng.uniform(100, 200_000), rng.choice([250, 500, 1000, 4000])
        k = 1
        while (zones - 1) * k * per * u < peak - 1e-6:      # survivors at the target utilization
            k += 1
        p = cap.plan(peak, per, u, spares, zones, policy="A")
        mism += p.total != zones * k + spares
    a3, a2 = cap.plan(50_000, 1_000, policy="A"), cap.plan(50_000, 1_000, zones=2, policy="A")
    report("policy A (keep 60% after a zone loss) == brute force; 128 and 170 as in estimation",
           mism == 0 and (a3.total, a2.total) == (128, 170),
           f"1,000 random cases, {mism} mismatches; 50k QPS: 3 zones {a3.total} "
           f"({100 * a3.util_zone_loss:.0f}% after a zone loss), 2 zones {a2.total}")

    p = cap.plan(50_000, 1_000)
    report("default plan survives losing a zone at <= 85% and runs <= 60% normally",
           p.util_zone_loss <= 0.85 + 1e-9 and p.util_normal <= 0.6,
           f"{p.total} servers, {100 * p.util_normal:.0f}% normal, "
           f"{100 * p.util_zone_loss:.0f}% after zone loss, binding: {p.binding}")

    g, seas, _ = cap.fit_growth(cap.sample_history())
    true_s = [s / (sum(cap.SEASONAL) / 12) for s in cap.SEASONAL]
    err = max(abs(a / b - 1) for a, b in zip(seas, true_s))
    report("growth fit recovers g and seasonality from 36 noisy months",
           abs(g - 0.04) < 0.003 and err < 0.04,
           f"g = {100 * g:.2f}% (true 4.00%), worst seasonal error {100 * err:.1f}%")

    peaks = cap.forecast(80_000, 0.04, 24)
    caps = cap.procurement(peaks, 1_000, lead_time=3)
    short = sum(c < cap.plan(v, 1_000).total for c, v in zip(caps, peaks))
    report("quarterly procurement never falls below each month's plan", short == 0,
           f"24 months, {short} short months, {caps[0]} -> {caps[-1]} servers")

    worst_z = 0.0
    for spares in (0, 1, 2, 3):
        f = cap.overload_probability(60, spares, 0.02)
        s = cap.simulate_overload(60, spares, 0.02, 20_000, seed=spares)
        sd = math.sqrt(f * (1 - f) / 20_000)
        worst_z = max(worst_z, abs(s - f) / sd)
    report("P(more than spares down): binomial formula == simulation", worst_z < 4,
           f"n=60, p=2%, N+0..N+3, 20,000 h each, worst |z| = {worst_z:.2f}")

    hours = [1 + 0.6 * math.sin(2 * math.pi * (h - 6) / 24) for h in range(24)]
    demand = [10_000 * x for x in hours]
    avg_fleet = math.ceil(sum(demand) / 24 / 1_000)
    peak_fleet = cap.plan(max(demand), 1_000, zones=1, survive_zone_loss=False).total
    over_avg = sum(d > avg_fleet * 1_000 for d in demand)
    over_peak = sum(d > (peak_fleet - 2) * 1_000 * 0.6 for d in demand)
    report("negative control: fleet sized on average QPS overloads; sized on peak does not",
           over_avg > 0 and over_peak == 0,
           f"{avg_fleet} servers overloaded {over_avg}/24 h; {peak_fleet} servers {over_peak}/24 h")


def random_decision(rng):
    n_opt, n_crit = rng.randint(2, 4), rng.randint(2, 6)
    return tm.Decision("r", [f"o{i}" for i in range(n_opt)], [f"c{k}" for k in range(n_crit)],
                       [rng.randint(1, 5) for _ in range(n_crit)],
                       [[rng.randint(1, 5) for _ in range(n_crit)] for _ in range(n_opt)])


def check_matrix():
    print("\n3. Decision matrix and sensitivity")
    rng = random.Random(3)
    tol = 1e-5
    decisions = [tm.ledger_decision()] + [random_decision(rng) for _ in range(60)]
    checked, bad = 0, 0
    for d in decisions:
        t = d.totals()
        s = sorted(t, reverse=True)
        if len(s) > 1 and s[0] - s[1] < 1e-9:
            continue                       # exact tie today: no unique winner to defend
        for k in range(len(d.criteria)):
            lo, lo_who, hi, hi_who = tm.flip_interval(d, k)
            down, up = tm.brute_flip(d, k)
            exp_up = hi if hi_who is not None and hi < 20 else None
            exp_down = lo if lo_who is not None else None
            ok_up = (up is None and exp_up is None) or (
                up is not None and exp_up is not None and abs(up - exp_up) <= tol)
            ok_down = (down is None and exp_down is None) or (
                down is not None and exp_down is not None and abs(down - exp_down) <= tol)
            checked += 1
            bad += not (ok_up and ok_down)
    d = tm.ledger_decision()
    _, _, hi, _ = tm.flip_interval(d, 2)
    report("closed-form flip points == brute-force weight scan", bad == 0,
           f"{checked} criteria in {len(decisions)} decisions, {bad} mismatches; "
           f"ledger scale-weight flip at {hi:.3f} (17/3)")

    ok = True
    for d in decisions[:30]:
        base = d.ranking()
        ok &= d.ranking([w * 7.3 for w in d.weights]) == base
        k = rng.randrange(len(d.criteria))
        shifted = tm.Decision(d.title, d.options, d.criteria, d.weights,
                              [[s + (2 if i == k else 0) for i, s in enumerate(row)]
                               for row in d.scores])
        ok &= shifted.ranking() == base
    report("ranking invariant to weight scale and to shifting one criterion's scores", ok,
           "30 decisions")

    d = tm.ledger_decision()
    p1 = tm.win_probability(d, trials=3_000, seed=5)
    p2 = tm.win_probability(d, trials=3_000, seed=5)
    p0 = tm.win_probability(d, trials=500, sigma=1e-9, seed=5)
    report("Monte Carlo is seeded; zero uncertainty -> the winner always wins",
           p1 == p2 and p0[d.winner()] == 1.0,
           f"Postgres wins {100 * p1[0]:.1f}% at sigma 0.35, {100 * p0[0]:.0f}% at sigma 0")

    agree = True
    for name, m_lo, m_hi in tm.tornado(d):
        k = d.criteria.index(name)
        lo, _, hi, _ = tm.flip_interval(d, k)
        for f, m in ((0.5, m_lo), (1.5, m_hi)):
            agree &= (m > 0) == (lo < d.weights[k] * f < hi)
    report("tornado margins agree with flip intervals", agree, f"{len(d.criteria)} criteria")

    k = 2
    a_star = sum(d.weights[i] * d.scores[0][i] for i in range(6) if i != k)
    a_j = sum(d.weights[i] * d.scores[2][i] for i in range(6) if i != k)
    wrong = (a_star - a_j) / (d.scores[0][k] - d.scores[2][k])      # sign error
    _, up = tm.brute_flip(d, k)
    report("negative control: a sign-flipped flip formula disagrees with the scan",
           abs(wrong - up) > 1, f"broken formula says {wrong:.2f}, scan finds {up:.3f}")


def check_mock():
    print("\n4. Mock interview")
    names = [p[0] for p in mi.PROBLEMS]
    nums = [int(n[:2]) for n in names]
    n = len(names)
    well = (n == 43 and len(set(names)) == n and nums == list(range(1, n + 1))
            and all(re.match(r"^\d\d-[a-z0-9-]+\.md$", x) for x in names)
            and all(len(p[2]) >= 2 for p in mi.PROBLEMS))
    report(f"{n} problems: unique, numbered 01..{n}, valid file names, >= 2 hard parts each", well,
           f"{len(set(names))} unique")
    present = mi.interview_problems_present()
    if not present:
        report("../interviews/ not written yet: hard-coded list verified on its own", well,
               "re-run once interviews/ exists")
    else:
        unknown = sorted(set(present) - set(names))
        missing = sorted(set(names) - set(present))
        ok = not unknown and (len(present) < n or not missing)
        report("every numbered file in ../interviews/ is in the list (and vice versa when complete)",
               ok, f"{len(present)} present, unknown {unknown[:3]}, missing {len(missing)}")
    sched = [p for ps in mi.SCHEDULE.values() for p in ps]
    upto = {w: [int(p[0][:2]) for p in mi.eligible_problems(upto_week=w)] for w in (7, 12, 24)}
    filt = all(int(mi.pick_problem(s, upto_week=12)[0][:2]) in upto[12] for s in range(200))
    filt &= {mi.pick_problem(s, studied=[3, 25])[0] for s in range(50)} == {names[2], names[24]}
    filt &= sorted(int(p[0][:2]) for p in mi.eligible_problems(7, [3])) == [1, 3]
    report("study schedule: every problem in exactly one week (7..24); --upto-week and --studied "
           "draw only from their pools", sorted(sched) == list(range(1, n + 1))
           and min(mi.SCHEDULE) == 7 and max(mi.SCHEDULE) == 24 and upto[7] == [1]
           and len(upto[24]) == n and filt,
           f"{len(sched)} entries for {n} problems; weeks <= 12: {len(upto[12])} problems")
    qs = [q for v in mi.FOLLOW_UPS.values() for q in v]
    report("100 follow-up questions: 10 themes x 10, all distinct",
           len(mi.FOLLOW_UPS) == 10 and all(len(v) == 10 for v in mi.FOLLOW_UPS.values())
           and len(set(qs)) == 100, f"{len(mi.FOLLOW_UPS)} themes, {len(set(qs))} distinct")
    s45, s60 = mi.schedule(45), mi.schedule(60)
    deep = [p for p in s45 if p[0] == "Deep dives"][0]
    report("phase budgets add up; deep dives get a third of a 45-minute interview",
           s45[-1][2] == 45 and s60[-1][2] == 60 and deep[2] - deep[1] == 15,
           f"45: {[p[2] - p[1] for p in s45]}, 60: {[p[2] - p[1] for p in s60]}")
    picks = {mi.pick_problem(seed)[0] for seed in range(500)}
    same = all(mi.pick_problem(s) == mi.pick_problem(s) and mi.draw_probes(s) == mi.draw_probes(s)
               for s in range(50))
    report("seeded picks are reproducible and cover every problem", same and len(picks) == n,
           f"500 seeds cover {len(picks)}/{n}")
    bad = 0
    for scores in itertools.product(range(1, 5), repeat=len(mi.SIGNALS)):
        lvl = mi.LEVELS.index(mi.level_from_scores(list(scores))) \
            if mi.level_from_scores(list(scores)) in mi.LEVELS else -1
        for i in range(len(scores)):
            if scores[i] < 4:
                up = list(scores)
                up[i] += 1
                l2 = mi.level_from_scores(up)
                bad += (mi.LEVELS.index(l2) if l2 in mi.LEVELS else -1) < lvl
    own = all(mi.level_from_scores(mi.bar_example(lvl)) == lvl for lvl in mi.LEVELS)
    report("rubric is monotone (raising a score never lowers the level); bars map to themselves",
           bad == 0 and own, f"4^7 = 16,384 vectors x 7 raises, {bad} violations")
    cases = [([4, 3, 4, 3, 4, 3, 4], "principal"),   # scope + trade-offs + two others at 4
             ([4, 3, 4, 3, 4, 3, 3], "staff"),       # only one extra 4
             ([3, 4, 4, 4, 4, 4, 4], "staff"),       # six 4s but scope at 3
             ([4, 4, 4, 2, 4, 4, 4], "senior"),      # depth cannot be bought back, even at staff
             ([3, 2, 3, 3, 4, 3, 3], "staff"),       # one 2 off depth/drive, total made up
             ([3, 3, 3, 3, 4, 2, 3], "senior"),      # drive at 2 is not staff
             ([4, 2, 4, 2, 4, 2, 4], "senior"),      # three 2s (incl. depth) despite four 4s
             ([4, 2, 4, 3, 4, 3, 2], "senior"),      # slack on two signals at once
             ([3, 2, 2, 3, 3, 2, 2], "senior"), ([2, 2, 2, 2, 2, 2, 2], "below senior")]
    got = [mi.level_from_scores(s) for s, _ in cases]
    report("level bars: principal 4 on scope and trade-offs + two others, nothing below 3; staff "
           "slack on one signal only, never depth or drive",
           got == [want for _, want in cases],
           ", ".join(f"{''.join(map(str, s))}->{g}" for (s, _), g in zip(cases, got)))
    sched = mi.deep_dive_schedule()
    same = all(mi.draw_deep_dive_probes(s) == mi.draw_deep_dive_probes(s) for s in range(20))
    report("deep-dive drill: 45-minute budget, >= 2 probes per phase, seeded probes",
           sched[-1][2] == 45 and all(len(p[3]) >= 2 for p in mi.DEEP_DIVE) and same,
           f"{len(sched)} phases: {[b - a for _, a, b in sched]}")


def check_drill():
    print("\n5. Estimation drill")
    worst = 0.0
    for seed in range(300):
        p = ed.make_problem(seed)
        a = ed.solve(p)
        wq = p["dau"] * p["writes_per_user"] / 86_400
        rq = p["dau"] * p["reads_per_user"] / 86_400
        indep = dict(peak_qps=(wq + rq) * p["peak_factor"],
                     storage_tb_year=wq * p["write_bytes"] * 3 * 31_536_000 / 1e12,
                     egress_gbps=rq * p["read_bytes"] / 125e6)
        for k, v in indep.items():
            worst = max(worst, abs(a[k] / v - 1))
    report("estimation chain == per-second recomputation", worst < 1e-9,
           f"300 seeded problems, worst relative diff {worst:.1e}")
    cases = [(100, 100, "on target"), (190, 100, "on target"), (100, 190, "on target"),
             (500, 100, "right order of magnitude"), (20, 100, "right order of magnitude"),
             (2_000, 100, "off"), (0, 100, "off")]
    ok = all(ed.grade(a, r) == want for a, r, want in cases)
    report("grader: <= 2x on target, <= 10x order of magnitude, else off", ok,
           f"{len(cases)} cases incl. both directions")
    nf = ed.newsfeed()
    report("news-feed numbers are self-consistent (same assumptions as interviews/05)",
           abs(nf["fanout_qps"] - nf["post_qps"] * 200) < 1e-6
           and abs(nf["read_write"] - 25) < 1e-9 and abs(nf["timeline_gb"] - 6_400) < 1e-6,
           f"{nf['post_qps']:,.0f} posts/s x 200 = {nf['fanout_qps']:,.0f} inserts/s, "
           f"read:write {nf['read_write']:.0f}:1, timelines {nf['timeline_gb']:,.0f} GB")
    cap_ = nf["fanout_qps_peak"]
    hi = ed.celebrity_threshold(cap_, 0.10, 5)
    lo = ed.celebrity_threshold(cap_, 0.01, 1)
    tick, worst = 0.001, 0.0
    for f in (lo, hi):
        share = 0.10 if f == hi else 0.01
        n, t = 0.0, 0.0
        while n < f - 1e-6:                  # push in 1 ms ticks at the allowed share
            n += share * cap_ * tick
            t += tick
        worst = max(worst, abs(t - (5 if f == hi else 1)))
    report("celebrity threshold = share x capacity x window (tick simulation)", worst < 2 * tick,
           f"10% for 5 s -> {hi:,.0f} followers, 1% for 1 s -> {lo:,.0f}; a 50x budget gap")
    chats = [ed.make_problem(s) for s in range(400)]
    chats = [p for p in chats if p["scenario"] == "chat"]
    ratios = [ed.solve(p)["read_write_ratio"] for p in chats]
    rng = random.Random(5)
    indep = [rng.uniform(20, 80) / rng.uniform(20, 80) for _ in range(len(chats))]
    report("chat reads = writes x recipients (read:write in [1.2, 5]); negative control: "
           "independent draws give write-heavy chat",
           all(1.2 - 1e-9 <= r <= 5 + 1e-9 for r in ratios)
           and sum(r < 1 for r in indep) > len(indep) // 4,
           f"{len(chats)} chat problems, ratio {min(ratios):.2f}-{max(ratios):.2f}:1; independent "
           f"draws < 1:1 in {sum(r < 1 for r in indep)}/{len(indep)}")


def main():
    t0 = time.time()
    check_cost()
    check_capacity()
    check_matrix()
    check_mock()
    check_drill()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Principal check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
