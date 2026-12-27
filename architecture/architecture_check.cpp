/// Correctness checks for everything in architecture/: every mechanism is compared with a
/// brute-force reference, a closed-form formula or an invariant, over seeded random trials, and each
/// section has a negative control (a deliberately broken variant that must FAIL).
///
///   1. Event sourcing: rebuilt projection == live projection; snapshot + tail == full replay;
///      measured replay cost == closed form; stale appends rejected; optimistic concurrency prevents
///      overdrafts (and its absence causes them); upcasting; crypto-shredding
///   2. Sagas: all-or-nothing + money conserved under lost requests/responses and crashes; resume
///      after a crash at EVERY log position; tombstones; negative controls without idempotency keys
///      and without a durable log
///   3. Online migration: naive dual write diverges (negative control); CDC + versioned backfill +
///      verify ends identical, also with 5% apply failures; reverse CDC keeps the old store usable
///      for rollback; shadow reads detect divergence
///   4. Cells: router invariants; blast radius closed form == Monte Carlo; shuffle-sharding overlap
///      by exhaustive enumeration == 1 / C(n, k)
///   5. Composition: call-tree availability closed form == brute force over all states; fan-out tail
///      1 - (1 - p)^k == simulation
///   6. Multi-region: failover loss == rate x lag; LWW conflicts == 2 lam^2 d
///   7. Feature flags: bucketing passes a chi-square test; staged rollout is monotone; per-flag salts
///      make cohorts independent; targeting precedence and the kill switch; validation;
///      last-known-good survives a bad push and an outage; poll delay == P/2. Negative controls: a
///      weak hash, re-rolling per stage, no salt, a naive client
///
///     ./run architecture/architecture_check
#include <numeric>

#include "architecture/cells.hpp"
#include "architecture/event_sourcing.hpp"
#include "architecture/feature_flags.hpp"
#include "architecture/migration.hpp"
#include "architecture/regions.hpp"
#include "architecture/saga.hpp"
#include "architecture/service_graph.hpp"
#include "common/check.hpp"
#include "common/text.hpp"

using namespace architecture;

/// Add up one field over many results: total_of(runs, &SagaStats::crashes).
template <class T, class F> auto total_of(const std::vector<T>& items, F T::* field) {
    F sum{};
    for (const T& x : items) sum += x.*field;
    return sum;
}

// ---------------------------------------------------------------- 1. event sourcing

/// The same log as `store`, with every money event rewritten in the legacy v1 schema.
EventStore as_legacy_log(const EventStore& store) {
    EventStore legacy;
    for (const Event& e : store.log) {
        if (e.type == "Opened") {
            legacy.append(e.stream, {{e.type, e.data}}, ANY_VERSION);
        } else {
            const i64 cents = e.data["amount_cents"].integer();
            legacy.append(e.stream, {{e.type, Json::object({{"amount", f("{}.{:02d}", cents / 100, cents % 100)}})}}, ANY_VERSION, 1);
        }
    }
    return legacy;
}

void check_event_sourcing(Checks& checks) {
    checks.section("1. Event sourcing and CQRS (event_sourcing.hpp)");
    bool same = true;
    std::size_t n_events = 0;
    for (int seed = 0; seed < 3; ++seed) {
        EventStore store;
        BalanceProjection live, rebuilt;
        store.subscribers.push_back([&](const Event& e) { live.handle(e); });
        random_workload(store, seed, {.commands = 1500, .legacy_fraction = 0.2});
        rebuilt.catch_up(store);
        same &= rebuilt.state == live.state;
        n_events += store.log.size();
    }
    checks.report("projection rebuilt from the log == live projection", same, f("3 seeds, {:,} events, 20% legacy v1 events", n_events));

    bool ok = true;
    int loads = 0;
    for (const int every : {1, 7, 50}) {
        EventStore store;
        Repository repo = random_workload(store, 11, {.commands = 1500, .snapshot_every = every});
        for (const auto& [id, versions] : store.streams) {
            ok &= repo.load(id).state == repo.load_full(id).state;
            ++loads;
        }
    }
    checks.report("snapshot + tail replay == full replay", ok, f("snapshot every 1/7/50 events, {} aggregate loads", loads));

    ok = true;
    std::vector<std::string> costs;
    for (const int every : {0, 10, 64}) {
        const double measured = measured_replay_cost(400, every);
        ok &= std::fabs(measured - replay_cost(400, every).events_per_load) < 1e-9;
        costs.push_back(f("every {}: {:.1f} events/load", every, measured));
    }
    checks.report("measured replay cost == closed form", ok, join(costs, ", "));

    EventStore store;
    const NewEvent deposit{"Deposited", Json::object({{"amount_cents", 5}})};
    store.append("s", {{"Opened", Json::object({{"owner", "x"}})}, deposit}, 0);
    bool rejected = false;
    try {
        store.append("s", {deposit}, 1);
    } catch (const ConcurrencyError&) {
        rejected = true;
    }
    checks.report("append with a stale expected_version is rejected, store unchanged", rejected && store.version("s") == 2 && store.log.size() == 2,
                  "expected v1, store v2");

    EventStore workload;
    random_workload(workload, 4, {.commands = 800});
    bool contiguous = true;
    for (const auto& [id, positions] : workload.streams) {
        const std::vector<Event> events = workload.read_stream(id);
        contiguous &= events.size() == positions.size();
        for (std::size_t i = 0; i < events.size(); ++i) contiguous &= events[i].version == static_cast<int>(i) + 1;
    }
    checks.report("per-stream versions are contiguous 1..n in the global log", contiguous);

    const RaceStats good = concurrent_withdrawals(3, true), bad = concurrent_withdrawals(3, false);
    checks.report("optimistic concurrency: 300 racing withdrawals, no overdraft", good.overdrafts == 0 && good.conflicts == 300,
                  f("{} conflicts detected, {} re-decided as rejected", good.conflicts, good.rejected));
    checks.report("negative control: without the version check, lost updates overdraw", bad.overdrafts > 0, f("{}/300 accounts overdrawn", bad.overdrafts));

    EventStore v2_store;
    random_workload(v2_store, 8, {.commands = 1000});
    EventStore v1_store = as_legacy_log(v2_store);
    BalanceProjection from_v2, from_v1;
    from_v2.catch_up(v2_store);
    from_v1.catch_up(v1_store);
    Repository v2_repo(v2_store), v1_repo(v1_store);
    bool same_accounts = true;
    for (const auto& [id, positions] : v2_store.streams) same_accounts &= v1_repo.load(id).state.balance_cents == v2_repo.load(id).state.balance_cents;
    checks.report("upcasting: v1 (dollar strings) log replays to the same state as v2 (cents)", from_v1.state == from_v2.state && same_accounts,
                  f("{} v1 events", std::count_if(v1_store.log.begin(), v1_store.log.end(), [](const Event& e) { return e.schema == 1; })));

    KeyVault vault(1);
    EventStore people;
    OwnerDirectory owners(vault);
    BalanceProjection balances, rebuilt;
    people.subscribers = {[&](const Event& e) { owners.handle(e); }, [&](const Event& e) { balances.handle(e); }};
    Repository repo(people);
    for (int i = 0; i < 5; ++i) {
        const std::string id = f("acct-{}", i);
        execute(repo, id, [&](BankAccount& a) { a.open(vault.encrypt(id, f("Person Number {}", i))); });
        execute(repo, id, [](BankAccount& a) { a.deposit(1'000); });
    }
    const BalanceProjection::State before = balances.state;
    vault.forget("acct-2");
    const bool leaked = std::any_of(people.log.begin(), people.log.end(), [](const Event& e) { return contains(e.data.dump(), "Person Number"); });
    rebuilt.catch_up(people);
    checks.report("crypto-shredding: forgotten owner unreadable, others and balances intact",
                  !leaked && owners.owner("acct-2") == "<erased>" && owners.owner("acct-3") == "Person Number 3" && rebuilt.state == before,
                  "no plaintext in the log; 1 of 5 subjects erased");
}

// ---------------------------------------------------------------- 2. sagas

/// A world without network faults, where the customer has `balance` dollars and the orchestrator dies
/// after the log records listed in `crash_at`.
World single_saga_world(int balance, const std::set<int>& crash_at) {
    World w = make_world(0, {.p_req = 0, .p_resp = 0, .p_crash = 0});
    w.initial_money += balance - w.payment.balances.at("cust-0");
    w.payment.balances["cust-0"] = balance;
    w.crash = CrashInjector(Random(0), 0, crash_at);
    return w;
}

void check_sagas(Checks& checks) {
    checks.section("2. Orchestrated sagas (saga.hpp)");
    std::vector<SagaStats> runs;
    std::size_t violations = 0;
    for (int seed = 0; seed < 5; ++seed) {
        runs.push_back(simulate(seed, {.sagas = 200, .p_req = 0.1, .p_resp = 0.1, .p_crash = 0.03}));
        violations += runs.back().violations.size();
    }
    checks.report("all-or-nothing + money conserved under faults and crashes", violations == 0 && total_of(runs, &SagaStats::abandoned) == 0,
                  f("1,000 sagas: {} committed, {} compensated, {} crashes recovered, 10%+10% lost req/resp, {:,} calls", total_of(runs, &SagaStats::committed),
                    total_of(runs, &SagaStats::compensated), total_of(runs, &SagaStats::crashes), total_of(runs, &SagaStats::calls)));

    const Trip trip{"FL0", "HT0", "cust-0", 400};
    bool ok = true;
    int positions = 0;
    struct Case {
        int balance;
        std::string expected;
    };
    for (const Case& c : {Case{10'000, "committed"}, Case{100, "compensated"}}) {
        World base = single_saga_world(c.balance, {});
        ok &= run_one(base, "trip", trip).outcome == c.expected;
        const int n_records = static_cast<int>(base.log.records.size());
        for (int k = 1; k <= n_records; ++k, ++positions) {
            World w = single_saga_world(c.balance, {k});
            const SagaRun run = run_one(w, "trip", trip);
            ok &= run.outcome == c.expected && run.crashes == 1 && check_invariants(w, {{"trip", run.outcome}}).empty();
        }
    }
    checks.report("crash after EVERY log record, resume from the log: same outcome, invariants hold", ok,
                  f("{} crash positions over a committing and a compensating saga", positions));

    InventoryService hotel("hotel", {{"HT0", 1}});
    hotel.cancel("late-key");
    bool refused = false;
    try {
        hotel.handle({.op = "reserve", .key = "late-key", .item = "HT0"});
    } catch (const BusinessError&) {
        refused = true;
    }
    checks.report("tombstone: a reserve arriving after its cancel is refused, no seat leaked", refused && hotel.available.at("HT0") == 1);

    const SagaStats no_keys = simulate(1, {.sagas = 200, .p_req = 0.1, .p_resp = 0.1, .p_crash = 0, .idempotent = false});
    checks.report("negative control: without idempotency keys retries double-book/charge", !no_keys.violations.empty(),
                  f("{} violations, e.g. {}", no_keys.violations.size(), no_keys.violations.empty() ? "-" : no_keys.violations[0]));
    const SagaStats no_log = simulate(1, {.sagas = 200, .p_req = 0, .p_resp = 0, .p_crash = 0.03, .durable = false});
    checks.report("negative control: without a durable log crashed sagas leak holds", !no_log.violations.empty(),
                  f("{} abandoned, {} violations", no_log.abandoned, no_log.violations.size()));
}

// ---------------------------------------------------------------- 3. migration

void check_migration(Checks& checks) {
    checks.section("3. Online migration (migration.hpp)");
    using Result = MigrationResult;
    const MigrationConfig cfg;
    std::vector<Result> naive, cdc;
    for (int seed = 0; seed < 3; ++seed) naive.push_back(run_naive(cfg, seed)), cdc.push_back(run_cdc(cfg, seed));
    const auto every = [](const std::vector<Result>& runs, auto holds) { return std::all_of(runs.begin(), runs.end(), holds); };

    std::vector<std::string> left;
    for (const Result& r : naive) left.push_back(std::to_string(r.final_divergence));
    checks.report("negative control: naive dual write + blind backfill ends inconsistent", every(naive, [](const Result& r) { return r.final_divergence > 0; }),
                  f("final divergent keys {}, stale overwrites {}", join(left, "/"), total_of(naive, &Result::stale_overwrites)));
    checks.report("CDC + versioned backfill + verify ends identical", every(cdc, [](const Result& r) { return r.final_divergence == 0; }),
                  f("3 seeds, {:,} keys, {} apply retries", cfg.keys, total_of(cdc, &Result::cdc_retries)));

    MigrationConfig flaky;
    flaky.p_fail = 0.05;
    const Result r = run_cdc(flaky, 9);
    checks.report("CDC with 5% apply failures: failures add lag, not divergence", r.final_divergence == 0 && r.timeline[cfg.cutover - 1] == 0,
                  f("{} retries, max lag {} changes", r.cdc_retries, r.max_lag));
    checks.report("after cutover, reverse CDC keeps the old store identical (rollback possible)",
                  every(cdc, [&](const Result& c) { return std::all_of(c.timeline.begin() + cfg.cutover, c.timeline.end(), [](int keys) { return keys == 0; }); }),
                  f("ticks {}-{}", cfg.cutover, cfg.ticks - 1));
    checks.report("shadow reads: naive divergence unexplained, CDC mismatches all explained by lag",
                  every(naive, [](const Result& n) { return n.shadow_mismatches > 0; }) &&
                      every(cdc, [](const Result& c) { return c.shadow_mismatches == 0 && c.shadow_lagging > 0; }),
                  f("unexplained naive {}/{}, CDC {}; CDC lag-explained {}", total_of(naive, &Result::shadow_mismatches), total_of(naive, &Result::shadow_reads),
                    total_of(cdc, &Result::shadow_mismatches), total_of(cdc, &Result::shadow_lagging)));
}

// ---------------------------------------------------------------- 4. cells

void check_cells(Checks& checks) {
    checks.section("4. Cells, rollouts and shuffle sharding (cells.hpp)");
    std::vector<std::string> names;
    for (int i = 0; i < 10; ++i) names.push_back(f("c{}", i));
    CellRouter router(names, 80);
    Random rng(5);
    std::map<std::string, int> weights;
    for (int i = 0; i < 450; ++i) {
        const std::string tenant = f("t{}", i);
        weights[tenant] = rng.random() < 0.05 ? 8 : 1;
        router.place(tenant, weights[tenant]);
    }
    router.move("t7", router.route("t7") != "c0" ? "c0" : "c1");
    bool ok = router.table.size() == 450;
    for (const std::string& c : router.cells) {
        int sum = 0;
        for (const std::string& tenant : router.tenants_in(c)) sum += weights[tenant];
        ok &= router.load.at(c) == sum && sum <= 80;
    }
    // Two cells with room for two tenants each: the fifth tenant is refused, the first one stays put.
    CellRouter tiny({"a", "b"}, 2);
    for (const char* tenant : {"w", "x", "y", "z"}) tiny.place(tenant);
    bool refused = false;
    try {
        tiny.place("one too many");
    } catch (const std::runtime_error&) {
        refused = true;
    }
    ok &= refused && tiny.place("w") == "a" && tiny.load.at("a") == 2 && tiny.load.at("b") == 2;
    const std::vector<int> loads = router.load.values();
    checks.report("router: every tenant in exactly one cell, capacity respected after a move", ok,
                  f("loads {}-{} of 80", *std::min_element(loads.begin(), loads.end()), *std::max_element(loads.begin(), loads.end())));

    const Blast one = blast_for(WAVES, 100, 15);
    checks.report("blast radius for one incident (detected at 100 min) == hand count",
                  std::fabs(one.affected - 3.0 / 20) < 1e-12 && std::fabs(one.minutes - (1.0 / 20 * 115 + 2.0 / 20 * 55)) < 1e-12,
                  f("waves 1 and 2 exposed: {:.0%} of tenants, {:.2f} x N tenant-minutes", one.affected, one.minutes));
    double worst = 0;
    for (const Plan& plan : {GLOBAL, WAVES}) {
        const Blast exact = expected_blast(plan, 30, 15), sim = simulate_rollouts(plan, 30, 15, 40'000, 7);
        worst = std::max({worst, std::fabs(sim.affected - exact.affected) / exact.affected, std::fabs(sim.minutes - exact.minutes) / exact.minutes});
    }
    checks.report("expected blast radius closed form == Monte Carlo", worst < 0.02,
                  f("max relative error {:.2%}; waves {:.1%} vs global {:.0%} of tenants", worst, expected_blast(WAVES, 30, 15).affected, expected_blast(GLOBAL, 30, 15).affected));

    ok = true;
    for (const auto& [n, k] : std::vector<std::pair<int, int>>{{8, 2}, {10, 3}, {12, 4}}) ok &= brute_force_overlap(n, k) == ShardOverlap{p_full_overlap(n, k), p_any_overlap(n, k)};
    checks.report("shuffle sharding: exhaustive enumeration == 1/C(n,k) and 1 - C(n-k,k)/C(n,k)", ok,
                  f("(8,2): P(full) = {}, P(any) = {}", p_full_overlap(8, 2).str(), p_any_overlap(8, 2).str()));
    const ShardHits hits = shuffle_shard_sim(100, 5, 20'000, 3);
    const double expected = p_any_overlap(100, 5).value() * 19'999;
    checks.report("shuffle sharding n=100, k=5: degraded tenants match, none fully down", hits.full == 0 && std::fabs(hits.any - expected) / expected < 0.05,
                  f("{} degraded vs {:.0f} expected, {} fully down", hits.any, expected, hits.full));
}

// ---------------------------------------------------------------- 5. composition

/// A random call tree of n services: each service i > 0 is called by an earlier one, and 60% of the
/// calls are required.
Node random_tree(Random& rng, int n) {
    std::vector<Node> nodes;
    for (int i = 0; i < n; ++i) nodes.push_back({f("s{}", i), rng.choice(std::vector<double>{0.9, 0.99, 0.995, 0.999}), {}, {}});
    struct Call {
        i64 parent;
        bool required;
    };
    std::vector<Call> calls(1);
    for (int i = 1; i < n; ++i) {
        const i64 parent = rng.randrange(i);
        calls.push_back({parent, rng.random() < 0.6});
    }
    // Every child has a larger number than its parent, so from the last one back each node is
    // complete by the time it is moved into its parent.
    for (std::size_t i = nodes.size(); i-- > 1;) {
        std::vector<Node>& children = calls[i].required ? nodes[calls[i].parent].required : nodes[calls[i].parent].optional;
        children.insert(children.begin(), std::move(nodes[i]));
    }
    return nodes[0];
}

void check_composition(Checks& checks) {
    checks.section("5. Availability and tail composition (service_graph.hpp)");
    Random rng(2);
    std::vector<Node> trees = {example_tree()};
    for (int i = 0; i < 5; ++i) trees.push_back(random_tree(rng, 9));
    double error = 0;
    for (const Node& t : trees) error = std::max(error, std::fabs(tree_availability(t) - brute_force_availability(t)));
    checks.report("call-tree availability: closed form == brute force over all up/down states", error < 1e-12,
                  f("6 trees, up to 2^10 states each, max error {:.1e}; checkout tree {:.4%}", error, tree_availability(trees[0])));
    double worst = 0;
    for (const int k : {1, 10, 50, 100}) worst = std::max(worst, std::fabs(fanout_slow_fraction(k, 0.01, 20'000, k) - (1 - std::pow(0.99, k))));
    checks.report("fan-out: P(any of k leaves slow) == 1 - (1 - p)^k", worst < 0.015, f("k = 1..100, p = 1%, max abs error {:.4f}", worst));
}

// ---------------------------------------------------------------- 6. regions

void check_regions(Checks& checks) {
    checks.section("6. Multi-region replication (regions.hpp)");
    const double mean = failover_loss(200, 0.5, 300, 4).mean;
    checks.report("active-passive failover loses rate x mean lag writes", std::fabs(mean - 100) / 100 < 0.03, f("200 writes/s, lag 0.5 s: {:.1f} lost vs 100 expected", mean));
    double worst = 0;
    std::vector<std::string> pairs;
    for (const double delay : {0.05, 0.2, 1.0}) {
        const Conflicts sim = lww_sim(0.5, 0.5, delay, 36'000, 5), exact = lww_expected(0.5, 0.5, delay, 36'000);
        worst = std::max({worst, std::fabs(sim.pairs - exact.pairs) / exact.pairs, std::fabs(sim.lost - exact.lost) / exact.lost});
        pairs.push_back(f("{:.0f} ms: {:.0f}/{:.0f}", delay * 1000, sim.pairs, exact.pairs));
    }
    checks.report("active-active LWW: concurrent pairs == 2 lam^2 d T, lost writes formula", worst < 0.05,
                  f("pairs measured/formula {}; max error {:.1%}", join(pairs, ", "), worst));
}

// ---------------------------------------------------------------- 7. feature flags

void check_bucketing(Checks& checks) {
    const double critical = chi2_critical(99), good = chi_square(bucket_counts(bucket, 100'000)), bad = chi_square(bucket_counts(sum_of_chars_bucket, 100'000));
    checks.report("bucketing is uniform: chi-square over 100 bins below the p = 0.001 critical value", good < critical,
                  f("100,000 users: chi-square {:.1f} vs {:.1f} (df 99)", good, critical));
    checks.report("negative control: a sum-of-characters hash fails the same chi-square test", bad > critical, f("chi-square {:,.0f}", bad));

    const std::vector<double> stages = {1, 5, 20, 50, 100};
    const int n = 20'000;
    const std::vector<Cohort> fixed = rollout_cohorts(stages, n, false);
    bool sizes_ok = true, grows = true;
    std::vector<std::string> sizes;
    for (std::size_t i = 0; i < stages.size(); ++i) {
        const double p = stages[i] / 100, sd = std::sqrt(n * p * (1 - p));
        sizes_ok &= std::fabs(static_cast<double>(fixed[i].size()) - p * n) <= 4 * sd + 1;
        if (i > 0) grows &= std::includes(fixed[i].begin(), fixed[i].end(), fixed[i - 1].begin(), fixed[i - 1].end());
        sizes.push_back(f("{:,}", fixed[i].size()));
    }
    const std::vector<int> removed = removed_between_stages(fixed), rerolled = removed_between_stages(rollout_cohorts(stages, n, true));
    const auto sum = [](const std::vector<int>& v) { return std::accumulate(v.begin(), v.end(), 0); };
    checks.report("staged rollout is monotone: raising the percentage never removes a user", sum(removed) == 0 && sizes_ok && grows,
                  f("1/5/20/50/100%: cohorts {} of {:,}, removed {}", join(sizes, "/"), n, removed));
    checks.report("negative control: re-hashing at each stage removes users who had the feature", sum(rerolled) > 0, f("removed at each raise {}", rerolled));

    const int users = 50'000;
    const CohortOverlap salted = cohort_overlap(0.10, 0.10, users, bucket), unsalted = cohort_overlap(0.10, 0.20, users, unsalted_bucket);
    const double standard_error = std::sqrt(0.1 * 0.9 / (0.1 * users));  // of a share measured on A's 5,000 users
    checks.report("per-flag salts: two 10% flags are independent, P(B|A) = 10%, phi ~ 0",
                  std::fabs(salted.b_given_a - 0.10) < 4 * standard_error && std::fabs(salted.phi) < 4 / std::sqrt(users),
                  f("P(B|A) {:.2%}, phi {:+.4f}, {:,} users", salted.b_given_a, salted.phi, users));
    checks.report("negative control: without a salt every user in A is also in B", unsalted.b_given_a == 1.0 && unsalted.phi > 0.5,
                  f("A 10%, B 20%: P(B|A) {:.0%}, phi {:.3f}", unsalted.b_given_a, unsalted.phi));
}

void check_targeting(Checks& checks) {
    const std::set<std::string> denied = {"u1", "u2", "u3"};
    const std::vector<Rule> rules = {{"user_id", "in", {"u1", "u2", "u3"}, false}, {"employee", "in", {true}, true}, {"country", "in", {"NZ"}, true}};
    const Flag flag{"checkout", "nc-7f3a", 20.0, rules}, plain{"checkout", "nc-7f3a", 20.0, {}}, full{"checkout", "nc-7f3a", 100.0, rules};
    Flag killed = full;
    killed.killed = true;
    const std::vector<std::string> countries = {"NZ", "US", "DE", "IN"};
    Random rng(3);
    bool ok = true;
    int matched = 0, others = 0;
    for (int i = 0; i < 20'000; ++i) {
        const std::string user = f("u{}", rng.randrange(5'000));
        const bool employee = rng.random() < 0.05;
        const std::string country = rng.choice(countries);
        const Json ctx = Json::object({{"user_id", user}, {"employee", employee}, {"country", country}});
        const bool on = evaluate(flag, ctx).on;
        if (denied.count(user)) {
            ok &= !on && !evaluate(full, ctx).on;
        } else if (employee || country == "NZ") {
            ok &= on;
            ++matched;
        } else {
            ok &= on == evaluate(plain, ctx).on && on == in_rollout(plain.salt, user, 20);
            ++others;
        }
        ok &= !evaluate(killed, ctx).on;
    }
    ok &= !evaluate(full, Json::object()).on;  // nobody to put in a bucket: off
    checks.report("targeting: deny list beats 100%, allow rules beat 0%, others keep their rollout bucket, kill switch beats everything", ok,
                  f("20,000 contexts: {:,} matched a rule, {:,} identical to a rule-less flag", matched, others));
}

void check_validation(Checks& checks) {
    const Json good = Json::parse(R"({"version": 9, "flags": {"a": {"salt": "s-a", "percent": 20}, "b": {"salt": "s-b", "percent": 0, "killed": true}}})");
    // Each entry breaks one thing in the flags of an otherwise good payload.
    const std::vector<std::function<void(Json&)>> mutations = {
        [](Json& flags) { flags["a"]["percent"] = 250; },
        [](Json& flags) { flags["a"]["percent"] = nullptr; },
        [](Json& flags) { flags["a"].erase("salt"); },
        [](Json& flags) { flags["b"]["salt"] = "s-a"; },
        [](Json& flags) { flags["a"]["rules"] = Json::parse(R"([{"attribute": "x", "op": "regex", "values": ["."], "serve": true}])"); },
        [](Json& flags) {
            for (std::size_t i = 0; i < MAX_FLAGS; ++i) flags[f("f{}", i)] = Json::object({{"salt", f("s{}", i)}, {"percent", 1}});
        }};
    std::vector<Json> broken = {"{truncated", nullptr};
    for (const auto& mutate : mutations) {
        Json payload = good;
        mutate(payload["flags"]);
        broken.push_back(payload);
    }
    std::size_t rejected = 0;
    for (const Json& payload : broken) rejected += !validate(payload).empty();
    Json with_rule = good;  // "gte" compares numbers: the text "18" would throw later, on every request
    with_rule["flags"]["a"]["rules"] = Json::parse(R"([{"attribute": "age", "op": "gte", "values": [18], "serve": true}])");
    const bool number_ok = validate(with_rule).empty();
    with_rule["flags"]["a"]["rules"][0]["values"][0] = "18";
    checks.report("validation: every malformed payload is rejected, the good one accepted",
                  rejected == broken.size() && validate(good).empty() && number_ok && !validate(with_rule).empty(),
                  f("{}/{} rejected: percent 250, percent null, no salt, reused salt, unknown operator, {} flags, non-JSON, null", rejected, broken.size(), MAX_FLAGS + 2));
}

void check_distribution(Checks& checks) {
    const FleetStats lkg = run_fleet<FlagClient>(), naive = run_fleet<NaiveClient>();
    checks.report("last-known-good: through a bad push and a restart during an outage, 0 errors and only valid configs served",
                  lkg.errors == 0 && lkg.invalid == 0 && lkg.defaults == 0 && lkg.rejected > 0 && lkg.kill_latency <= 1,
                  f("{:,} requests, {} bad polls rejected, booted from disk at minute 80, kill switch everywhere in {:.0f} min", lkg.requests, lkg.rejected, lkg.kill_latency));
    checks.report("negative control: a client without validation and LKG fails and reverts", naive.errors > 0 && naive.defaults > 0,
                  f("{:,} errors during the bad push, {:,} requests on compiled-in defaults after the restart", naive.errors, naive.defaults));

    const double period = 30;
    const int n = 10'000;
    const std::vector<double> poll = propagation_delays(n, "poll", period, 2), backstop = propagation_delays(n, "push+poll", period, 2), push = propagation_delays(n, "push", period, 2);
    const double mean = std::accumulate(poll.begin(), poll.end(), 0.0) / n;
    const double expected = period / 2 + 0.05 * std::exp(0.5 * 0.5 / 2);  // half a period + the mean of the lognormal fetch
    const auto slowest = [](const std::vector<double>& d) { return *std::max_element(d.begin(), d.end()); };
    checks.report("poll propagation: mean delay == P/2 + fetch, and push + poll is bounded by P",
                  std::fabs(mean - expected) < 4 * period / std::sqrt(12.0 * n) && slowest(backstop) < period + 1,
                  f("P = 30 s: mean {:.2f} s vs {:.2f} s; push+poll max {:.1f} s, push alone max {:.1f} s", mean, expected, slowest(backstop), slowest(push)));
}

int main() {
    Checks checks("Architecture");
    check_event_sourcing(checks);
    check_sagas(checks);
    check_migration(checks);
    check_cells(checks);
    check_composition(checks);
    check_regions(checks);
    checks.section("7. Feature flags and dynamic config (feature_flags.hpp)");
    check_bucketing(checks);
    check_targeting(checks);
    check_validation(checks);
    check_distribution(checks);
    return checks.finish();
}
