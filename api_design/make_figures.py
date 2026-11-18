"""
Draw every figure in api_design/README.md from the module's own simulations (deterministic).

    pagination_cost.png        rows read per page vs depth: offset vs keyset (measured)
    pagination_anomalies.png   duplicates and skips per traversal vs mutation rate
    idempotency_retries.png    charges per payment vs network loss: no key / key / crashes
    retry_schedule.png         webhook retry schedule and delivery delay after an outage
    webhook_storm.png          10,000 synchronized retries with and without jitter
    timing_attack.png          early-exit vs constant-time signature compare
    etag_contention.png        lost updates (blind PUT) and retries (If-Match) vs clients
    schema_compat.png          writer x reader compatibility: TLV vs positional encoding
    graphql_n1.png             SQL queries per GraphQL request: naive vs DataLoader

Run:
    python api_design/make_figures.py        (~30 s)
"""
from __future__ import annotations

import os
import random

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

import etag  # noqa: E402
import graphql_n1 as gql  # noqa: E402
import idempotency as idem  # noqa: E402
import pagination as pg  # noqa: E402
import schema_evolution as se  # noqa: E402
import webhooks as wh  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")
DPI = 120


def save(fig, name):
    os.makedirs(OUT, exist_ok=True)
    fig.tight_layout()
    path = os.path.join(OUT, name)
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def fig_pagination_cost():
    depths = [0, 100, 300, 1_000, 3_000, 10_000, 30_000, 100_000, 300_000, 999_000]
    cost = pg.rows_read_at_depth(1_000_000, 20, depths)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.5))
    x = [max(d, 1) for d in depths]
    a.loglog(x, cost["offset"], "o-", color="tab:red", label="LIMIT 20 OFFSET depth")
    a.loglog(x, cost["keyset"], "s-", color="tab:green",
             label="WHERE (key, id) > cursor LIMIT 20")
    a.set_xlabel("page depth (rows before the page)")
    a.set_ylabel("rows read for one page")
    a.set_title("Cost of ONE page at depth d (1,000,000-row table)")
    a.legend()
    a.grid(True, which="both", alpha=0.3)
    total_rows = np.array([1_000, 10_000, 100_000, 1_000_000])
    off_total = [sum(p * 20 + 20 for p in range(n // 20)) for n in total_rows]
    b.loglog(total_rows, off_total, "o-", color="tab:red", label="offset: ~ N² / (2 · 20)")
    b.loglog(total_rows, total_rows, "s-", color="tab:green", label="keyset: N")
    for n, o in zip(total_rows, off_total):
        b.annotate(f"x{o / n:,.0f}", (n, o), textcoords="offset points", xytext=(-10, 8),
                   fontsize=9, color="tab:red")
    b.set_xlabel("rows exported N (page size 20)")
    b.set_ylabel("total rows read")
    b.set_title("Paging through everything (an export job, a crawler)")
    b.legend()
    b.grid(True, which="both", alpha=0.3)
    save(fig, "pagination_cost.png")


def fig_pagination_anomalies():
    ks = [0, 1, 2, 3, 4, 6, 8]
    seeds = range(6)
    rows = {"offset dup": [], "offset skip": [], "keyset dup": [], "keyset skip": [],
            "mutable dup": [], "mutable skip": []}
    for k in ks:
        acc = {key: 0.0 for key in rows}
        for s in seeds:
            for m, label, moves in (("offset", "offset", 0), ("keyset", "keyset", 0),
                                    ("keyset", "mutable", k)):
                d, sk, stable = pg.anomaly_rate(m, 1_000, 20, k, k, seed=s, moves=moves)
                acc[f"{label} dup"] += 1000 * d / stable / len(seeds)
                acc[f"{label} skip"] += 1000 * sk / stable / len(seeds)
        for key in rows:
            rows[key].append(acc[key])
    fig, ax = plt.subplots(figsize=(10, 4.8))
    ax.plot(ks, rows["offset dup"], "o-", color="tab:red", label="offset: duplicates")
    ax.plot(ks, rows["offset skip"], "o--", color="tab:orange", label="offset: skipped rows")
    ax.plot(ks, rows["keyset dup"], "s-", color="tab:green",
            label="keyset, immutable key: duplicates")
    ax.plot(ks, rows["keyset skip"], "s--", color="tab:olive",
            label="keyset, immutable key: skipped rows")
    ax.plot(ks, rows["mutable dup"], "^-", color="tab:purple",
            label="keyset, MUTABLE key (+k rows re-keyed): duplicates")
    ax.plot(ks, rows["mutable skip"], "^--", color="tab:pink",
            label="keyset, MUTABLE key (+k rows re-keyed): skipped rows")
    ax.set_xlabel("inserts AND deletes between two page fetches (page size 20)")
    ax.set_ylabel("anomalies per 1,000 stable rows")
    ax.set_title("One client paging through 1,000 rows while others write (mean of 6 seeds)")
    ax.legend(fontsize=8)
    ax.grid(True, alpha=0.3)
    save(fig, "pagination_anomalies.png")
    return rows


def fig_idempotency():
    ps = [0.0, 0.05, 0.1, 0.15, 0.2, 0.25, 0.3, 0.4]
    series = {"none": [], "key": [], "crash_nokey": [], "crash_key": []}
    dbl = {"none": [], "crash_nokey": []}
    for p in ps:
        seed = int(p * 1000) + 1
        r0 = idem.simulate_payments(2_000, p, seed, use_keys=False)
        r1 = idem.simulate_payments(2_000, p, seed)
        r2 = idem.simulate_payments(2_000, p, seed, crash_rate=0.05, propagate=False)
        r3 = idem.simulate_payments(2_000, p, seed, crash_rate=0.05)
        for k, r in (("none", r0), ("key", r1), ("crash_nokey", r2), ("crash_key", r3)):
            series[k].append(r["charges_per_payment"])
        dbl["none"].append(100 * r0["double_charged"] / 2_000)
        dbl["crash_nokey"].append(100 * r2["double_charged"] / 2_000)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    pp = np.linspace(0, 0.4, 100)
    a.plot(pp, 1 / (1 - pp), "k:", label="theory, no key: 1/(1-p)")
    a.plot(ps, series["none"], "o-", color="tab:red", label="no idempotency key")
    a.plot(ps, series["crash_nokey"], "^-", color="tab:orange",
           label="key, 5% crashes, key not passed downstream")
    a.plot(ps, series["key"], "s-", color="tab:green", label="key (with or without crashes)")
    a.set_xlabel("p = probability a request or a response is lost")
    a.set_ylabel("charges per intended payment")
    a.set_title("2,000 payments, clients retry until they get an answer")
    a.legend(fontsize=9)
    a.grid(True, alpha=0.3)
    b.plot(ps, dbl["none"], "o-", color="tab:red", label="no idempotency key")
    b.plot(ps, dbl["crash_nokey"], "^-", color="tab:orange",
           label="key, 5% crashes, key not passed downstream")
    b.plot(ps, [0] * len(ps), "s-", color="tab:green", label="key end to end")
    b.set_xlabel("p = probability a request or a response is lost")
    b.set_ylabel("customers charged more than once (%)")
    b.set_title("Who gets a support ticket")
    b.legend(fontsize=9)
    b.grid(True, alpha=0.3)
    save(fig, "idempotency_retries.png")
    return series, dbl


def fig_retry_schedule():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    ds = wh.retry_delays(25)
    cum = np.concatenate([[0], np.cumsum(ds)]) / 3600
    a.step(range(len(cum)), cum, where="post", color="tab:blue",
           label="no jitter: min(6 h, 60 s · 2^k)")
    rng = random.Random(0)
    for i in range(30):
        dj = wh.retry_delays(25, jitter="equal", rng=rng)
        cj = np.concatenate([[0], np.cumsum(dj)]) / 3600
        a.step(range(len(cj)), cj, where="post", color="tab:orange", alpha=0.15,
               label="equal jitter (30 samples)" if i == 0 else None)
    a.axhline(72, color="gray", ls="--", label="3 days")
    a.set_xlabel("attempt number")
    a.set_ylabel("hours since the event")
    a.set_title("When each delivery attempt happens")
    a.legend()
    a.grid(True, alpha=0.3)
    outages = np.unique(np.logspace(0, np.log10(2_000), 70).astype(int))
    late_none, late_eq = [], []
    for o in outages:
        o_s = o * 60
        r = wh.simulate_storm(1, o_s, 10, "none")
        late_none.append((r["times"][0] - o_s) / 60)
        lates = [(wh.simulate_storm(1, o_s, 10, "equal", seed=s)["times"][0] - o_s) / 60
                 for s in range(20)]
        late_eq.append(np.mean(lates))
    b.loglog(outages, np.maximum(late_none, 0.05), "-", color="tab:blue", label="no jitter")
    b.loglog(outages, late_eq, "-", color="tab:orange", label="equal jitter (mean of 20)")
    b.loglog(outages, outages, "k:", label="y = outage length")
    b.set_xlabel("receiver outage (minutes)")
    b.set_ylabel("delivery after the receiver is back (minutes)")
    b.set_title("The price of backoff: up to one interval late")
    b.legend()
    b.grid(True, which="both", alpha=0.3)
    save(fig, "retry_schedule.png")


def fig_storm():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    colors = {"none": "tab:red", "equal": "tab:green", "full": "tab:blue"}
    results = {}
    for j in ("none", "equal", "full"):
        r = wh.simulate_storm(10_000, 1800, 50, j, seed=1)
        results[j] = r
        per_min = np.zeros(361)
        for s, c in r["per_second"].items():
            if s // 60 <= 360:
                per_min[s // 60] += c
        a.semilogy(np.arange(361), np.maximum(per_min, 0.8), color=colors[j], lw=1,
                   label=f"jitter={j}")
        t = np.array(r["times"]) / 3600
        b.plot(np.sort(t), np.arange(1, len(t) + 1) / 10_000, color=colors[j],
               label=f"jitter={j}: {len(t):,} delivered")
    a.axhline(50 * 60, color="k", ls="--", label="receiver capacity 3,000/min")
    a.axvline(30, color="gray", ls=":", label="receiver back at 30 min")
    a.set_xlabel("minutes since 10,000 events were created")
    a.set_ylabel("delivery attempts per minute (log)")
    a.set_title("Attempts hitting the receiver")
    a.legend(fontsize=8, loc="center right")
    a.grid(True, alpha=0.3)
    b.set_xscale("log")
    b.set_xlabel("hours since the events were created (log)")
    b.set_ylabel("fraction of events delivered")
    b.set_title("Delivery CDF (30 attempts max)")
    b.set_xlim(0.3, 100)
    b.legend(fontsize=9)
    b.grid(True, which="both", alpha=0.3)
    save(fig, "webhook_storm.png")
    return results


def fig_timing():
    secret, now, payload = b"whsec_test", 1_700_000_000, b'{"id":"evt_1"}'
    target = wh.signature(secret, now, payload)
    rng = random.Random(4)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.4))
    prefix = list(range(0, 65, 4))
    leak, flat = [], []
    for k in prefix:
        guess = (target[:k] + "".join(rng.choice("0123456789abcdef")
                                      for _ in range(64 - k)))
        if k < 64 and guess[k] == target[k]:
            guess = guess[:k] + ("0" if target[k] != "0" else "1") + guess[k + 1:]
        leak.append(wh.leaky_equals(guess, target)[1])
        flat.append(wh.constant_time_equals(guess, target)[1])
    a.plot(prefix, leak, "o-", color="tab:red", label="early-exit == (leaks)")
    a.plot(prefix, flat, "s-", color="tab:green", label="hmac.compare_digest (constant)")
    a.set_xlabel("correct leading hex characters in the guess")
    a.set_ylabel("compare time (character comparisons)")
    a.set_title("What the attacker measures")
    a.legend()
    a.grid(True, alpha=0.3)
    for name, cmp, color in (("early-exit", wh.leaky_equals, "tab:red"),
                             ("constant-time", wh.constant_time_equals, "tab:green")):
        progress, queries = [], [0]
        known = ""
        for pos in range(64):
            best, best_t = "0", -1
            for c in "0123456789abcdef":
                _, t = cmp((known + c).ljust(64, "0"), target)
                if t > best_t:
                    best, best_t = c, t
            known += best
            queries.append(queries[-1] + 16)
            progress.append(sum(1 for x, y in zip(known, target) if x == y))
        b.plot(queries[1:], progress, color=color, label=name)
    b.set_xlabel("oracle queries")
    b.set_ylabel("characters of the signature correct")
    b.set_title("Forging a 64-char HMAC by timing, one char at a time")
    b.legend()
    b.grid(True, alpha=0.3)
    save(fig, "timing_attack.png")


def fig_etag():
    clients = [1, 2, 4, 8, 16, 32]
    lost, rpw, rpw_blind = [], [], []
    for n in clients:
        bl = [etag.simulate(n, 20, False, s) for s in range(3)]
        im = [etag.simulate(n, 20, True, s) for s in range(3)]
        lost.append(100 * np.mean([r["lost"] / r["expected"] for r in bl]))
        rpw.append(np.mean([r["requests_per_write"] for r in im]))
        rpw_blind.append(2.0)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.4))
    a.plot(clients, lost, "o-", color="tab:red")
    a.plot(clients, [100 * (1 - 1 / n) for n in clients], "k:",
           label="upper bound 1 - 1/n: all n writes overlap, one survives")
    a.set_xscale("log", base=2)
    a.set_xlabel("concurrent clients doing read-modify-write on one document")
    a.set_ylabel("updates lost (%)")
    a.set_title("Blind PUT: last writer wins, silently")
    a.legend()
    a.grid(True, alpha=0.3)
    b.plot(clients, rpw, "s-", color="tab:green", label="If-Match + retry on 412")
    b.plot(clients, rpw_blind, "o--", color="tab:red", label="blind PUT (but wrong)")
    b.set_xscale("log", base=2)
    b.set_xlabel("concurrent clients on one document")
    b.set_ylabel("HTTP requests per successful update")
    b.set_title("If-Match: correct, pays in retries under contention")
    b.legend()
    b.grid(True, alpha=0.3)
    save(fig, "etag_contention.png")
    return clients, lost, rpw


def fig_schema():
    code = {"ok": 0, "error": 1, "corrupt": 2}
    names = [v.name[5:] for v in se.VERSIONS]
    fig, axes = plt.subplots(1, 2, figsize=(11, 5.2))
    cmap = matplotlib.colors.ListedColormap(["#7fc97f", "#fdc086", "#e7298a"])
    for ax, enc in zip(axes, ("tlv", "positional")):
        m = np.array([[code[se.compatibility(w, r, enc, 120)] for r in se.VERSIONS]
                      for w in se.VERSIONS])
        ax.imshow(m, cmap=cmap, vmin=0, vmax=2)
        inv = {v: k for k, v in code.items()}
        for i in range(len(names)):
            for j in range(len(names)):
                ax.text(j, i, inv[m[i, j]], ha="center", va="center", fontsize=10)
        ax.set_xticks(range(len(names)))
        ax.set_xticklabels(names, rotation=20)
        ax.set_yticks(range(len(names)))
        ax.set_yticklabels(names)
        ax.set_xlabel("reader schema")
        ax.set_ylabel("writer schema")
        ax.set_title("tag-length-value (protobuf-style)" if enc == "tlv"
                     else "positional (columns in order)")
    fig.suptitle("Can a reader of version X decode data written by version Y? "
                 "(green ok, orange loud error, pink SILENT corruption)", fontsize=11)
    save(fig, "schema_compat.png")


def fig_graphql():
    ns = [1, 2, 3, 5, 8, 10, 15, 20, 30, 50]
    naive, batched, bound, nodes = [], [], [], []
    for n in ns:
        q = gql.page_query(n, n, n)
        a, b = gql.DB(), gql.DB()
        gql.execute_naive(a, q)
        gql.execute_batched(b, q)
        naive.append(a.queries)
        batched.append(b.queries)
        bound.append(gql.max_objects(q))
        nodes.append(gql.max_nodes(q))
    fig, ax = plt.subplots(figsize=(10, 4.8))
    ax.semilogy(ns, naive, "o-", color="tab:red", label="naive resolvers (N+1)")
    ax.semilogy(ns, batched, "s-", color="tab:green", label="DataLoader (one query per level)")
    ax.semilogy(ns, bound, "^:", color="tab:purple",
                label="worst-case objects incl. authors (max_objects), before running")
    ax.semilogy(ns, nodes, "v:", color="tab:blue",
                label="connection nodes as GitHub counts them (max_nodes)")
    ax.axhline(500_000, color="gray", ls="--", label="GitHub's node limit 500,000")
    ax.set_xlabel("n in users(first: n) { posts(first: n) { comments(first: n) { author } } }")
    ax.set_ylabel("count (log)")
    ax.set_title("SQL queries per GraphQL request (500 users, 0-8 posts each, 0-5 comments)")
    ax.legend(loc="lower right", bbox_to_anchor=(1, 0.08))
    ax.grid(True, which="both", alpha=0.3)
    save(fig, "graphql_n1.png")
    return ns, naive


def main():
    print("Drawing figures into api_design/images/")
    fig_pagination_cost()
    rows = fig_pagination_anomalies()
    print("    anomalies per 1,000 rows (k = 0,1,2,3,4,6,8):",
          {k: [round(x, 1) for x in v] for k, v in rows.items()})
    series, dbl = fig_idempotency()
    print("    charges/payment no key:", [round(x, 3) for x in series["none"]])
    print("    charges/payment crash no prop:", [round(x, 3) for x in series["crash_nokey"]])
    print("    double charged % no key:", [round(x, 1) for x in dbl["none"]])
    fig_retry_schedule()
    res = fig_storm()
    for j, r in res.items():
        print(f"    storm {j}: delivered {r['delivered']}, attempts {r['attempts']}, "
              f"all at {r['all_delivered_s'] / 60:.0f} min")
    fig_timing()
    clients, lost, rpw = fig_etag()
    print("    etag lost %:", [round(float(x), 1) for x in lost], "req/write:",
          [round(float(x), 2) for x in rpw])
    fig_schema()
    ns, naive = fig_graphql()
    print("    graphql naive queries:", dict(zip(ns, naive)))


if __name__ == "__main__":
    main()
