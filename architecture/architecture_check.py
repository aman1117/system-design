"""
Correctness checks for everything in architecture/: every mechanism is compared with a
brute-force reference, a closed-form formula or an invariant, over seeded random trials,
and each section has a negative control (a deliberately broken variant that must FAIL).

  1. Event sourcing: rebuilt projection == live projection; snapshot + tail == full replay;
     measured replay cost == closed form; stale appends rejected; optimistic concurrency
     prevents overdrafts (and its absence causes them); upcasting; crypto-shredding
  2. Sagas: all-or-nothing + money conserved under lost requests/responses and crashes;
     resume after a crash at EVERY log position; tombstones; negative controls without
     idempotency keys and without a durable log
  3. Online migration: naive dual write diverges (negative control); CDC + versioned
     backfill + verify ends identical, also with 5% apply failures; reverse CDC keeps the
     old store usable for rollback; shadow reads detect divergence
  4. Cells: router invariants; blast radius closed form == Monte Carlo; shuffle-sharding
     overlap by exhaustive enumeration == 1 / C(n, k)
  5. Composition: call-tree availability closed form == brute force over all states;
     fan-out tail 1 - (1 - p)^k == simulation
  6. Multi-region: failover loss == rate x lag; LWW conflicts == 2 lam^2 d
  7. Feature flags: bucketing passes a chi-square test; staged rollout is monotone;
     per-flag salts make cohorts independent; targeting precedence and the kill switch;
     validation; last-known-good survives a bad push and an outage; poll delay == P/2.
     Negative controls: a weak hash, re-rolling per stage, no salt, a naive client

Run:
    python architecture/architecture_check.py
"""
from __future__ import annotations

import json
import math
import random
import time

from cells import (GLOBAL, WAVES, CellRouter, blast_for, brute_force_overlap, expected_blast,
                   p_any_overlap, p_full_overlap, shuffle_shard_sim, simulate_rollouts)
from event_sourcing import (BalanceProjection, ConcurrencyError, Event, EventStore, KeyVault,
                            OwnerDirectory, Repository, concurrent_withdrawals, execute,
                            measured_replay_cost, random_workload, replay_cost)
from feature_flags import (MAX_FLAGS, Flag, FlagClient, NaiveClient, Rule, bucket,
                           bucket_counts, chi2_critical, chi_square, cohort_overlap, evaluate,
                           propagation_delays, removed_between_stages, rollout_cohorts,
                           run_fleet, sum_of_chars_bucket, unsalted_bucket, validate)
from migration import Config, run_cdc, run_naive
from regions import failover_loss, lww_expected, lww_sim
from saga import (CrashInjector, InventoryService, check_invariants, make_world, run_one,
                  simulate)
from service_graph import (Node, brute_force_availability, example_tree, fanout_slow_fraction,
                           tree_availability)

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


# ---------------------------------------------------------------- 1. event sourcing

def check_event_sourcing():
    print("\n1. Event sourcing and CQRS (event_sourcing.py)")
    same, n_events = True, 0
    for seed in range(3):
        live = BalanceProjection()
        store, _ = random_workload(seed, n_commands=1500, legacy_fraction=0.2, live=live)
        rebuilt = BalanceProjection()
        rebuilt.catch_up(store)
        same &= rebuilt.state() == live.state()
        n_events += len(store.log)
    report("projection rebuilt from the log == live projection", same,
           f"3 seeds, {n_events:,} events, 20% legacy v1 events")

    ok, loads = True, 0
    for every in (1, 7, 50):
        store, repo = random_workload(11, n_commands=1500, snapshot_every=every)
        for acct in store.streams:
            fast, full = repo.load(acct), repo.load_full(acct)
            ok &= fast.snapshot() == full.snapshot()
            loads += 1
    report("snapshot + tail replay == full replay", ok,
           f"snapshot every 1/7/50 events, {loads} aggregate loads")

    pairs = [(every, measured_replay_cost(400, every), replay_cost(400, every)[0])
             for every in (0, 10, 64)]
    report("measured replay cost == closed form", all(abs(m - f) < 1e-9 for _, m, f in pairs),
           ", ".join(f"every {e}: {m:.1f} events/load" for e, m, _ in pairs))

    store = EventStore()
    store.append("s", [("Opened", {"owner": "x"}), ("Deposited", {"amount_cents": 5})], 0)
    try:
        store.append("s", [("Deposited", {"amount_cents": 5})], expected_version=1)
        rejected = False
    except ConcurrencyError:
        rejected = True
    report("append with a stale expected_version is rejected, store unchanged",
           rejected and store.version("s") == 2 and len(store.log) == 2, "expected v1, store v2")

    contiguous = all([store_ev.version for store_ev in st.read_stream(a)] ==
                     list(range(1, st.version(a) + 1))
                     for st in [random_workload(4, n_commands=800)[0]] for a in st.streams)
    report("per-stream versions are contiguous 1..n in the global log", contiguous)

    good = concurrent_withdrawals(3, check_version=True)
    bad = concurrent_withdrawals(3, check_version=False)
    report("optimistic concurrency: 300 racing withdrawals, no overdraft",
           good["overdrafts"] == 0 and good["conflicts"] == 300,
           f"{good['conflicts']} conflicts detected, {good['rejected']} re-decided as rejected")
    report("negative control: without the version check, lost updates overdraw",
           bad["overdrafts"] > 0, f"{bad['overdrafts']}/300 accounts overdrawn")

    store, _ = random_workload(8, n_commands=1000)
    legacy = EventStore()
    for ev in store.log:
        if ev.type in ("Deposited", "Withdrawn"):
            c = ev.data["amount_cents"]
            legacy.append(ev.stream, [(ev.type, {"amount": f"{c // 100}.{c % 100:02d}"})],
                          None, schema=1)
        else:
            legacy.append(ev.stream, [(ev.type, ev.data)], None)
    p_new, p_old = BalanceProjection(), BalanceProjection()
    p_new.catch_up(store)
    p_old.catch_up(legacy)
    repo_old, repo_new = Repository(legacy), Repository(store)
    agg_same = all(repo_old.load(a).balance_cents == repo_new.load(a).balance_cents
                   for a in store.streams)
    report("upcasting: v1 (dollar strings) log replays to the same state as v2 (cents)",
           p_new.state() == p_old.state() and agg_same,
           f"{sum(1 for e in legacy.log if e.schema == 1)} v1 events")

    vault = KeyVault(1)
    store = EventStore()
    owners = OwnerDirectory(vault)
    proj = BalanceProjection()
    store.subscribers += [owners.handle, proj.handle]
    repo = Repository(store)
    names = {f"acct-{i}": f"Person Number {i}" for i in range(5)}
    for a, name in names.items():
        execute(repo, a, lambda acc, n=name, a=a: acc.open(vault.encrypt(a, n)))
        execute(repo, a, lambda acc: acc.deposit(1_000))
    before = proj.state()
    vault.forget("acct-2")
    leaked = any("Person Number" in str(ev.data) for ev in store.log)
    rebuilt = BalanceProjection()
    rebuilt.catch_up(store)
    report("crypto-shredding: forgotten owner unreadable, others and balances intact",
           not leaked and owners.owner("acct-2") == "<erased>"
           and owners.owner("acct-3") == "Person Number 3" and rebuilt.state() == before,
           "no plaintext in the log; 1 of 5 subjects erased")


# ---------------------------------------------------------------- 2. sagas

def single_saga_world(balance: int, crash_at: set):
    world = make_world(0, p_req=0.0, p_resp=0.0, p_crash=0.0)
    world.initial_money += balance - world.payment.balances["cust-0"]
    world.payment.balances["cust-0"] = balance
    world.crash = CrashInjector(random.Random(0), 0.0, at=crash_at)
    return world


def check_sagas():
    print("\n2. Orchestrated sagas (saga.py)")
    tot = {"committed": 0, "compensated": 0, "abandoned": 0}
    crashes = violations = calls = 0
    for seed in range(5):
        r = simulate(seed, n_sagas=200, p_req=0.1, p_resp=0.1, p_crash=0.03)
        for k in tot:
            tot[k] += r["counts"][k]
        crashes += r["crashes"]
        violations += len(r["violations"])
        calls += r["calls"]
    report("all-or-nothing + money conserved under faults and crashes",
           violations == 0 and tot["abandoned"] == 0,
           f"1,000 sagas: {tot['committed']} committed, {tot['compensated']} compensated, "
           f"{crashes} crashes recovered, 10%+10% lost req/resp, {calls:,} calls")

    params = {"flight": "FL0", "hotel": "HT0", "account": "cust-0", "amount": 400}
    ok, positions = True, 0
    for balance, expected in ((10_000, "committed"), (100, "compensated")):
        base = single_saga_world(balance, set())
        outcome, _ = run_one(base, "trip", params)
        n_records = len(base.log.records)
        ok &= outcome == expected
        for k in range(1, n_records + 1):
            world = single_saga_world(balance, {k})
            outcome, c = run_one(world, "trip", params)
            ok &= outcome == expected and c == 1 and not check_invariants(world, {"trip": outcome})
            positions += 1
    report("crash after EVERY log record, resume from the log: same outcome, invariants hold",
           ok, f"{positions} crash positions over a committing and a compensating saga")

    inv = InventoryService("hotel", {"HT0": 1})
    inv.op_cancel("late-key")
    try:
        inv.handle("reserve", "late-key", {"item": "HT0"})
        refused = False
    except Exception:
        refused = True
    report("tombstone: a reserve arriving after its cancel is refused, no seat leaked",
           refused and inv.available["HT0"] == 1)

    bad = simulate(1, n_sagas=200, p_req=0.1, p_resp=0.1, p_crash=0.0, idempotent=False)
    report("negative control: without idempotency keys retries double-book/charge",
           len(bad["violations"]) > 0, f"{len(bad['violations'])} violations, e.g. "
           f"{bad['violations'][0] if bad['violations'] else '-'}")
    lost = simulate(1, n_sagas=200, p_req=0.0, p_resp=0.0, p_crash=0.03, durable=False)
    report("negative control: without a durable log crashed sagas leak holds",
           len(lost["violations"]) > 0,
           f"{lost['counts']['abandoned']} abandoned, {len(lost['violations'])} violations")


# ---------------------------------------------------------------- 3. migration

def check_migration():
    print("\n3. Online migration (migration.py)")
    cfg = Config()
    naive = [run_naive(cfg, s) for s in range(3)]
    cdc = [run_cdc(cfg, s) for s in range(3)]
    report("negative control: naive dual write + blind backfill ends inconsistent",
           all(r.final_divergence > 0 for r in naive),
           "final divergent keys " + "/".join(str(r.final_divergence) for r in naive)
           + f", stale overwrites {sum(r.stale_overwrites for r in naive)}")
    report("CDC + versioned backfill + verify ends identical",
           all(r.final_divergence == 0 for r in cdc),
           f"3 seeds, {cfg.keys:,} keys, {sum(r.cdc_retries for r in cdc)} apply retries")
    flaky = Config(p_fail=0.05)
    r = run_cdc(flaky, 9)
    report("CDC with 5% apply failures: failures add lag, not divergence",
           r.final_divergence == 0 and r.timeline[cfg.cutover - 1] == 0,
           f"{r.cdc_retries} retries, max lag {r.max_lag} changes")
    report("after cutover, reverse CDC keeps the old store identical (rollback possible)",
           all(t == 0 for res in cdc for t in res.timeline[cfg.cutover:]),
           f"ticks {cfg.cutover}-{cfg.ticks - 1}")
    report("shadow reads: naive divergence unexplained, CDC mismatches all explained by lag",
           all(r.shadow_mismatches > 0 for r in naive) and
           all(r.shadow_mismatches == 0 and r.shadow_lagging > 0 for r in cdc),
           f"unexplained naive {sum(r.shadow_mismatches for r in naive)}/"
           f"{sum(r.shadow_reads for r in naive)}, CDC {sum(r.shadow_mismatches for r in cdc)}; "
           f"CDC lag-explained {sum(r.shadow_lagging for r in cdc)}")


# ---------------------------------------------------------------- 4. cells

def check_cells():
    print("\n4. Cells, rollouts and shuffle sharding (cells.py)")
    rng = random.Random(5)
    router = CellRouter([f"c{i}" for i in range(10)], capacity=80)
    weights = {f"t{i}": (8 if rng.random() < 0.05 else 1) for i in range(450)}
    for t, w in weights.items():
        router.place(t, w)
    router.move("t7", "c0" if router.route("t7") != "c0" else "c1")
    loads_ok = all(router.load[c] == sum(weights[t] for t in router.tenants_in(c))
                   and router.load[c] <= 80 for c in router.cells)
    report("router: every tenant in exactly one cell, capacity respected after a move",
           loads_ok and len(router.table) == 450,
           f"loads {min(router.load.values())}-{max(router.load.values())} of 80")

    aff, tm = blast_for(WAVES, 100.0, 15.0)
    report("blast radius for one incident (detected at 100 min) == hand count",
           abs(aff - 3 / 20) < 1e-12 and abs(tm - (1 / 20 * 115 + 2 / 20 * 55)) < 1e-12,
           f"waves 1 and 2 exposed: {aff:.0%} of tenants, {tm:.2f} x N tenant-minutes")
    worst = 0.0
    for plan in (GLOBAL, WAVES):
        e = expected_blast(plan, 30, 15)
        s = simulate_rollouts(plan, 30, 15, 40000, 7)
        worst = max(worst, abs(s[0] - e[0]) / e[0], abs(s[1] - e[1]) / e[1])
    e_w, e_g = expected_blast(WAVES, 30, 15), expected_blast(GLOBAL, 30, 15)
    report("expected blast radius closed form == Monte Carlo", worst < 0.02,
           f"max relative error {worst:.2%}; waves {e_w[0]:.1%} vs global {e_g[0]:.0%} "
           f"of tenants")

    exact = all(brute_force_overlap(n, k) == (p_full_overlap(n, k), p_any_overlap(n, k))
                for n, k in ((8, 2), (10, 3), (12, 4)))
    report("shuffle sharding: exhaustive enumeration == 1/C(n,k) and 1 - C(n-k,k)/C(n,k)",
           exact, f"(8,2): P(full) = {p_full_overlap(8, 2)}, P(any) = {p_any_overlap(8, 2)}")
    full, some = shuffle_shard_sim(100, 5, 20000, 3)
    expected = float(p_any_overlap(100, 5)) * 19999
    report("shuffle sharding n=100, k=5: degraded tenants match, none fully down",
           full == 0 and abs(some - expected) / expected < 0.05,
           f"{some} degraded vs {expected:.0f} expected, {full} fully down")


# ---------------------------------------------------------------- 5. composition

def random_tree(rng: random.Random, n: int) -> Node:
    nodes = [Node(f"s{i}", rng.choice([0.9, 0.99, 0.995, 0.999])) for i in range(n)]
    for i in range(1, n):
        parent = nodes[rng.randrange(i)]
        (parent.required if rng.random() < 0.6 else parent.optional).append(nodes[i])
    return nodes[0]


def check_composition():
    print("\n5. Availability and tail composition (service_graph.py)")
    rng = random.Random(2)
    trees = [example_tree()] + [random_tree(rng, 9) for _ in range(5)]
    err = max(abs(tree_availability(t) - brute_force_availability(t)) for t in trees)
    report("call-tree availability: closed form == brute force over all up/down states",
           err < 1e-12, f"6 trees, up to 2^10 states each, max error {err:.1e}; checkout tree "
           f"{tree_availability(trees[0]):.4%}")
    worst = 0.0
    for k in (1, 10, 50, 100):
        worst = max(worst, abs(fanout_slow_fraction(k, 0.01, 20000, k) - (1 - 0.99 ** k)))
    report("fan-out: P(any of k leaves slow) == 1 - (1 - p)^k", worst < 0.015,
           f"k = 1..100, p = 1%, max abs error {worst:.4f}")


# ---------------------------------------------------------------- 6. regions

def check_regions():
    print("\n6. Multi-region replication (regions.py)")
    mean, _ = failover_loss(200, 0.5, 300, 4)
    report("active-passive failover loses rate x mean lag writes", abs(mean - 100) / 100 < 0.03,
           f"200 writes/s, lag 0.5 s: {mean:.1f} lost vs 100 expected")
    worst = 0.0
    details = []
    for d in (0.05, 0.2, 1.0):
        pairs, lost = lww_sim(0.5, 0.5, d, 36000, 5)
        ep, el = lww_expected(0.5, 0.5, d, 36000)
        worst = max(worst, abs(pairs - ep) / ep, abs(lost - el) / el)
        details.append(f"{d * 1000:.0f} ms: {pairs}/{ep:.0f}")
    report("active-active LWW: concurrent pairs == 2 lam^2 d T, lost writes formula",
           worst < 0.05, f"pairs measured/formula {', '.join(details)}; max error {worst:.1%}")


def check_flags():
    print("\n7. Feature flags and dynamic config (feature_flags.py)")
    crit = chi2_critical(99)
    good = chi_square(bucket_counts(bucket, 100_000))
    report("bucketing is uniform: chi-square over 100 bins below the p = 0.001 critical value",
           good < crit, f"100,000 users: chi-square {good:.1f} vs {crit:.1f} (df 99)")
    bad = chi_square(bucket_counts(sum_of_chars_bucket, 100_000))
    report("negative control: a sum-of-characters hash fails the same chi-square test",
           bad > crit, f"chi-square {bad:,.0f}")

    stages, n = [1, 5, 20, 50, 100], 20_000
    fixed = rollout_cohorts(stages, n, reroll=False)
    sizes_ok = all(abs(len(c) - p / 100 * n) <= 4 * math.sqrt(n * p / 100 * (1 - p / 100)) + 1
                   for c, p in zip(fixed, stages))
    removed = removed_between_stages(fixed)
    report("staged rollout is monotone: raising the percentage never removes a user",
           sum(removed) == 0 and sizes_ok and all(a <= b for a, b in zip(fixed, fixed[1:])),
           "1/5/20/50/100%: cohorts " + "/".join(f"{len(c):,}" for c in fixed)
           + f" of {n:,}, removed {removed}")
    rerolled = removed_between_stages(rollout_cohorts(stages, n, reroll=True))
    report("negative control: re-hashing at each stage removes users who had the feature",
           sum(rerolled) > 0, f"removed at each raise {rerolled}")

    n = 50_000
    cond, phi = cohort_overlap(0.10, 0.10, n, bucket)
    se = math.sqrt(0.1 * 0.9 / (0.1 * n))
    report("per-flag salts: two 10% flags are independent, P(B|A) = 10%, phi ~ 0",
           abs(cond - 0.10) < 4 * se and abs(phi) < 4 / math.sqrt(n),
           f"P(B|A) {cond:.2%}, phi {phi:+.4f}, {n:,} users")
    cond_u, phi_u = cohort_overlap(0.10, 0.20, n, unsalted_bucket)
    report("negative control: without a salt every user in A is also in B",
           cond_u == 1.0 and phi_u > 0.5, f"A 10%, B 20%: P(B|A) {cond_u:.0%}, phi {phi_u:.3f}")

    rng = random.Random(3)
    rules = [Rule("user_id", "in", ("u1", "u2", "u3"), False),
             Rule("employee", "in", (True,), True),
             Rule("country", "in", ("NZ",), True)]
    flag = Flag("checkout", "nc-7f3a", 20, rules)
    plain = Flag("checkout", "nc-7f3a", 20)
    full = Flag("checkout", "nc-7f3a", 100, rules)
    killed = Flag("checkout", "nc-7f3a", 100, rules, killed=True)
    ok, matched, others = True, 0, 0
    for _ in range(20_000):
        ctx = {"user_id": f"u{rng.randrange(5_000)}", "employee": rng.random() < 0.05,
               "country": rng.choice(["NZ", "US", "DE", "IN"])}
        on = evaluate(flag, ctx)[0]
        if ctx["user_id"] in ("u1", "u2", "u3"):
            ok &= not on and not evaluate(full, ctx)[0]
        elif ctx["employee"] or ctx["country"] == "NZ":
            ok &= on
            matched += 1
        else:
            ok &= on == evaluate(plain, ctx)[0]
            others += 1
        ok &= not evaluate(killed, ctx)[0]
    report("targeting: deny list beats 100%, allow rules beat 0%, others keep their rollout "
           "bucket, kill switch beats everything", ok,
           f"20,000 contexts: {matched:,} matched a rule, {others:,} identical to a rule-less "
           f"flag")

    base = {"version": 9, "flags": {"a": {"salt": "s-a", "percent": 20},
                                    "b": {"salt": "s-b", "percent": 0, "killed": True}}}
    broken = []
    for mutate in (lambda f: f["a"].update(percent=250), lambda f: f["a"].update(percent=None),
                   lambda f: f["a"].pop("salt"), lambda f: f["b"].update(salt="s-a"),
                   lambda f: f["a"].update(rules=[{"attribute": "x", "op": "regex",
                                                   "values": ["."], "serve": True}]),
                   lambda f: f.update({f"f{i}": {"salt": f"s{i}", "percent": 1}
                                       for i in range(MAX_FLAGS)})):
        p = json.loads(json.dumps(base))
        mutate(p["flags"])
        broken.append(p)
    rejected = sum(1 for p in broken + ["{truncated", None] if validate(p))
    report("validation: every malformed payload is rejected, the good one accepted",
           rejected == len(broken) + 2 and not validate(base),
           f"{rejected}/{len(broken) + 2} rejected: percent 250, percent null, no salt, reused "
           f"salt, unknown operator, {MAX_FLAGS + 2} flags, non-JSON, null")

    lkg, naive = run_fleet(FlagClient), run_fleet(NaiveClient)
    report("last-known-good: through a bad push and a restart during an outage, 0 errors and "
           "only valid configs served", lkg["errors"] == 0 and lkg["invalid"] == 0
           and lkg["defaults"] == 0 and lkg["rejected"] > 0 and lkg["kill_latency"] <= 1,
           f"{lkg['requests']:,} requests, {lkg['rejected']} bad polls rejected, booted from "
           f"disk at minute 80, kill switch everywhere in {lkg['kill_latency']:.0f} min")
    report("negative control: a client without validation and LKG fails and reverts",
           naive["errors"] > 0 and naive["defaults"] > 0,
           f"{naive['errors']:,} errors during the bad push, {naive['defaults']:,} requests "
           f"on compiled-in defaults after the restart")

    p, n = 30.0, 10_000
    poll = propagation_delays(n, "poll", p, 2)
    expected = p / 2 + 0.05 * math.exp(0.5 ** 2 / 2)
    mean = sum(poll) / n
    backstop = propagation_delays(n, "push+poll", p, 2)
    report("poll propagation: mean delay == P/2 + fetch, and push + poll is bounded by P",
           abs(mean - expected) < 4 * p / math.sqrt(12 * n) and max(backstop) < p + 1,
           f"P = 30 s: mean {mean:.2f} s vs {expected:.2f} s; push+poll max {max(backstop):.1f}"
           f" s, push alone max {max(propagation_delays(n, 'push', p, 2)):.1f} s")


def main():
    t0 = time.time()
    check_event_sourcing()
    check_sagas()
    check_migration()
    check_cells()
    check_composition()
    check_regions()
    check_flags()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Architecture check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
