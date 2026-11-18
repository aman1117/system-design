"""
A weighted decision matrix with sensitivity analysis: which weight change flips the decision?

What it builds:
  - Decision           options x criteria scores (1-5) and criterion weights
  - totals()/ranking() weighted average score per option
  - flip_interval()    for one criterion, the exact range of its weight in which the current
                       winner stays the winner (closed form), and who wins outside it
  - brute_flip()       the same found by scanning the weight (used by the check)
  - tornado()          winner's margin when each weight swings +/-50%
  - win_probability()  Monte Carlo over uncertain weights: how often does each option win?

Key idea: a decision matrix is not there to compute the answer; it is there to find out what
you would have to believe for the answer to change. Varying one weight w_k with the others
fixed, the gap between the winner * and a challenger j is

    gap(w_k) = [(A_* - A_j) + w_k (s_k* - s_kj)] / (W + w_k)

where A is the weighted sum over the other criteria and W their total weight. The denominator
is positive, so the sign of the gap is the sign of a LINEAR function of w_k: there is exactly
one flip point, w_k = (A_* - A_j) / (s_kj - s_k*). Say it in the meeting: "Postgres wins
unless you weight 5-year scale headroom above 5.7 out of 5."

Run:
    python principal/tradeoff_matrix.py
"""
from __future__ import annotations

import math
import random
from dataclasses import dataclass


@dataclass
class Decision:
    title: str
    options: list
    criteria: list
    weights: list           # one per criterion, >= 0
    scores: list            # scores[option][criterion], 1..5

    def totals(self, weights=None) -> list:
        w = self.weights if weights is None else weights
        tw = sum(w)
        return [sum(wi * si for wi, si in zip(w, row)) / tw for row in self.scores]

    def winner(self, weights=None) -> int:
        t = self.totals(weights)
        return max(range(len(t)), key=lambda i: (t[i], -i))

    def ranking(self, weights=None) -> list:
        t = self.totals(weights)
        return sorted(range(len(t)), key=lambda i: (-t[i], i))


def flip_interval(d: Decision, k: int) -> tuple:
    """Return (lo, lo_winner, hi, hi_winner): the current winner stays the winner while
    lo < w_k < hi (other weights fixed). lo_winner/hi_winner take over just outside; None
    means no flip on that side (lo = 0 or hi = inf)."""
    star = d.winner()
    w = d.weights
    lo, lo_who, hi, hi_who = 0.0, None, math.inf, None
    for j in range(len(d.options)):
        if j == star:
            continue
        a_star = sum(w[i] * d.scores[star][i] for i in range(len(w)) if i != k)
        a_j = sum(w[i] * d.scores[j][i] for i in range(len(w)) if i != k)
        slope = d.scores[star][k] - d.scores[j][k]
        if slope == 0:
            continue
        point = (a_j - a_star) / slope        # where (a_* - a_j) + w * slope = 0
        if slope < 0 and point < hi:          # winner gets worse as w_k grows
            hi, hi_who = point, j
        elif slope > 0 and point > lo:        # winner gets worse as w_k shrinks
            lo, lo_who = point, j
    return lo, lo_who, hi, hi_who


def brute_flip(d: Decision, k: int, step: float = 0.05, top: float = 20.0,
               tol: float = 1e-7) -> tuple:
    """Scan w_k upward and downward from its current value in steps of `step` until the winner
    changes, then bisect the last step down to `tol`. Weights stay > 0 (a zero weight means
    dropping the criterion, where ties appear). Returns (down, up); None = no flip."""
    star = d.winner()

    def wins(x):
        w = list(d.weights)
        w[k] = x
        return d.winner(w) == star

    def bisect(inside, outside):
        while abs(outside - inside) > tol:
            mid = (inside + outside) / 2
            if wins(mid):
                inside = mid
            else:
                outside = mid
        return outside

    up = down = None
    x = d.weights[k]
    while x < top:
        nxt = x + step
        if not wins(nxt):
            up = bisect(x, nxt)
            break
        x = nxt
    x = d.weights[k]
    while x > 1e-9:
        nxt = max(1e-9, x - step)
        if not wins(nxt):
            down = bisect(x, nxt)
            break
        x = nxt
    return down, up


def tornado(d: Decision, swing: float = 0.5) -> list:
    """For each criterion: (name, margin at w*(1-swing), margin at w*(1+swing)), where margin is
    the current winner's score minus the best other option's score (negative = it loses)."""
    star = d.winner()
    out = []
    for k, name in enumerate(d.criteria):
        margins = []
        for f in (1 - swing, 1 + swing):
            w = list(d.weights)
            w[k] *= f
            t = d.totals(w)
            margins.append(t[star] - max(t[j] for j in range(len(t)) if j != star))
        out.append((name, margins[0], margins[1]))
    return out


def win_probability(d: Decision, trials: int = 20_000, sigma: float = 0.35,
                    score_noise: float = 0.0, seed: int = 1) -> list:
    """Multiply every weight by exp(N(0, sigma)) (independent, log-normal: 'I might be off by
    ~35% on any weight'); optionally add N(0, score_noise) to every score. Count winners."""
    rng = random.Random(seed)
    wins = [0] * len(d.options)
    for _ in range(trials):
        w = [wi * math.exp(rng.gauss(0, sigma)) for wi in d.weights]
        scores = d.scores
        if score_noise:
            scores = [[s + rng.gauss(0, score_noise) for s in row] for row in d.scores]
        trial = Decision(d.title, d.options, d.criteria, w, scores)
        wins[trial.winner()] += 1
    return [x / trials for x in wins]


def ledger_decision() -> Decision:
    """Illustrative scores for choosing the primary datastore of a new payments ledger
    (~2k writes/s today, 5-year plan). The judgement is in the scores; the matrix only
    makes the judgement explicit and testable."""
    return Decision(
        "Primary datastore for a payments ledger",
        options=["Postgres + replicas", "DynamoDB-style KV", "Spanner-style NewSQL"],
        criteria=["Correctness (multi-row ACID)", "Team familiarity / operability",
                  "5-year scale headroom", "Cost at current scale",
                  "Reversibility / lock-in", "Multi-region readiness"],
        weights=[5, 4, 3, 3, 2, 2],
        scores=[[5, 5, 2, 5, 4, 2],
                [3, 3, 5, 3, 2, 4],
                [5, 2, 5, 2, 3, 5]],
    )


def main():
    d = ledger_decision()
    t = d.totals()
    print(f"Decision: {d.title}\n")
    print(f"  {'criterion':32s} {'weight':>6s}" + "".join(f"{o[:12]:>14s}" for o in d.options))
    for k, c in enumerate(d.criteria):
        print(f"  {c:32s} {d.weights[k]:6.1f}"
              + "".join(f"{d.scores[i][k]:14d}" for i in range(len(d.options))))
    print(f"  {'weighted score':32s} {'':6s}" + "".join(f"{x:14.2f}" for x in t))
    star = d.winner()
    print(f"\n  winner: {d.options[star]}\n")

    print("  Flip points (one weight at a time, others fixed):")
    for k, c in enumerate(d.criteria):
        lo, lo_who, hi, hi_who = flip_interval(d, k)
        parts = []
        if lo_who is not None:
            parts.append(f"below {lo:.2f} -> {d.options[lo_who]}")
        if hi_who is not None:
            parts.append(f"above {hi:.2f} -> {d.options[hi_who]}")
        print(f"    {c:32s} now {d.weights[k]:.0f}: " + ("; ".join(parts) or "never flips"))

    print("\n  Tornado (winner's margin when one weight swings -50% / +50%):")
    for name, m_lo, m_hi in sorted(tornado(d), key=lambda r: -abs(r[2] - r[1])):
        print(f"    {name:32s} {m_lo:+.3f} .. {m_hi:+.3f}")

    for sigma, noise in ((0.35, 0.0), (0.35, 0.75)):
        p = win_probability(d, sigma=sigma, score_noise=noise)
        print(f"\n  Win probability, weights x exp(N(0,{sigma})), score noise {noise}: "
              + ", ".join(f"{o} {100 * x:.1f}%" for o, x in zip(d.options, p)))


if __name__ == "__main__":
    main()
