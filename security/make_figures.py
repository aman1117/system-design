"""
Draw every figure in security/README.md from the module's own code (deterministic).

    password_cost.png        attacker time-to-crack vs work factor, and the defender's CPU bill
    token_tradeoffs.png      access-token TTL: revocation exposure vs refresh load; stolen
                             refresh tokens under three rotation policies
    zanzibar_fanout.png      Check dispatches vs group nesting depth: no cache, cache, Leopard
    new_enemy.png            stale-snapshot violations vs replica lag, and the cost of zookies
    envelope_rotation.png    bytes touched by a key rotation: re-encrypt vs re-wrap
    credential_stuffing.png  accounts compromised as defence layers are added, two botnets
    merkle_proofs.png        inclusion / consistency proof size vs log size, vs a hash chain
    security_plane.png       a JWKS outage under three cache policies; CA outage vs certificate
                             lifetime (simulated fleet on the closed form)

Run:
    python security/make_figures.py        (~20 s)
"""
from __future__ import annotations

import math
import os
import random

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

import abuse  # noqa: E402
import audit_log as al  # noqa: E402
import degraded as dg  # noqa: E402
import envelope as env  # noqa: E402
import passwords as pw  # noqa: E402
import tokens as tk  # noqa: E402
import zanzibar as zz  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")
DPI = 120
# PBKDF2-HMAC-SHA256 speed of one core measured by `python security/passwords.py` on the
# author's laptop (600,000 iterations in ~370 ms). Re-measure on your hardware.
ITER_PER_CORE_S = 1.6e6


def save(fig, name):
    os.makedirs(OUT, exist_ok=True)
    fig.tight_layout()
    path = os.path.join(OUT, name)
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def fig_password_cost():
    iters = np.logspace(0, 7, 50)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.8))
    styles = [("top-1M breached password (20 bits)", 20.0, "tab:red"),
              ("8 random lowercase (38 bits)", 37.6, "tab:orange"),
              ("8 random printable (53 bits)", 52.6, "tab:blue"),
              ("6 diceware words (77 bits)", 77.5, "tab:green")]
    for label, bits, color in styles:
        yrs = [pw.years_to_crack(bits, pw.attacker_guesses_per_s("pbkdf2_sha256", n))
               for n in iters]
        a.loglog(iters, yrs, color=color, label=label)
        a.scatter([1], [pw.years_to_crack(bits, pw.attacker_guesses_per_s("sha256"))],
                  color=color, marker="x", s=50, zorder=5)
    for y, txt in ((1 / 365.25, "1 day"), (1.0, "1 year"), (100.0, "100 years")):
        a.axhline(y, color="grey", ls=":", lw=1)
        a.text(1.4e7, y * 1.6, txt, fontsize=8, color="grey")
    a.set_xlim(0.5, 1.5e8)
    a.axvline(600_000, color="black", ls="--", lw=1)
    a.text(600_000 * 1.2, 1e-9, "600k\n(OWASP 2023,\nPBKDF2)", fontsize=8)
    a.set_xlabel("PBKDF2-HMAC-SHA256 iterations (x = unsalted SHA-256)")
    a.set_ylabel("expected time to crack ONE hash, 1 GPU (years)")
    a.set_title("Attacker: every iteration multiplies the cost per guess")
    a.set_ylim(1e-13, 1e14)
    a.legend(fontsize=8, loc="upper left")
    a.grid(True, which="major", alpha=0.3)

    peak_logins = [100, 1_000, 10_000]
    for rate, color in zip(peak_logins, ["tab:green", "tab:blue", "tab:purple"]):
        cores = [rate * n / ITER_PER_CORE_S for n in iters]
        b.loglog(iters, cores, color=color, label=f"{rate:,} logins/s at peak")
    b.axvline(600_000, color="black", ls="--", lw=1)
    b.axhline(1, color="grey", ls=":", lw=1)
    b.set_xlabel("PBKDF2-HMAC-SHA256 iterations")
    b.set_ylabel("CPU cores busy hashing passwords")
    b.set_title(f"Defender: cores = logins/s x iterations / {ITER_PER_CORE_S:.1e} per core-s")
    b.legend(fontsize=8)
    b.grid(True, which="major", alpha=0.3)
    save(fig, "password_cost.png")


def fig_token_tradeoffs():
    rng = random.Random(1)
    ttls = np.array([60, 300, 900, 1800, 3600, 4 * 3600, 12 * 3600, 86400], dtype=float)
    revokes = [rng.uniform(0, 1e7) for _ in range(20_000)]
    exposure = [tk.revocation_exposure(t, revokes) / 60 for t in ttls]
    sessions = 10_000_000
    load = sessions / ttls
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.6))
    a.loglog(ttls / 60, exposure, "o-", color="tab:red",
             label="mean exposure after revocation (sim)")
    a.loglog(ttls / 60, ttls / 60, ":", color="tab:red", label="worst case = TTL")
    a.set_xlabel("access-token lifetime (minutes)")
    a.set_ylabel("minutes a revoked token still works", color="tab:red")
    a2 = a.twinx()
    a2.loglog(ttls / 60, load, "s--", color="tab:blue",
              label="refresh calls/s, 10M active sessions")
    a2.set_ylabel("token refreshes per second", color="tab:blue")
    a.set_ylim(0.3, 3e4)
    a2.set_ylim(80, 3e6)
    a.set_title("Short tokens: less exposure, more refresh traffic")
    h1, l1 = a.get_legend_handles_labels()
    h2, l2 = a2.get_legend_handles_labels()
    a.legend(h1 + h2, l1 + l2, fontsize=8, loc="upper left")
    a.grid(True, which="major", alpha=0.3)

    modes = ["static", "rotate", "rotate+reuse"]
    labels = ["no rotation", "rotation,\nno reuse detection", "rotation +\nreuse detection"]
    data = [[tk.theft_simulation(m, s) for s in range(200)] for m in modes]
    means = [np.mean(d) for d in data]
    worst = [max(d) for d in data]
    x = np.arange(3)
    b.bar(x - 0.18, means, 0.36, color="tab:red", label="mean")
    b.bar(x + 0.18, worst, 0.36, color="tab:orange", label="worst of 200")
    for i in range(3):
        b.text(x[i] - 0.18, means[i] * 1.1 + 0.05, f"{means[i]:.1f} h", ha="center", fontsize=8)
        b.text(x[i] + 0.18, worst[i] * 1.1 + 0.05, f"{worst[i]:.1f} h", ha="center", fontsize=8)
    b.set_yscale("log")
    b.set_ylim(0.05, 600)
    b.set_xticks(x)
    b.set_xticklabels(labels)
    b.set_ylabel("hours of attacker access (7-day horizon)")
    b.set_title("A stolen refresh token, 200 simulated thefts")
    b.legend(fontsize=8)
    b.grid(True, axis="y", alpha=0.3)
    save(fig, "token_tradeoffs.png")


def fig_zanzibar_fanout():
    depths = [1, 2, 3, 4, 5, 6]
    rows = [zz.fanout_experiment(d) for d in depths]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.6))
    a.semilogy(depths, [r["no cache outsider"] for r in rows], "o-", color="tab:red",
               label="no cache, user NOT in the tree (explores everything)")
    a.semilogy(depths, [r["no cache member"] for r in rows], "s--", color="tab:orange",
               label="no cache, user in the deepest group")
    a.semilogy(depths, [r["cache member"] for r in rows], "^-", color="tab:blue",
               label="cache, mean over 50 docs (first one cold)")
    a.semilogy(depths, [r["cache warm"] for r in rows], "v:", color="tab:cyan",
               label="cache, warm checks")
    a.semilogy(depths, [r["leopard"] for r in rows], "D-", color="tab:green",
               label="Leopard index for group#member")
    a.set_xlabel("group nesting depth (fan-out 3 per level)")
    a.set_ylabel("dispatches per Check")
    a.set_title("Check work vs nesting: 3^depth groups to search")
    a.legend(fontsize=8)
    a.grid(True, which="major", alpha=0.3)
    hop_ms = 1.0
    chain = [r["no cache depth"] + 1 for r in rows]
    b.plot(depths, [c * hop_ms for c in chain], "o-", color="tab:red",
           label="no index: longest dispatch chain x 1 ms/hop")
    b.plot(depths, [2 * hop_ms] * len(depths), "D-", color="tab:green",
           label="Leopard: doc hop + one index lookup")
    b.set_xlabel("group nesting depth")
    b.set_ylabel("critical-path latency (ms, parallel fan-out)")
    b.set_title("Latency grows with depth even when fan-out runs in parallel")
    b.legend(fontsize=8)
    b.grid(True, alpha=0.3)
    save(fig, "zanzibar_fanout.png")


def fig_new_enemy():
    lags = [5, 10, 20, 50, 100, 200, 500, 1000, 2000]
    stale = [zz.new_enemy_simulation(2000, l, False, seed=3) for l in lags]
    safe = [zz.new_enemy_simulation(2000, l, True, seed=3) for l in lags]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.5))
    a.semilogx(lags, [100 * r["violation_rate"] for r in stale], "o-", color="tab:red",
               label="no zookie: check at the replica's snapshot")
    a.semilogx(lags, [100 * r["violation_rate"] for r in safe], "s-", color="tab:green",
               label="zookie: snapshot >= content's version")
    a.set_xlabel("mean replica lag (ms, exponential)")
    a.set_ylabel("% of reads where the removed user sees new content")
    a.set_title("New-enemy violations (read 0-200 ms after the ACL change)")
    a.legend(fontsize=8)
    a.grid(True, which="major", alpha=0.3)
    b.semilogx(lags, [100 * r["waited_rate"] for r in safe], "o-", color="tab:blue",
               label="% of checks that had to wait / forward")
    b.set_xlabel("mean replica lag (ms)")
    b.set_ylabel("% of checks waiting", color="tab:blue")
    b2 = b.twinx()
    b2.semilogx(lags, [r["mean_extra_ms"] for r in safe], "s--", color="tab:purple",
                label="mean extra latency per check (ms)")
    b2.set_ylabel("mean extra latency (ms)", color="tab:purple")
    b.set_title("The price of zookies: only fresh-content reads wait")
    h1, l1 = b.get_legend_handles_labels()
    h2, l2 = b2.get_legend_handles_labels()
    b.legend(h1 + h2, l1 + l2, fontsize=8, loc="upper left")
    b.grid(True, which="major", alpha=0.3)
    save(fig, "new_enemy.png")


def fig_envelope_rotation():
    sizes_gb = np.logspace(0, 6, 25)                   # 1 GB .. 1 PB
    obj = 1 << 20                                      # 1 MiB objects
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.6))
    series = {"re-encrypt all data": [], "re-wrap object DEKs": [], "re-wrap tenant keys": []}
    for gb in sizes_gb:
        n = int(gb * 1e9 / obj)
        for k, v in env.rotation_cost(n, obj, 1_000).items():
            series[k].append(v)
    colors = {"re-encrypt all data": "tab:red", "re-wrap object DEKs": "tab:orange",
              "re-wrap tenant keys": "tab:green"}
    for k, v in series.items():
        a.loglog(sizes_gb, v, label=k, color=colors[k])
    kms = env.KMS(env.seeded_bytes(1))
    store = env.EnvelopeStore(kms, env.seeded_bytes(2))
    for i in range(200):
        store.put(f"o{i}", f"t{i % 4}", bytes(4096))
    measured_root = store.rotate_root()
    measured_tenant = sum(store.rotate_tenant_key(f"t{t}") for t in range(4))
    measured_reenc = store.reencrypt_all()
    gb_small = 200 * 4096 / 1e9
    a.scatter([gb_small] * 3, [measured_reenc, measured_tenant, measured_root],
              color=["tab:red", "tab:orange", "tab:green"], marker="*", s=120, zorder=5,
              label="measured: EnvelopeStore, 200 x 4 KiB, 4 tenants")
    a.set_xlim(gb_small / 3, 2e6)
    a.set_xlabel("data under the key (GB), 1 MiB objects, 1,000 tenants")
    a.set_ylabel("bytes read + written by one rotation")
    a.set_title("Rotation cost: re-wrap keys, not data")
    a.legend(fontsize=8)
    a.grid(True, which="major", alpha=0.3)

    data_b = 100e12                                   # 100 TB in 1 MiB objects
    n_obj = data_b / obj
    options = [("re-encrypt all data\n(1 GB/s)", data_b / 1e9),
               ("re-wrap every DEK\nin the KMS\n(2 calls each,\n1,000 calls/s)", 2 * n_obj / 1e3),
               ("re-wrap DEKs locally\nunder tenant keys\n(1e6 wraps/s)", n_obj / 1e6),
               ("re-wrap 1,000\ntenant keys in KMS", 2 * 1_000 / 1e3)]
    secs = [s for _, s in options]
    colors_b = ["tab:red", "tab:orange", "tab:olive", "tab:green"]
    b.bar(range(4), secs, color=colors_b)
    for i, s in enumerate(secs):
        txt = f"{s / 3600:.0f} h" if s >= 3600 else f"{s / 60:.1f} min" if s >= 60 else f"{s:.0f} s"
        b.text(i, s * 1.3, txt, ha="center", fontsize=9)
    b.set_yscale("log")
    b.set_ylim(0.5, 1e7)
    b.set_xticks(range(4))
    b.set_xticklabels([l for l, _ in options], fontsize=8)
    b.set_ylabel("wall-clock seconds (log)")
    b.set_title("Rotating the key over 100 TB (1 MiB objects): model")
    b.grid(True, axis="y", alpha=0.3)
    save(fig, "envelope_rotation.png")


def fig_credential_stuffing():
    labels = [l for l, _ in abuse.LAYERS]
    res = {ips: [abuse.credential_stuffing(d, ips) for _, d in abuse.LAYERS]
           for ips in (100, 20_000)}
    fig, (a, b) = plt.subplots(1, 2, figsize=(13, 4.8))
    x = np.arange(len(labels))
    for off, ips, color in ((-0.2, 100, "tab:blue"), (0.2, 20_000, "tab:red")):
        vals = [max(r.get("compromised", 0), 0.5) for r in res[ips]]
        a.bar(x + off, vals, 0.4, color=color, label=f"botnet of {ips:,} IPs")
        for xi, v in zip(x + off, vals):
            a.text(xi, v * 1.15, f"{int(v)}", ha="center", fontsize=8)
    a.set_yscale("log")
    a.set_ylim(0.5, 3000)
    a.set_xticks(x)
    a.set_xticklabels(labels, rotation=20, ha="right", fontsize=8)
    a.set_ylabel("accounts compromised (log)")
    a.set_title("60,000 leaked pairs vs 50,000 accounts: layers are cumulative")
    a.legend(fontsize=8)
    a.grid(True, axis="y", alpha=0.3)
    for off, ips, color in ((-0.2, 100, "tab:blue"), (0.2, 20_000, "tab:red")):
        a_hash = [r.get("hash_computations", 0) for r in res[ips]]
        b.bar(x + off, a_hash, 0.4, color=color, alpha=0.8,
              label=f"attacker attempts reaching the hash, {ips:,} IPs")
    b2 = b.twinx()
    b2.plot(x, [r["legit_challenged"] for r in res[20_000]], "ko-",
            label="legit users challenged (20,000-IP run)")
    b2.set_ylabel("legit users challenged")
    b2.set_ylim(0, 2500)
    b.set_ylim(0, 100_000)
    b.set_xticks(x)
    b.set_xticklabels(labels, rotation=20, ha="right", fontsize=8)
    b.set_ylabel("password-hash computations spent on the attacker")
    b.set_title("Server cost and user friction")
    h1, l1 = b.get_legend_handles_labels()
    h2, l2 = b2.get_legend_handles_labels()
    b.legend(h1 + h2, l1 + l2, fontsize=8, loc="upper left")
    b.grid(True, axis="y", alpha=0.3)
    save(fig, "credential_stuffing.png")


def fig_merkle_proofs():
    log = al.MerkleLog()
    sizes = [2 ** k + j for k in range(1, 17) for j in (0, 2 ** k // 3)]
    sizes = sorted(set(sizes))
    nmax = max(sizes)
    for i in range(nmax):
        log.append(i.to_bytes(4, "big"))
    rng = random.Random(1)
    inc_max, con_max = [], []
    for n in sizes:
        ms = [rng.randrange(n) for _ in range(30)]
        inc_max.append(max(len(log.inclusion_proof(m, n)) for m in ms))
        con_max.append(max(len(log.consistency_proof(max(1, m), n)) for m in ms))
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.5))
    a.semilogx(sizes, inc_max, "o-", color="tab:blue", label="inclusion proof (max of 30)")
    a.semilogx(sizes, con_max, "s-", color="tab:green", label="consistency proof (max of 30)")
    a.semilogx(sizes, [math.ceil(math.log2(n)) for n in sizes], "k:", label="ceil(log2 n)")
    a.set_xlabel("entries in the log (n)")
    a.set_ylabel("hashes in the proof (x 32 bytes)")
    a.set_title("Merkle proofs grow with log2(n)")
    a.legend(fontsize=8)
    a.grid(True, which="major", alpha=0.3)
    big = np.logspace(1, 10, 30)
    b.loglog(big, 32 * big, color="tab:red", label="hash chain: re-hash everything (n x 32 B)")
    b.loglog(big, 32 * np.ceil(np.log2(big)), color="tab:blue",
             label="Merkle inclusion proof (~log2 n x 32 B)")
    b.scatter(sizes, [32 * v for v in inc_max], s=10, color="tab:blue",
              label="measured (this module)")
    b.set_xlabel("entries in the log (n)")
    b.set_ylabel("bytes a verifier must fetch")
    b.set_title("Auditing one entry: chain vs tree")
    b.legend(fontsize=8)
    b.grid(True, which="major", alpha=0.3)
    save(fig, "merkle_proofs.png")


def fig_security_plane():
    outages = [0.25, 0.5, 1, 2, 4, 8, 16, 24, 36, 48]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.8))
    for name, ttl, stale, color in (("no cache (fetch JWKS per request)", 0, 0, "tab:red"),
                                    ("cache TTL 1 h", 3600, 0, "tab:orange"),
                                    ("TTL 1 h + stale-if-error 24 h", 3600, 86400, "tab:green")):
        rej = []
        for d in outages:
            r = dg.verifier_outage(ttl, stale, False, d * 3600, horizon=(d + 3) * 3600, rate=0.2)
            rej.append(100 * r["rejected_legit"] / max(1, r["legit_in_outage"]))
        a.plot(outages, rej, "o-", color=color, label=f"fail closed, {name}")
    a.axvline(24.5, color="tab:green", ls=":", lw=1)
    a.annotate("TTL + stale window\nruns out here", (24.5, 20), textcoords="offset points",
               xytext=(-110, 0), fontsize=8, color="tab:green")
    a.set_xscale("log")
    a.set_xlabel("IdP / JWKS outage duration (hours, log)")
    a.set_ylabel("legitimate requests rejected during the outage (%)")
    a.set_title("Token verification while the IdP is down\n(failing OPEN rejects nothing "
                "and accepts every forgery)")
    a.legend(fontsize=8, loc="center left")
    a.grid(True, which="both", alpha=0.3)

    grid = np.logspace(-1, 3.7, 120)
    for life, label, color in ((1.0, "1 h (SPIRE default X.509-SVID)", "tab:red"),
                               (24.0, "24 h (Istio default workload cert)", "tab:orange"),
                               (2160.0, "90 days (public web PKI)", "tab:blue")):
        b.plot(grid, [100 * dg.cert_expiry_formula(d, life, 0.5) for d in grid], color=color,
               label=f"lifetime {label}")
        pts = [life * f for f in (0.4, 0.6, 0.75, 0.9, 1.1)]
        b.plot(pts, [100 * dg.cert_expiry_fraction(d, life, 0.5, fleet=5000) for d in pts], "o",
               color=color, mfc="none")
    b.set_xscale("log")
    b.set_xlabel("CA outage duration (hours, log)")
    b.set_ylabel("fleet with an expired certificate (%)")
    b.set_title("Renew at 50% of lifetime: you survive a CA outage\nof half a lifetime "
                "(lines: formula, circles: simulated fleet)")
    b.legend(fontsize=8, loc="upper left")
    b.grid(True, which="both", alpha=0.3)
    save(fig, "security_plane.png")


def main():
    for f in (fig_password_cost, fig_token_tradeoffs, fig_zanzibar_fanout, fig_new_enemy,
              fig_envelope_rotation, fig_credential_stuffing, fig_merkle_proofs,
              fig_security_plane):
        f()


if __name__ == "__main__":
    main()
