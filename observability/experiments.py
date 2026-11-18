"""
Experimentation statistics: an A/B test is how you *measure* a change, so its statistics belong
next to metrics and SLOs. This file builds what an experimentation platform runs on every
experiment, from scratch:

  assign(unit, salt, weights)        deterministic hash assignment: SHA-256("salt:unit") -> [0, 1)
  chi2_sf(x, df)                     chi-square tail probability (regularized incomplete gamma)
  srm_test(counts, weights)          sample-ratio mismatch: chi-square goodness of fit
  independence_test(table)           chi-square test of independence (are two experiments'
                                     assignments correlated?)
  srm_scenario(...)                  a treatment that loses 2% of its users before the exposure
                                     log fires: a "significant win" from a change that does nothing
  crossing_probability(bounds)       exact P(|Z_k| > b_k at any of K equally spaced looks) under
                                     H0, by numerical recursion on a grid (Armitage et al., 1969)
  group_sequential_constant(K)       Pocock and O'Brien-Fleming boundaries by bisection
  peeking_simulation(...)            A/A conversion tests checked every day: how often a
                                     "significant" result appears when nothing changed
  cuped_estimate(...)                CUPED (Deng, Xu, Kohavi, Walker, WSDM 2013):
                                     Y - theta (X - mean X), theta = cov(X, Y) / var(X)
  required_sample_size(sigma, delta) n per arm = 2 (z_{a/2} + z_b)^2 sigma^2 / delta^2
                                     (about 16 sigma^2 / delta^2 at alpha 5%, power 80%)
  delta_method_ratio(clicks, views)  variance of a per-page-view ratio when users are the
                                     randomization unit (Deng, Knoblich, Lu, KDD 2018)
  ratio_aa_experiments(...)          A/A tests of click-through: delta method vs the naive
                                     per-page-view binomial variance
  benjamini_hochberg(pvals, q)       false-discovery-rate control across many metrics
  multiple_metrics_simulation(...)   no correction vs Bonferroni vs BH on 20 metrics

Run:
    python observability/experiments.py
"""
from __future__ import annotations

import bisect
import hashlib
import math
import random
from operator import mul
from typing import Callable, Dict, List, Optional, Sequence, Tuple

# ----------------------------------------------------------------------------- assignment


def unit_hash(unit: str, salt: str) -> float:
    """Uniform in [0, 1), a pure function of (salt, unit): no assignment table to store,
    sticky across sessions and servers, and independent across salts. Keeps the top 53 bits
    of the digest, so the float is exact and never rounds up to 1.0."""
    digest = hashlib.sha256(f"{salt}:{unit}".encode()).digest()
    return (int.from_bytes(digest[:8], "big") >> 11) / 2.0 ** 53


def assign(unit: str, salt: str, weights: Sequence[float] = (0.5, 0.5)) -> int:
    u, acc, total = unit_hash(unit, salt), 0.0, float(sum(weights))
    for arm, w in enumerate(weights):
        acc += w / total
        if u < acc:
            return arm
    return len(weights) - 1


# ----------------------------------------------------------------------------- distributions


def normal_cdf(z: float) -> float:
    return 0.5 * math.erfc(-z / math.sqrt(2.0))


def normal_pdf(z: float) -> float:
    return math.exp(-0.5 * z * z) / math.sqrt(2.0 * math.pi)


def normal_ppf(p: float) -> float:
    lo, hi = -40.0, 40.0
    for _ in range(200):
        mid = (lo + hi) / 2
        lo, hi = (mid, hi) if normal_cdf(mid) < p else (lo, mid)
    return (lo + hi) / 2


def chi2_sf(x: float, df: int) -> float:
    """P(chi-square_df > x) = Q(df/2, x/2), the regularized upper incomplete gamma function:
    a series for small x, a continued fraction (modified Lentz) for large x."""
    a, z = df / 2.0, x / 2.0
    if z <= 0:
        return 1.0
    log_front = -z + a * math.log(z) - math.lgamma(a)
    if z < a + 1:
        term = total = 1.0 / a
        n = a
        for _ in range(10_000):
            n += 1
            term *= z / n
            total += term
            if term < total * 1e-16:
                break
        return max(0.0, 1.0 - total * math.exp(log_front))
    tiny = 1e-300
    b = z + 1 - a
    c, d = 1 / tiny, 1 / b
    h = d
    for i in range(1, 10_000):
        an = -i * (i - a)
        b += 2
        d = an * d + b
        d = d if abs(d) > tiny else tiny
        c = b + an / c
        c = c if abs(c) > tiny else tiny
        d = 1 / d
        h *= d * c
        if abs(d * c - 1) < 1e-16:
            break
    return math.exp(log_front) * h


# ----------------------------------------------------------------------------- SRM


def srm_test(counts: Sequence[int], weights: Sequence[float]) -> Tuple[float, float]:
    """Chi-square goodness of fit of observed arm sizes `counts` to the configured split
    `weights` (any scale). Returns (statistic, p-value) with df = arms - 1, via chi2_sf; pure.
    README section 16 (SRM). Graded by observability_check.py section 9: "hash assignment:
    sticky, and SRM p-values under a correct split are uniform", "SRM gate catches ..."."""
    n, total_w = sum(counts), float(sum(weights))
    stat = sum((o - n * w / total_w) ** 2 / (n * w / total_w) for o, w in zip(counts, weights))
    return stat, chi2_sf(stat, len(counts) - 1)


def independence_test(table: Sequence[Sequence[int]]) -> Tuple[float, int, float]:
    rows = [sum(r) for r in table]
    cols = [sum(c) for c in zip(*table)]
    n = sum(rows)
    stat = 0.0
    for i, r in enumerate(table):
        for j, o in enumerate(r):
            e = rows[i] * cols[j] / n
            stat += (o - e) ** 2 / e
    df = (len(rows) - 1) * (len(cols) - 1)
    return stat, df, chi2_sf(stat, df)


def mean_var(xs: Sequence[float]) -> Tuple[float, float]:
    n = len(xs)
    m = sum(xs) / n
    return m, sum((x - m) ** 2 for x in xs) / (n - 1)


def z_test(t: Sequence[float], c: Sequence[float]) -> Tuple[float, float, float]:
    """Difference in means, its standard error, and the two-sided p-value."""
    mt, vt = mean_var(t)
    mc, vc = mean_var(c)
    se = math.sqrt(vt / len(t) + vc / len(c))
    z = (mt - mc) / se
    return mt - mc, se, 2 * (1 - normal_cdf(abs(z)))


def srm_scenario(n_users: int = 400_000, lost: float = 0.02, seed: int = 0) -> Dict[str, float]:
    """A treatment with NO effect that crashes for some users on slow devices before the
    exposure event is logged. Slow devices go with low engagement, so the analysed treatment
    group silently loses its least engaged users: `lost` of the arm, all from the bottom
    quarter of weekly sessions (lognormal, median e = 2.7)."""
    rng = random.Random(seed)
    groups: Tuple[List[float], List[float]] = ([], [])
    q25 = math.exp(1.0 - 0.6745 * 0.8)
    for _ in range(n_users):
        arm = 0 if rng.random() < 0.5 else 1
        sessions = math.exp(rng.gauss(1.0, 0.8))
        if arm == 1 and sessions < q25 and rng.random() < 4 * lost:
            continue                                    # never logged as exposed
        groups[arm].append(sessions)
    control, treatment = groups
    stat, p_srm = srm_test([len(control), len(treatment)], [0.5, 0.5])
    delta, se, p = z_test(treatment, control)
    mc = sum(control) / len(control)
    return {"control": len(control), "treatment": len(treatment), "chi2": stat,
            "p_srm": p_srm, "lift": delta / mc, "p_effect": p, "z": delta / se}


# ----------------------------------------------------------------------------- peeking


def crossing_probability(bounds: Sequence[float], h: float = 0.02) -> float:
    """P(|Z_k| > bounds[k] for some k) under H0 with K equally spaced looks, where
    Z_k = S_k / sqrt(k) and S_k is a Gaussian random walk with N(0, 1) steps.

    Exact up to the grid: the density of S_k on the continuation region
    |s| <= b_k sqrt(k) is convolved with the N(0, 1) step density, look by look (the
    recursion of Armitage, McPherson and Rowe, 1969). Grid points are multiples of h,
    trapezoid weights with the partial cell at each edge."""
    limits = [b * math.sqrt(k + 1) for k, b in enumerate(bounds)]
    reach = int(8.5 / h)
    phi = [normal_pdf(d * h) for d in range(-reach, reach + 1)]

    def weights(m_max: int, limit: float) -> List[float]:
        w = [h] * (2 * m_max + 1)
        w[0] = w[-1] = h / 2 + (limit - m_max * h)
        return w

    m_prev = int(limits[0] / h)
    mass = [wi * normal_pdf(m * h) for wi, m in
            zip(weights(m_prev, limits[0]), range(-m_prev, m_prev + 1))]
    for limit in limits[1:]:
        m_new = int(limit / h)
        w_new = weights(m_new, limit)
        nxt = []
        for idx, m in enumerate(range(-m_new, m_new + 1)):
            lo, hi = max(-m_prev, m - reach), min(m_prev, m + reach)
            if lo > hi:
                nxt.append(0.0)
                continue
            dens = sum(map(mul, mass[lo + m_prev: hi + m_prev + 1],
                           phi[lo - m + reach: hi - m + reach + 1]))
            nxt.append(w_new[idx] * dens)
        mass, m_prev = nxt, m_new
    return 1.0 - sum(mass)


def two_look_reference(b: float, n: int = 4000) -> float:
    """Independent reference for K = 2: S_2 = z + e, so
    P(no crossing) = integral over |z| <= b of phi(z) [Phi(b sqrt2 - z) - Phi(-b sqrt2 - z)]."""
    lim = b * math.sqrt(2)
    step = 2 * b / n
    total = 0.0
    for i in range(n + 1):
        z = -b + i * step
        f = normal_pdf(z) * (normal_cdf(lim - z) - normal_cdf(-lim - z))
        total += f * (1 if i in (0, n) else (4 if i % 2 else 2))
    return 1.0 - total * step / 3


def boundaries(kind: str, looks: int, c: float) -> List[float]:
    if kind == "pocock":
        return [c] * looks
    if kind == "obrien-fleming":
        return [c * math.sqrt(looks / k) for k in range(1, looks + 1)]
    raise ValueError(kind)


def group_sequential_constant(kind: str, looks: int, alpha: float = 0.05,
                              iterations: int = 17) -> float:
    lo, hi = 1.9, 3.0
    for _ in range(iterations):
        mid = (lo + hi) / 2
        if crossing_probability(boundaries(kind, looks, mid)) > alpha:
            lo = mid
        else:
            hi = mid
    return (lo + hi) / 2


def binomial_sampler(n: int, p: float) -> Callable[[random.Random], int]:
    """Exact Binomial(n, p) draws by inverting a precomputed CDF (one uniform per draw)."""
    pmf = (1 - p) ** n
    cdf, acc = [], 0.0
    for k in range(n + 1):
        acc += pmf
        cdf.append(acc)
        pmf *= (n - k) / (k + 1) * p / (1 - p)
    cdf[-1] = 1.0
    return lambda rng: bisect.bisect_left(cdf, rng.random())


def peeking_simulation(looks: int = 20, per_day: int = 1000, rate: float = 0.05,
                       experiments: int = 4000, bounds: Optional[Sequence[float]] = None,
                       seed: int = 0) -> List[Optional[int]]:
    """A/A tests (both arms convert at `rate`), `per_day` new users per arm per day, a pooled
    two-proportion z-test after every day. Returns, per experiment, the first day (1-based)
    whose |z| exceeded its bound, or None. With bounds = 1.96 every day this is 'peeking'."""
    rng = random.Random(seed)
    draw = binomial_sampler(per_day, rate)
    b = list(bounds) if bounds is not None else [1.959964] * looks
    out: List[Optional[int]] = []
    for _ in range(experiments):
        ct = cc = 0
        first = None
        for day in range(1, looks + 1):
            ct += draw(rng)
            cc += draw(rng)
            n = day * per_day
            pooled = (ct + cc) / (2 * n)
            se = math.sqrt(pooled * (1 - pooled) * 2 / n)
            if se > 0 and abs((ct - cc) / n) / se > b[day - 1]:
                first = day
                break
        out.append(first)
    return out


def false_positive_rate(first: Sequence[Optional[int]], looks: int) -> float:
    return sum(1 for f in first if f is not None and f <= looks) / len(first)


# ----------------------------------------------------------------------------- CUPED


def required_sample_size(sigma: float, delta: float, alpha: float = 0.05,
                         power: float = 0.8) -> int:
    z = normal_ppf(1 - alpha / 2) + normal_ppf(power)
    return math.ceil(2 * z * z * sigma * sigma / (delta * delta))


def cuped_estimate(xt: Sequence[float], yt: Sequence[float], xc: Sequence[float],
                   yc: Sequence[float]) -> Dict[str, float]:
    """Plain and CUPED difference in means (treatment minus control) with standard errors and
    p-values. theta = cov(X, Y) / var(X) is estimated on both arms pooled, as in Deng et al.
    (WSDM 2013); X must be measured BEFORE the experiment (unaffected by treatment). README
    section 16. Graded by observability_check.py section 9: "CUPED: var(adjusted) / var(plain)
    == 1 - rho^2", "CUPED stays unbiased ...", "sample-size formula gives 80% power; ..."."""
    xs, ys = list(xt) + list(xc), list(yt) + list(yc)
    mx, vx = mean_var(xs)
    my = sum(ys) / len(ys)
    theta = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / (len(xs) - 1) / vx
    adj_t = [y - theta * (x - mx) for x, y in zip(xt, yt)]
    adj_c = [y - theta * (x - mx) for x, y in zip(xc, yc)]
    d_plain, se_plain, p_plain = z_test(yt, yc)
    d_cuped, se_cuped, p_cuped = z_test(adj_t, adj_c)
    return {"theta": theta, "plain": d_plain, "se_plain": se_plain, "p_plain": p_plain,
            "cuped": d_cuped, "se_cuped": se_cuped, "p_cuped": p_cuped}


def cuped_users(rng: random.Random, n: int, rho: float, effect: float, treated: bool,
                post_treatment: bool = False) -> Tuple[List[float], List[float]]:
    """n users with a covariate X (mean 10, sd 3) and a metric Y (sd 3), corr(X, Y) = rho.
    Pre-period X: the treatment adds `effect` to Y only.
    post_treatment=True (the mistake): X is measured DURING the experiment and the treatment
    works by raising X, so Y moves only through X: adjusting for X subtracts the effect."""
    xs, ys = [], []
    lift_x = effect / rho if post_treatment and treated else 0.0
    tau, rnd, k = 2 * math.pi, rng.random, math.sqrt(1 - rho * rho)
    for _ in range(n):
        r, angle = math.sqrt(-2 * math.log(1 - rnd())), tau * rnd()    # Box-Muller: 2 normals
        z1, z2 = r * math.cos(angle), r * math.sin(angle)
        x = 10 + 3 * z1 + lift_x
        if post_treatment:
            y = 10 + rho * (x - 10) + 3 * k * z2
        else:
            y = 10 + 3 * (rho * z1 + k * z2) + (effect if treated else 0)
        xs.append(x)
        ys.append(y)
    return xs, ys


def cuped_experiments(rho: float, reps: int = 500, n: int = 100, effect: float = 0.3,
                      post_treatment: bool = False, seed: int = 0) -> List[Dict[str, float]]:
    rng = random.Random(seed)
    out = []
    for _ in range(reps):
        xt, yt = cuped_users(rng, n, rho, effect, True, post_treatment)
        xc, yc = cuped_users(rng, n, rho, effect, False, post_treatment)
        out.append(cuped_estimate(xt, yt, xc, yc))
    return out


def variance_of(values: Sequence[float]) -> float:
    return mean_var(values)[1]


def power_simulation(n: int, rho: float, effect: float, use_cuped: bool, reps: int = 300,
                     seed: int = 0) -> float:
    rng = random.Random(seed)
    hits = 0
    for _ in range(reps):
        xt, yt = cuped_users(rng, n, rho, effect, True)
        xc, yc = cuped_users(rng, n, rho, effect, False)
        r = cuped_estimate(xt, yt, xc, yc)
        hits += (r["p_cuped"] if use_cuped else r["p_plain"]) < 0.05
    return hits / reps


# ----------------------------------------------------------------------------- ratio metrics


def delta_method_ratio(clicks: Sequence[float], views: Sequence[float]) -> Tuple[float, float]:
    """A per-page-view metric R = sum(clicks) / sum(views) when the randomization unit is the
    USER: users are i.i.d., page views are not (one user's views share that user's habits).
    First-order Taylor expansion of mean(Y) / mean(N) around (mu_Y, mu_N):
        var(R) ~ (var(Y) - 2 R cov(Y, N) + R^2 var(N)) / (n mu_N^2)
    with Y, N the per-user totals (Deng, Knoblich, Lu, KDD 2018). Returns (R, var(R))."""
    n = len(clicks)
    my, mn = sum(clicks) / n, sum(views) / n
    r = my / mn
    vy = vn = cyn = 0.0
    for c, v in zip(clicks, views):
        dc, dv = c - my, v - mn
        vy += dc * dc
        vn += dv * dv
        cyn += dc * dv
    return r, (vy - 2 * r * cyn + r * r * vn) / (n - 1) / (n * mn * mn)


def naive_ratio_var(r: float, views: float) -> float:
    """The mistake: treat every page view as an independent Bernoulli(r) trial."""
    return r * (1 - r) / views


_RATIO_SAMPLERS: Dict[float, List[Callable[[random.Random], int]]] = {}


def ratio_users(rng: random.Random, n: int, max_views: int = 60
                ) -> Tuple[List[int], List[int]]:
    """n users: 20% engaged (CTR 30%, ~10 page views), 80% casual (CTR 3%, ~3 page views).
    Returns per-user (clicks, views); clicks ~ Binomial(views, CTR), drawn exactly."""
    clicks, views = [], []
    for _ in range(n):
        engaged = rng.random() < 0.2
        ctr, mean = (0.30, 10) if engaged else (0.03, 3)
        if ctr not in _RATIO_SAMPLERS:
            _RATIO_SAMPLERS[ctr] = [binomial_sampler(v, ctr) for v in range(max_views + 1)]
        v = min(max_views, 1 + int(-math.log(1 - rng.random()) * (mean - 1)))
        clicks.append(_RATIO_SAMPLERS[ctr][v](rng))
        views.append(v)
    return clicks, views


def ratio_aa_experiments(experiments: int = 500, n: int = 1000, seed: int = 0
                         ) -> List[Dict[str, float]]:
    """A/A tests of click-through per page view, randomized by user (n users per arm).
    Returns per experiment both arms' ratios, delta-method and naive variances."""
    rng = random.Random(seed)
    out = []
    for _ in range(experiments):
        row: Dict[str, float] = {}
        for arm in ("t", "c"):
            clicks, views = ratio_users(rng, n)
            r, var = delta_method_ratio(clicks, views)
            row.update({f"r_{arm}": r, f"var_{arm}": var,
                        f"naive_{arm}": naive_ratio_var(r, sum(views))})
        out.append(row)
    return out


# ----------------------------------------------------------------------------- many metrics


def benjamini_hochberg(pvals: Sequence[float], q: float = 0.05) -> List[int]:
    """Step-up procedure (Benjamini and Hochberg, 1995): sort the m p-values, find the largest
    k with p_(k) <= k q / m, reject the k smallest. Controls the false discovery rate
    E[false rejections / rejections] at q m0 / m <= q for independent (or positively
    dependent) tests. Returns the indices rejected, sorted."""
    m = len(pvals)
    order = sorted(range(m), key=lambda i: pvals[i])
    k = 0
    for rank, i in enumerate(order, start=1):
        if pvals[i] <= rank * q / m:
            k = rank
    return sorted(order[:k])


def bh_adjusted(pvals: Sequence[float]) -> List[float]:
    """BH-adjusted p-values: p_adj(i) = min over ranks j >= rank(i) of m p_(j) / j, capped at
    1. Rejecting p_adj <= q gives the same set as the step-up rule (the check's reference)."""
    m = len(pvals)
    order = sorted(range(m), key=lambda i: pvals[i])
    adj = [1.0] * m
    best = 1.0
    for rank in range(m, 0, -1):
        i = order[rank - 1]
        best = min(best, m * pvals[i] / rank)
        adj[i] = best
    return adj


def multiple_metrics_simulation(m: int = 20, real: int = 4, shift: float = 3.0,
                                experiments: int = 2000, q: float = 0.05,
                                seed: int = 0) -> Dict[str, Dict[str, float]]:
    """Each experiment reads m independent metrics: `real` of them truly moved (z ~ N(shift, 1)),
    the rest did not (z ~ N(0, 1)). For no correction, Bonferroni (p < q/m) and BH at q, return
    the family-wise error rate P(any false rejection), the false discovery rate
    E[V / max(R, 1)] and power (share of real effects found)."""
    rng = random.Random(seed)
    stats = {name: {"fwer": 0.0, "fdr": 0.0, "power": 0.0} for name in ("none", "bonf", "bh")}
    for _ in range(experiments):
        z = [rng.gauss(shift if i < real else 0.0, 1.0) for i in range(m)]
        p = [2 * (1 - normal_cdf(abs(x))) for x in z]
        chosen = {"none": [i for i in range(m) if p[i] < q],
                  "bonf": [i for i in range(m) if p[i] < q / m],
                  "bh": benjamini_hochberg(p, q)}
        for name, rejected in chosen.items():
            false = sum(1 for i in rejected if i >= real)
            stats[name]["fwer"] += false > 0
            stats[name]["fdr"] += false / max(1, len(rejected))
            stats[name]["power"] += (len(rejected) - false) / real
    for s in stats.values():
        for key in s:
            s[key] /= experiments
    return stats


# ----------------------------------------------------------------------------- demo


def _demo() -> None:
    print("1. Hash assignment: 100,000 users, 50/50, salt 'exp-42'")
    counts = [0, 0]
    for u in range(100_000):
        counts[assign(f"user{u}", "exp-42")] += 1
    stat, p = srm_test(counts, [0.5, 0.5])
    print(f"   control {counts[0]:,}  treatment {counts[1]:,}  chi2 {stat:.2f}  p {p:.3f}")

    print("\n2. Sample-ratio mismatch: a no-op treatment loses 2% of its users before logging")
    s = srm_scenario()
    print(f"   control {s['control']:,}  treatment {s['treatment']:,}  ratio "
          f"{s['treatment'] / (s['control'] + s['treatment']):.4f}")
    print(f"   SRM chi2 {s['chi2']:.1f}, p = {s['p_srm']:.1e}  ->  do not read the results")
    print(f"   naive result: lift {s['lift']:+.2%}, z = {s['z']:.1f}, p = {s['p_effect']:.1e}")

    print("\n3. Peeking: A/A tests, z-test after every day (1,000 users/arm/day, 5% conversion)")
    first = peeking_simulation()
    print("   looks  exact (recursion)  simulated (4,000 A/A tests)")
    for k in (1, 2, 5, 10, 20):
        print(f"   {k:5d}  {crossing_probability([1.959964] * k):17.3f}  "
              f"{false_positive_rate(first, k):9.3f}")
    for kind in ("pocock", "obrien-fleming"):
        c = group_sequential_constant(kind, 5)
        b = boundaries(kind, 5, c)
        sim = false_positive_rate(peeking_simulation(looks=5, bounds=b, seed=1), 5)
        print(f"   {kind:15s} K=5: c = {c:.3f}, bounds " + ", ".join(f"{x:.2f}" for x in b)
              + f"; simulated false positives {sim:.3f}")

    print("\n4. CUPED: variance of the estimated effect, 500 experiments x 100 users/arm")
    print("   rho   var(CUPED)/var(plain)   1 - rho^2")
    for rho in (0.0, 0.3, 0.5, 0.7, 0.9):
        runs = cuped_experiments(rho, seed=int(rho * 10))
        ratio = variance_of([r["cuped"] for r in runs]) / variance_of([r["plain"] for r in runs])
        print(f"   {rho:.1f}   {ratio:21.3f}   {1 - rho * rho:9.3f}")
    bad = cuped_experiments(0.7, post_treatment=True)
    good = cuped_experiments(0.7, seed=7)
    print(f"   true effect 0.300: pre-period covariate -> mean "
          f"{sum(r['cuped'] for r in good) / len(good):.3f}; in-experiment covariate -> "
          f"{sum(r['cuped'] for r in bad) / len(bad):.3f}")
    n = required_sample_size(3.0, 0.6)
    print(f"\n5. Sample size for sigma 3, effect 0.6: {n} users/arm (16 s^2/d^2 = "
          f"{16 * 9 / 0.36:.0f}); with CUPED at rho 0.7: {math.ceil(n * (1 - 0.49))}")
    print(f"   simulated power: plain at n={n}: {power_simulation(n, 0.7, 0.6, False):.2f}; "
          f"CUPED at n={math.ceil(n * 0.51)}: "
          f"{power_simulation(math.ceil(n * 0.51), 0.7, 0.6, True, seed=1):.2f}")

    print("\n6. Click-through per page view, randomized by user: 500 A/A tests x 1,000 users/arm")
    runs = ratio_aa_experiments()
    ratios = [r[k] for r in runs for k in ("r_t", "r_c")]
    spread = variance_of(ratios)
    delta_var = sum(r[k] for r in runs for k in ("var_t", "var_c")) / len(ratios)
    naive_var = sum(r[k] for r in runs for k in ("naive_t", "naive_c")) / len(ratios)
    print(f"   CTR {sum(ratios) / len(ratios):.3f}; sd of R across arms {math.sqrt(spread):.4f}; "
          f"delta method {math.sqrt(delta_var):.4f}; naive binomial {math.sqrt(naive_var):.4f}")
    for name, key in (("delta method", "var"), ("naive binomial", "naive")):
        fp = sum(abs(r["r_t"] - r["r_c"]) / math.sqrt(r[f"{key}_t"] + r[f"{key}_c"]) > 1.959964
                 for r in runs) / len(runs)
        print(f"   A/A false positive rate, {name:14s}: {fp:.1%}")

    print("\n7. 20 metrics, 4 truly moved (z shift 3), 2,000 experiments, q = alpha = 5%")
    print("   correction    P(any false win)   false discovery rate   power")
    for name, s in multiple_metrics_simulation().items():
        print(f"   {name:12s}  {s['fwer']:15.1%}   {s['fdr']:20.1%}   {s['power']:5.1%}")


if __name__ == "__main__":
    _demo()
