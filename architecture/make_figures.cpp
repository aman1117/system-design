/// Draw every figure of architecture/README.md from the module's own simulations.
///
///   composition.svg      availability vs required services; p50/p99 vs remote hops
///   saga_outcomes.svg    saga outcomes and invariant violations vs network fault rate
///   migration.svg        divergent keys over time: naive dual write vs CDC + backfill
///   blast_radius.svg     tenants hit by a bad deploy: all at once vs waves, shared fleet vs cells;
///                        poison-tenant blast radius with cells and shuffle sharding
///   replay_snapshot.svg  replay cost vs snapshot interval (closed form + measured)
///   cost_breakdown.svg   monthly bill monolith vs microservices; per-transition orchestration
///   multi_region.svg     LWW lost writes vs replication delay; failover loss vs lag
///   feature_flags.svg    bucket uniformity, monotone rollout, salted vs unsalted cohorts,
///                        kill-switch propagation poll vs push
///
/// Every seed is fixed, so the figures come out the same on every machine.
///
///     ./run architecture/make_figures
#include "architecture/cells.hpp"
#include "architecture/event_sourcing.hpp"
#include "architecture/feature_flags.hpp"
#include "architecture/migration.hpp"
#include "architecture/regions.hpp"
#include "architecture/saga.hpp"
#include "architecture/service_graph.hpp"
#include "common/plot.hpp"

using namespace architecture;
using namespace lab::plot;

void save(Figure& fig, const std::string& name) { fig.save("architecture/images/" + name + ".svg"); }

/// y[i] = fn(x[i]).
template <class X, class F> Vec map_over(const X& x, F fn) {
    Vec y;
    for (const auto& v : x) y.push_back(static_cast<double>(fn(v)));
    return y;
}
/// from, from + 1, ..., to.
Vec whole_numbers(int from, int to) {
    Vec v;
    for (int i = from; i <= to; ++i) v.push_back(i);
    return v;
}

void fig_composition() {
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);

    Axes& a = *ax[0];
    const Vec n = whole_numbers(1, 50);
    struct Quality {
        double availability;
        std::string style;
    };
    for (const Quality& q : {Quality{0.999, "-"}, Quality{0.9995, "--"}, Quality{0.9999, ":"}})
        a.plot(n, map_over(n, [&](double k) { return 100 * serial(std::vector<double>(static_cast<int>(k), q.availability)); }), q.style, lw(2),
               label(f("each service {:.2%}", q.availability)));
    const double tree = tree_availability(example_tree());
    a.scatter({6}, {100 * tree}, color("black"), ms(8), zorder(5), label(f("checkout tree: 6 required + 4 optional = {:.3%}", tree)));
    a.axhline(99.9, color("grey"), lw(1));
    a.text(50, 99.94, "99.9% SLO", color("#666666"), ha("right"));
    a.set_xlabel("services on the required path (in series)").set_ylabel("request availability (%)");
    a.set_title("Availability multiplies along the call path").set_ylim(94.5, 100.2).legend(loc("lower left"));

    Axes& b = *ax[1];
    const Vec hops = whole_numbers(0, 10);
    for (const bool remote : {false, true}) {
        Vec p50, p99;
        for (const double h : hops) {
            const std::vector<double> latency = chain_latency(static_cast<int>(h), remote, 20'000, 1);
            p50.push_back(nearest_rank(latency, 50));
            p99.push_back(nearest_rank(latency, 99));
        }
        const std::string name = remote ? "microservices" : "monolith", tone = remote ? "tab:red" : "tab:blue", shape = remote ? "s" : "o";
        b.plot(hops, p99, color(tone), marker(shape), ls("--"), lw(1.8), label(name + ", p99 (dashed)"));
        b.plot(hops, p50, color(tone), marker(shape), lw(1.8), label(name + ", p50 (solid)"));
    }
    b.annotate("5 hops: about 1% of the requests\nhit a slow hop, so it is the p99", {5, 61}, {7.4, 48}, color("#444444"), fontsize(9.5));
    b.set_xlabel("sequential service boundaries crossed by one request").set_ylabel("latency (ms)");
    b.set_title("Same work, remote hops: p99 jumps once hops × 0.2% ≈ 1%").legend(loc("upper left"));
    save(fig, "composition");
}

void fig_saga() {
    const Vec rates = {0.0, 0.05, 0.1, 0.2, 0.3};
    Vec committed, compensated, calls, good, no_keys, no_log;
    for (const double p : rates) {
        const auto violations = [](const SagaStats& s) { return static_cast<double>(s.violations.size()) / 3; };  // in % of 300 sagas
        const SagaStats s = simulate(21, {.p_req = p / 2, .p_resp = p / 2});
        committed.push_back(s.committed / 3.0);
        compensated.push_back(s.compensated / 3.0);
        calls.push_back(s.calls / 300.0);
        good.push_back(violations(s));
        no_keys.push_back(violations(simulate(21, {.p_req = p / 2, .p_resp = p / 2, .idempotent = false})));
        no_log.push_back(violations(simulate(21, {.p_req = p / 2, .p_resp = p / 2, .durable = false})));
    }
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);

    Axes& a = *ax[0];
    const Vec x = whole_numbers(0, static_cast<int>(rates.size()) - 1);
    std::vector<std::string> names;
    for (const double p : rates) names.push_back(f("{:.0%}", p));
    a.bar(x, committed, 0.8, color("tab:green"), alpha(0.75), label("committed"));
    a.bar(x, compensated, 0.8, base(committed), color("tab:orange"), alpha(0.75), label("compensated"));
    a.set_xticks(x, names).set_xlabel("probability a call times out (half lost requests, half lost responses)");
    a.set_ylabel("sagas (%)").set_ylim(0, 125).set_title("Correct saga: always all-or-nothing (0 violations)");
    Axes& a2 = a.twinx();
    a2.plot(x, calls, "k^-", lw(1.8), label("network calls per saga"));
    a2.set_ylabel("network calls per saga").set_ylim(4.5, 7);
    a.legend(loc("upper left"), ncol(3));

    Axes& b = *ax[1];
    b.plot(rates, no_keys, "s-", color("tab:red"), lw(1.8), label("no idempotency keys"));
    b.plot(rates, no_log, "^-", color("tab:purple"), lw(1.8), label("no durable log (2% crash per write)"));
    b.plot(rates, good, "o-", color("tab:green"), lw(1.8), label("idempotency keys + durable log"));
    b.set_xticks(rates, names).set_xlabel("probability a call times out").set_ylabel("sagas violating all-or-nothing (%)");
    b.set_title("Remove one ingredient and money or seats leak").legend(loc("upper left"));
    save(fig, "saga_outcomes");
}

void fig_migration() {
    const MigrationConfig cfg;
    const MigrationResult naive = run_naive(cfg, 5), cdc = run_cdc(cfg, 5);
    const auto [pause_from, pause_to] = cfg.cdc_pause;
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);

    Axes& a = *ax[0];
    const Vec t = whole_numbers(0, cfg.ticks - 1);
    const auto plus_one = [](int keys) { return keys + 1; };  // so that 0 can be shown on a log scale
    a.axvspan(pause_from, pause_to, color("tab:green"), alpha(0.12));
    a.plot(t, map_over(naive.timeline, plus_one), color("tab:red"), lw(2), label("naive: dual write +\nblind backfill"));
    a.plot(t, map_over(cdc.timeline, plus_one), color("tab:green"), lw(2), label("CDC + versioned\nbackfill + verify"));
    struct Mark {
        int tick;
        std::string name;
    };
    for (const Mark& m : {Mark{cfg.start, "start"}, Mark{naive.backfill_done_tick, "backfill done"}, Mark{cfg.cutover, "cutover"}}) {
        a.axvline(m.tick, color("grey"), ls(":"), lw(1.2));
        a.text(m.tick + 1.5, 4200, m.name, fontsize(9.5), color("#555555"));
    }
    a.set_yscale("log").set_ylim(0.8, 9000);
    a.set_xlabel(f("time (ticks; {} app writes per tick)", cfg.writes_per_tick)).set_ylabel("divergent keys + 1 (log scale)");
    a.set_title("Divergence between old and new store, 2,000 keys").legend(loc("lower left"), anchor(0.03, 0.08));

    Axes& b = *ax[1];
    const int lo = naive.backfill_done_tick - 2;  // zoom in on what happens after the backfill
    const auto late = [&](const std::vector<int>& v) { return std::vector<int>(v.begin() + lo, v.end()); };
    const Vec tail(t.begin() + lo, t.end());
    b.axvspan(pause_from, pause_to, color("tab:green"), alpha(0.12));
    b.axvline(cfg.cutover, color("grey"), ls(":"), lw(1.2));
    b.text(cfg.cutover + 0.8, 60, "cutover", fontsize(9.5), color("#555555"));
    b.text(pause_to + 1.2, 146, "CDC consumer\ndown", fontsize(9.5), color("#2a6b2a"));
    b.plot(tail, late(naive.timeline), color("tab:red"), lw(2), label("naive: divergent keys"));
    b.plot(tail, late(cdc.timeline), color("tab:green"), lw(2), label("CDC: divergent keys"));
    b.set_ylim(0, 165).set_xlabel("time (ticks)").set_ylabel("divergent keys");
    Axes& b2 = b.twinx();
    b2.plot(tail, late(cdc.lag), color("tab:green"), ls("--"), lw(1.6), alpha(0.7), label("CDC backlog (changes)"));
    b2.set_ylabel("CDC backlog (changes not yet applied)").set_ylim(0, 165);
    b.set_title("After backfill: lag heals itself, dual-write loss does not").legend(loc("upper right"));
    save(fig, "migration");
}

void fig_blast() {
    Figure fig(13, 4.6);
    const auto ax = fig.subplots(1, 3, {.width_ratios = {1.15, 1.15, 0.8}, .height_ratios = {}});
    const double detected = 100, rollback = 15;

    Axes& a = *ax[0];
    const Vec t = whole_numbers(0, 300);
    const auto tenants = [&](const Plan& plan, bool cells) {
        return map_over(affected_over_time(plan, detected, rollback, 300, cells), [](double share) { return 100 * share; });
    };
    a.axvline(detected, color("grey"), ls(":"), lw(1.4));
    a.step(t, tenants(GLOBAL, true), where("post"), color("tab:red"), lw(5), alpha(0.45), label("all at once"));
    a.step(t, tenants(WAVES, false), where("post"), color("tab:orange"), ls("--"), lw(2), label("waves, shared fleet:\nevery tenant, some requests"));
    a.step(t, tenants(WAVES, true), where("post"), color("tab:green"), lw(2.4), label("waves, cells (= % of requests\nfailing in both)"));
    a.text(120, 24, "detected at t = 100 min,\nrollback takes 15 min", fontsize(9.5), color("#555555"));
    a.set_xlabel("minutes since the first wave").set_ylabel("tenants seeing errors (%)").set_ylim(-3, 105);
    a.set_title("One bad deploy,\ndetected after 100 min").legend(loc("center right"), fontsize(9));

    Axes& b = *ax[1];
    const Vec detect = {5, 10, 20, 30, 60, 120, 240};
    struct Series {
        const Plan& plan;
        std::string tone, name;
    };
    for (const Series& s : {Series{GLOBAL, "tab:red", "all at once: 100% of hosts\n= 100% of tenants"},
                            Series{WAVES, "tab:green", "cells, waves 1/2/4/6/7 of 20:\nshare of cells = of tenants"},
                            Series{HOST_WAVES, "tab:blue", "shared fleet, waves 1/4/15/80% of\nhosts: share of hosts = of requests\n(tenants hit: 100%)"}}) {
        b.plot(detect, map_over(detect, [&](double d) { return 100 * expected_blast(s.plan, d, rollback).affected; }), color(s.tone), lw(1.8), label(s.name));
        b.scatter(detect, map_over(detect, [&](double d) { return 100 * simulate_rollouts(s.plan, d, rollback, 4000, 1).affected; }), color(s.tone), ms(5));
    }
    b.set_xscale("log").set_xticks({5, 10, 30, 60, 120, 240}).set_ylim(-3, 105);
    b.set_xlabel("mean time to detect D (minutes, log scale)").set_ylabel("expected share exposed (%): cells or hosts");
    b.set_title("Expected exposure: closed form\n(lines), Monte Carlo (dots)").legend(loc("center left"), anchor(0.02, 0.68), fontsize(9));

    Axes& c = *ax[2];
    const Vec down = {poison_blast("shared fleet", 100, 5, 20), poison_blast("cells", 100, 5, 20), poison_blast("shuffle sharding", 100, 5, 20)};
    c.bar({"shared\nfleet", "20\ncells", "shuffle\nshards\nn=100, k=5"}, down, 0.7, colors({"tab:red", "tab:orange", "tab:green"}));
    c.set_yscale("log").set_ylim(1e-9, 20);
    for (std::size_t i = 0; i < down.size(); ++i) c.text(static_cast<double>(i), down[i] * 1.6, i == 2 ? "$1.3×10^{-8}$" : f("{:g}", down[i]), ha("center"), fontsize(10));
    c.set_ylabel("other tenants fully down (fraction, log)").set_title("One poison\ntenant");
    save(fig, "blast_radius");
}

void fig_replay() {
    const std::vector<int> every = {2, 5, 10, 20, 50, 100, 200, 500, 1000};
    const auto closed_form = [&](int n) { return map_over(every, [&](int s) { return replay_cost(n, s).events_per_load; }); };
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);

    Axes& a = *ax[0];
    a.plot(every, closed_form(5000), color("tab:blue"), lw(4), alpha(0.45), label("closed form, stream of 5,000 events"));
    a.plot(every, closed_form(1000), color("tab:cyan"), ls("--"), lw(1.8), label("closed form, stream of 1,000 events"));
    a.scatter(every, map_over(every, [](int s) { return measured_replay_cost(1000, s); }), color("tab:cyan"), ms(7), label("measured by Repository::load"));
    a.axhline(replay_cost(5000, 0).events_per_load, color("tab:red"), ls(":"), lw(2), label("no snapshots (5,000 events)"));
    a.set_xscale("log").set_yscale("log").set_xlabel("snapshot every N events").set_ylabel("events replayed per load (average)");
    a.set_title("Load cost ≈ N/2 with snapshots, ≈ length/2 without").legend(loc("lower right"));

    Axes& b = *ax[1];
    const double snapshot_cost = 50;
    const Vec replayed = closed_form(5000);
    Vec smooth;
    for (int i = 0; i <= 80; ++i) smooth.push_back(2 * std::pow(500, i / 80.0));  // 2 to 1,000 in equal steps on a log axis
    struct Load {
        double per_event;
        std::string tone;
    };
    for (const Load& l : {Load{10, "tab:purple"}, Load{1, "tab:green"}, Load{0.1, "tab:orange"}}) {
        const auto formula = [&](double n) { return l.per_event * (n - 1) / 2 + snapshot_cost / n; };
        Vec work;
        for (std::size_t i = 0; i < every.size(); ++i) work.push_back(l.per_event * replayed[i] + snapshot_cost / every[i]);
        b.plot(smooth, map_over(smooth, formula), color(l.tone), lw(1.8), label(f("r = {:g} load{} per event appended", l.per_event, l.per_event == 1 ? "" : "s")));
        b.scatter(every, work, color(l.tone), ms(6));
        const double best = std::sqrt(2 * snapshot_cost / l.per_event);
        b.scatter({best}, {formula(best)}, marker("*"), color("black"), ms(13), zorder(5), label(l.per_event == 0.1 ? "cheapest N = $\\sqrt{2C/r}$" : ""));
    }
    b.set_xscale("log").set_yscale("log").set_xlabel("snapshot every N events").set_ylabel("work per event appended (event-applies)");
    b.set_title("Replay work + snapshot writes (a snapshot costs C = 50)").legend(loc("upper left"));
    save(fig, "replay_snapshot");
}

void fig_cost() {
    const std::vector<Bill> bills = {monthly_bill(MONOLITH, {}), monthly_bill(MICRO, {})};
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);

    Axes& a = *ax[0];
    const std::vector<std::string> names = {"modular monolith", "microservices\n(12 services)"}, tones = {"tab:blue", "tab:cyan", "tab:orange", "tab:red", "tab:gray"};
    Vec below = {0, 0};
    for (std::size_t line = 0; line < tones.size(); ++line) {  // the last line, orchestration, is 0 in both
        const Vec usd = {bills[0].lines()[line].second / 1000, bills[1].lines()[line].second / 1000};
        a.bar(names, usd, 0.7, base(below), color(tones[line]), label(bills[0].lines()[line].first));
        for (std::size_t i = 0; i < 2; ++i) below[i] += usd[i];
    }
    for (std::size_t i = 0; i < 2; ++i) a.text(static_cast<double>(i), below[i] + 0.4, f("${:.1f}k/month", below[i]), ha("center"), bold());
    a.set_ylabel("$ thousand per month").set_ylim(0, 27).set_title("2,000 req/s, 30 KB responses (approx. list prices)").legend(loc("upper left"));

    Axes& b = *ax[1];
    Vec rps;
    for (int i = 0; i < 30; ++i) rps.push_back(std::pow(10, 3 * i / 29.0));
    for (const int transitions : {50, 10})
        b.plot(rps, map_over(rps, [&](double r) { return orchestration_cost(r, transitions); }), color("tab:red"), ls(transitions == 10 ? "-" : "--"), lw(2),
               label(f("workflow service, {} transitions per request", transitions)));
    b.plot(rps, map_over(rps, [](double r) { return monthly_bill(MONOLITH, {.requests_per_s = r}).app; }), color("tab:blue"), lw(2),
           label("in-process: monolith compute\n(12 vCPU floor, 50% utilization)"));
    b.set_xscale("log").set_yscale("log").set_ylim(200, 2e7).set_xlabel("requests per second").set_ylabel("$ per month (log)");
    b.yformat([](double v) { return v >= 1e6 ? f("${:g}M", v / 1e6) : v >= 1e3 ? f("${:g}k", v / 1e3) : f("${:g}", v); });
    b.set_title("Per-step pricing at per-request granularity").legend(loc("upper left"));
    save(fig, "cost_breakdown");
}

void fig_regions() {
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);
    struct Series {
        double rate;
        std::string tone;
    };

    Axes& a = *ax[0];
    const Vec delays = {0.02, 0.05, 0.1, 0.2, 0.5, 1.0}, ms_delays = map_over(delays, [](double d) { return 1000 * d; });
    for (const Series& s : {Series{2, "tab:red"}, Series{0.5, "tab:orange"}, Series{0.1, "tab:blue"}}) {
        a.plot(ms_delays, map_over(delays, [&](double d) { return lww_expected(s.rate, s.rate, d, 3600).lost; }), color(s.tone), lw(1.8),
               label(f("{:g} writes/s per region (formula)", s.rate)));
        a.scatter(ms_delays, map_over(delays, [&](double d) { return lww_sim(s.rate, s.rate, d, 72'000, 3).lost / 20; }), color(s.tone), ms(6));  // 20 hours
    }
    a.set_xscale("log").set_yscale("log").set_xlabel("cross-region replication delay (ms)").set_ylabel("writes silently lost per hour, per key").set_ylim(0.8, 2e5);
    a.set_title("Active-active LWW on one hot key (dots = simulation)").legend(loc("upper left"));

    Axes& b = *ax[1];
    const Vec lags = {0.05, 0.1, 0.2, 0.5, 1.0, 2.0};
    for (const Series& s : {Series{1000, "tab:red"}, Series{100, "tab:blue"}}) {
        b.plot(lags, map_over(lags, [&](double lag) { return s.rate * lag; }), color(s.tone), lw(1.8), label(f("{:,.0f} writes/s: rate × lag", s.rate)));
        b.scatter(lags, map_over(lags, [&](double lag) { return failover_loss(s.rate, lag, 60, 5).mean; }), color(s.tone), ms(6));
    }
    b.set_xscale("log").set_yscale("log").set_xlabel("mean replication lag (s)").set_ylabel("writes lost at failover");
    b.set_title("Active-passive: RPO in writes (dots = simulation)").legend(loc("upper left"));
    save(fig, "multi_region");
}

void fig_flags() {
    Figure fig(12, 8.6);
    const auto ax = fig.subplots(2, 2, {.width_ratios = {}, .height_ratios = {}, .wspace = -1, .hspace = 0.28});

    Axes& a = *ax[0];
    struct Hash {
        BucketFn fn;
        std::string tone, name;
    };
    const int users = 100'000;
    const double sd = std::sqrt(users * 0.01 * 0.99);  // of a count that is 1% of the users on average
    a.axhspan(1000 - 3 * sd, 1000 + 3 * sd, color("tab:green"), alpha(0.2), label("1,000 ± 3 standard deviations"));
    for (const Hash& h : {Hash{sum_of_chars_bucket, "tab:red", "sum of characters mod 1000"}, Hash{bucket, "tab:green", "sha256(salt.user_id)"}}) {
        const std::vector<int> counts = bucket_counts(h.fn, users);
        a.step(whole_numbers(0, 99), map_over(counts, [](int c) { return c + 1; }), where("mid"), color(h.tone), lw(1.6), label(f("{}: chi-square {:,.0f}", h.name, chi_square(counts))));
    }
    a.set_yscale("log").set_ylim(0.7, 3e6).set_xlabel("bucket (1% wide)").set_ylabel("users in bucket + 1 (log)");
    a.set_title(f("Uniformity, 100,000 users: chi-square\ncritical value {:.0f} (df 99, p = 0.001)", chi2_critical(99))).legend(loc("upper right"));

    Axes& b = *ax[1];
    const std::vector<double> stages = {1, 5, 20, 50, 100};
    std::vector<std::string> steps;
    for (std::size_t i = 1; i < stages.size(); ++i) steps.push_back(f("{:g}→{:g}%", stages[i - 1], stages[i]));
    for (const bool reroll : {false, true}) {
        const std::vector<int> removed = removed_between_stages(rollout_cohorts(stages, 50'000, reroll));
        const Vec x = map_over(whole_numbers(0, 3), [&](double v) { return v + (reroll ? 0.2 : -0.2); });
        b.bar(x, removed, 0.4, color(reroll ? "tab:red" : "tab:green"), label(reroll ? "re-hash per stage" : "fixed bucket < p (monotone)"));
        for (std::size_t i = 0; i < x.size(); ++i) b.text(x[i], removed[i] + 70, f("{:,}", removed[i]), ha("center"), fontsize(9.5));
    }
    b.set_xticks(whole_numbers(0, 3), steps).set_ylim(0, 5800).set_xlabel("raise of the rollout percentage").set_ylabel("users who LOSE the feature (of 50,000)");
    b.set_title("Staged rollout: a raise must only add users").legend(loc("upper left"));

    Axes& c = *ax[2];
    const Vec b_percent = {1, 2, 5, 10, 20, 50, 100};
    c.plot(b_percent, b_percent, color("#777777"), ls(":"), lw(4), label("independence: P(B|A) = P(B)"));
    for (const Hash& h : {Hash{bucket, "tab:green", "per-flag salt"}, Hash{unsalted_bucket, "tab:red", "same hash for every flag"}})
        c.plot(b_percent, map_over(b_percent, [&](double p) { return 100 * cohort_overlap(0.10, p / 100, 50'000, h.fn).b_given_a; }), "o-", color(h.tone), lw(1.8), label(h.name));
    c.set_xscale("log").set_xticks(b_percent).xformat([](double v) { return f("{:g}%", v); });
    c.set_xlabel("flag B rollout (log)").set_ylabel("P(user in B | user in A) (%)");
    c.set_title("Flag A at 10%: are A's users over-represented in B?").legend(loc("upper left"));

    Axes& d = *ax[3];
    struct Mode {
        std::string name, tone;
    };
    for (const Mode& m : {Mode{"poll", "tab:blue"}, Mode{"push", "tab:orange"}, Mode{"push+poll", "tab:green"}}) {
        std::vector<double> delays = propagation_delays(10'000, m.name, 30, 1);
        std::sort(delays.begin(), delays.end());
        Vec seconds, updated;
        for (std::size_t i = 0; i < delays.size(); ++i)
            if (i % 25 == 0 || i >= 9'700) seconds.push_back(delays[i]), updated.push_back(static_cast<double>(i + 1) / 100);  // the tail in full
        d.plot(seconds, updated, color(m.tone), lw(1.8), label(f("{}: p99 {:.1f} s", m.name, delays[9'899])));
    }
    d.axhline(99, color("#999999"), ls(":"), lw(1.2));
    d.text(0.03, 92, "99% of clients", fontsize(9.5), color("#666666"));
    d.set_xscale("log").set_xlabel("seconds until a client applies the kill switch (log)").set_ylabel("clients updated (%)").set_ylim(0, 103);
    d.set_title("Propagation to 10,000 clients (poll 30 s,\n2% of push streams down)").legend(loc("center"), anchor(0.51, 0.6));
    save(fig, "feature_flags");
}

int main() {
    fig_composition();
    fig_saga();
    fig_migration();
    fig_blast();
    fig_replay();
    fig_cost();
    fig_regions();
    fig_flags();
}
