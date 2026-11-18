"""
Draws every picture in principal/README.md from the module's own code (deterministic, ~5 s).

Run:
    python principal/make_figures.py
"""
from __future__ import annotations

import math
import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

import capacity as cap  # noqa: E402
import cost_model as cm  # noqa: E402
import mock_interview as mi  # noqa: E402
import tradeoff_matrix as tm  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
IMAGES = os.path.join(HERE, "images")
COLORS = ["#4C72B0", "#55A868", "#C44E52", "#8172B2", "#CCB974", "#64B5CD", "#DD8452"]


def save(fig, name):
    os.makedirs(IMAGES, exist_ok=True)
    fig.tight_layout()
    path = os.path.join(IMAGES, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def time_allocation():
    fig, ax = plt.subplots(figsize=(11, 3.6))
    for row, minutes in enumerate((60, 45)):
        for i, (name, start, stop) in enumerate(mi.schedule(minutes)):
            ax.barh(row, stop - start, left=start, color=COLORS[i], edgecolor="white",
                    label=name if row == 0 else None)
            ax.text((start + stop) / 2, row, f"{stop - start}", ha="center", va="center",
                    color="white", fontsize=10, fontweight="bold")
    ax.set_yticks([0, 1])
    ax.set_yticklabels(["60-min interview", "45-min interview"])
    ax.set_xlabel("minutes since the interviewer said 'design X'")
    ax.set_xlim(0, 60)
    ax.set_title("Where the time goes: one third of the interview is deep dives")
    ax.legend(ncol=3, loc="upper center", bbox_to_anchor=(0.5, -0.3), fontsize=9, frameon=False)
    save(fig, "time_allocation.png")


def cost_breakdown():
    fig, axes = plt.subplots(1, 3, figsize=(13, 4.4))
    for ax, make in zip(axes, cm.SAMPLES):
        arch = make()
        labels = ["on-demand", "3-yr commit"]
        bottoms = np.zeros(2)
        for i, cat in enumerate(cm.CATEGORIES):
            vals = np.array([cm.monthly_bill(arch, c)[cat] for c in ("on_demand", "reserved_3y")])
            ax.bar(labels, vals / 1000, bottom=bottoms / 1000, color=COLORS[i], label=cat,
                   width=0.55)
            bottoms += vals
        for x, total in enumerate(bottoms):
            ax.text(x, total / 1000 * 1.01, f"${total / 1000:,.1f}k", ha="center", va="bottom",
                    fontsize=9)
        ax.set_ylim(0, bottoms.max() / 1000 * 1.15)
        ax.set_title(arch.name)
        ax.set_ylabel("$ thousand per month")
    axes[0].legend(fontsize=8, loc="upper right")
    fig.suptitle("Monthly bill by category (approximate 2024 us-east-1 list prices, illustrative)",
                 fontsize=11)
    save(fig, "cost_breakdown.png")


def cost_decisions():
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12, 4.4))
    u = np.linspace(0, 1, 101)
    rate = cm.PRICES["general_hr"]
    a1.plot(u * 100, [cm.cost_at_utilization(rate, x, "on_demand") for x in u],
            label="on-demand (pay per hour used)", color=COLORS[0])
    for c, col in (("reserved_1y", COLORS[1]), ("reserved_3y", COLORS[2])):
        a1.plot(u * 100, [cm.cost_at_utilization(rate, x, c) for x in u], label=c, color=col)
        be = cm.commitment_breakeven(c)
        a1.axvline(be * 100, color=col, ls=":", lw=1)
        a1.text(be * 100 + 1, 20, f"break-even\n{be * 100:.0f}%", color=col, fontsize=8)
    a1.set_xlabel("fraction of the month the instance is needed (%)")
    a1.set_ylabel("$ per month for one 4-vCPU instance")
    a1.set_title("Commit only for the baseline you will surely use")
    a1.legend(fontsize=8, loc="upper left")

    horizon = 156
    build, buy, be = cm.build_vs_buy(3, 1.5, 8_000, 45_000, horizon)
    build_v, _, be_v = cm.build_vs_buy(3, 1.5, 8_000, 45_000, horizon, vendor_during_build=True)
    m = np.arange(1, horizon + 1)
    a2.plot(m, np.array(build) / 1e6, label="build (3 eng-years, then 1.5 FTE + infra)",
            color=COLORS[3])
    a2.plot(m, np.array(build_v) / 1e6, ls="--", color=COLORS[3],
            label="build, paying the vendor until it ships (month 12)")
    a2.plot(m, np.array(buy) / 1e6, label="buy ($45k/month vendor)", color=COLORS[4])
    for month, y in ((be, 5.2), (be_v, 1.0)):
        if month:
            a2.axvline(month, color="gray", ls=":")
            a2.text(month + 2, y, f"break-even\nmonth {month}", fontsize=8)
    a2.set_xlabel("months from decision")
    a2.set_ylabel("cumulative cost ($ million)")
    a2.set_title("Build vs buy: month 49, or 143 if the vendor runs meanwhile")
    a2.legend(fontsize=8, loc="upper left")
    save(fig, "cost_decisions.png")


def capacity_forecast():
    hist = cap.sample_history()
    g, seas, base = cap.fit_growth(hist)
    fitted = cap.forecast(base, g, len(hist), seasonal=seas)
    now = base * (1 + g) ** len(hist)
    future = cap.forecast(now, g, 24)
    caps = cap.procurement(future, 1_000, lead_time=3)
    jit = [cap.plan(v, 1_000).total for v in future]
    fig, ax = plt.subplots(figsize=(12, 4.8))
    h = np.arange(len(hist))
    f = np.arange(len(hist), len(hist) + 24)
    ax.plot(h, np.array(hist) / 1e3, ".", color=COLORS[0], label="history: monthly peak QPS")
    ax.plot(h, np.array(fitted) / 1e3, color=COLORS[0], lw=1,
            label=f"fit: {100 * g:.1f}%/month growth x seasonality")
    ax.plot(f, np.array(future) / 1e3, color=COLORS[2], lw=2, label="forecast peak QPS")
    ax.step(f, np.array(caps) * 0.6, where="post", color=COLORS[1], lw=2,
            label="usable capacity at 60% (quarterly orders, 3-month lead)")
    ax.step(f, np.array(jit) * 0.6, where="post", color=COLORS[1], lw=1, ls="--",
            label="usable capacity if you could buy just in time")
    ax.step(f, np.array(caps) * 1.0, where="post", color="gray", lw=1, ls=":",
            label="raw capacity (100% of every server)")
    ax.axvline(len(hist) - 0.5, color="black", lw=0.8)
    ax.text(len(hist), ax.get_ylim()[1] * 0.92, " today", fontsize=9)
    ax.set_xlabel("month")
    ax.set_ylabel("thousand requests per second")
    ax.set_title("Capacity plan: forecast with growth + seasonality, then buy ahead of the peak")
    ax.legend(fontsize=8, loc="upper left")
    save(fig, "capacity_forecast.png")


def headroom_tax():
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12, 4.4))
    utils = np.linspace(0.4, 0.95, 56)
    configs = [("N+0, 1 zone", dict(spares=0, zones=1, survive_zone_loss=False)),
               ("N+2, 1 zone", dict(zones=1, survive_zone_loss=False)),
               ("N+2, 3 zones, policy B: survive a zone at 85%", dict()),
               ("N+2, 2 zones, policy B: survive a zone at 85%", dict(zones=2)),
               ("N+2, 3 zones, policy A: stay at the target", dict(policy="A"))]
    for i, (label, kw) in enumerate(configs):
        a1.plot(utils * 100, [cap.plan(50_000, 1_000, target_util=x, **kw).total for x in utils],
                label=label, color=COLORS[i if i < 4 else 2], ls="--" if i == 4 else "-")
    a1.axhline(50, color="black", ls=":", lw=1)
    a1.text(72, 51.5, "50 servers = 100% busy at peak", fontsize=8)
    a1.set_xlabel("target utilization at peak (%)")
    a1.set_ylabel("servers for 50k QPS (1k QPS each)")
    a1.set_title("The headroom tax")
    a1.legend(fontsize=8)

    sizes = np.arange(5, 401, 5)
    for i, spares in enumerate((1, 2, 3, 5)):
        a2.semilogy(sizes, [cap.overload_probability(int(n), spares, 0.01) * 8760 for n in sizes],
                    label=f"N+{spares}", color=COLORS[i])
    a2.axhline(8.76, color="gray", ls=":", lw=1)
    a2.text(10, 10.5, "0.1% of hours", fontsize=8)
    a2.set_ylim(1e-3, 1e4)
    a2.set_xlabel("fleet size (servers), each down 1% of hours")
    a2.set_ylabel("hours/year below planned headroom")
    a2.set_title("A fixed N+2 does not scale with the fleet")
    a2.legend(fontsize=8)
    save(fig, "headroom_tax.png")


def decision_tornado():
    d = tm.ledger_decision()
    rows = sorted(tm.tornado(d), key=lambda r: abs(r[2] - r[1]))
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(13, 4.6), gridspec_kw={"width_ratios": [1.6, 1]})
    for y, (name, lo, hi) in enumerate(rows):
        a1.barh(y - 0.18, lo, 0.36, color=COLORS[0], label="weight -50%" if y == 0 else None)
        a1.barh(y + 0.18, hi, 0.36, color=COLORS[2], label="weight +50%" if y == 0 else None)
        k = d.criteria.index(name)
        lo_w, lw, hi_w, hw = tm.flip_interval(d, k)
        flips = []
        if lw is not None:
            flips.append(f"< {lo_w:.2f}")
        if hw is not None:
            flips.append(f"> {hi_w:.2f}")
        a1.text(0.74, y, f"w={d.weights[k]}: " + ("flips if w " + " or ".join(flips) if flips else "never flips"),
                va="center", fontsize=8)
    a1.set_yticks(range(len(rows)))
    a1.set_yticklabels([r[0] for r in rows], fontsize=9)
    a1.set_xlim(0, 1.25)
    a1.axvline(0, color="black", lw=0.8)
    a1.set_xlabel("Postgres's lead over the runner-up (weighted score points)")
    a1.set_title("Tornado: which weight could change the decision?")
    a1.legend(fontsize=8, loc="lower right")

    labels = [o.replace(" ", "\n", 1) for o in d.options]
    x = np.arange(len(labels))
    p1 = tm.win_probability(d, sigma=0.35)
    p2 = tm.win_probability(d, sigma=0.35, score_noise=0.75)
    a2.bar(x - 0.2, np.array(p1) * 100, 0.4, label="weights uncertain (+/-35%)", color=COLORS[1])
    a2.bar(x + 0.2, np.array(p2) * 100, 0.4, label="+ scores uncertain (sd 0.75)", color=COLORS[3])
    for xi, (v1, v2) in enumerate(zip(p1, p2)):
        a2.text(xi - 0.2, v1 * 100 + 1, f"{v1 * 100:.0f}%", ha="center", fontsize=8)
        a2.text(xi + 0.2, v2 * 100 + 1, f"{v2 * 100:.0f}%", ha="center", fontsize=8)
    a2.set_xticks(x)
    a2.set_xticklabels(labels, fontsize=8)
    a2.set_ylabel("% of 20,000 trials won")
    a2.set_ylim(0, 105)
    a2.set_title("How confident is the decision?")
    a2.legend(fontsize=8)
    save(fig, "decision_tornado.png")


def level_radar():
    n = len(mi.SIGNALS)
    angles = [2 * math.pi * i / n for i in range(n)] + [0]
    fig = plt.figure(figsize=(9, 6.4))
    ax = fig.add_subplot(111, polar=True)
    ax.set_theta_offset(math.pi / 2)
    ax.set_theta_direction(-1)
    ax.set_rlabel_position(360 / n / 2)
    ax.tick_params(axis="x", pad=16)
    for i, lvl in enumerate(mi.LEVELS):
        vals = mi.BARS[lvl] + mi.BARS[lvl][:1]
        ax.plot(angles, vals, color=COLORS[i], lw=2, label=f"{lvl} (minimum per signal)")
        ax.fill(angles, vals, color=COLORS[i], alpha=0.12)
    ex = mi.bar_example("principal")
    ax.plot(angles, ex + ex[:1], color=COLORS[2], lw=1.5, ls="--",
            label="principal example: + any two more 4s")
    ax.set_xticks(angles[:-1])
    ax.set_xticklabels([s.replace(" / ", "/\n").replace(" & ", " &\n") for s in mi.SIGNALS],
                       fontsize=9)
    ax.set_yticks([1, 2, 3, 4])
    ax.set_yticklabels(["1 rescue", "2 prompted", "3 solid", "4 reframes"], fontsize=7)
    ax.set_ylim(0, 4)
    ax.set_title("The bar per level on 7 signals (rubric in mock_interview.py)", pad=24)
    ax.legend(loc="upper right", bbox_to_anchor=(1.42, 1.12), fontsize=8)
    save(fig, "level_radar.png")


def main():
    print("Drawing principal/ figures")
    time_allocation()
    cost_breakdown()
    cost_decisions()
    capacity_forecast()
    headroom_tax()
    decision_tornado()
    level_radar()


if __name__ == "__main__":
    main()
