/// Correctness checks for everything in estimation/: every formula in the README is compared with
/// a simulation or a brute-force computation, over seeded random trials, and the negative controls
/// show that the tests catch the classic mistakes (averages instead of percentiles, independence
/// that isn't there, hedging without a budget).
///
///   1. units: formatters round-trip through the parser; rules of thumb within their stated error;
///      servers_needed == brute-force search; USL peak == brute-force argmax; the worked examples
///      == hand arithmetic
///   2. queueing: fast FCFS recursion == discrete-event simulator; M/M/1 mean wait and p99 vs
///      formula; M/M/c vs Erlang C; M/D/1 = half of M/M/1 (Pollaczek-Khinchine); M/G/1 with cv = 2;
///      Kingman for G/G/1; pooling; the "max load for a p99 SLO" inverse
///   3. Little's law L = lambda W (and Lq = lambda Wq) in every simulation, FIFO and LIFO;
///      LIFO keeps the mean but wrecks the tail
///   4. tail latency: fan-out formula vs simulation; quantile of the max; hedged requests; the
///      hedging storm and the hedge budget; negative control: p99 from the mean
///   5. availability and durability: composition == brute force over all states; shared dependency
///      breaks the formula (negative control); k-of-n; renewal simulation; MTTDL exact vs Monte
///      Carlo vs approximation; data loss under random vs copyset placement
///
///     ./run estimation/estimation_check
#include "common/check.hpp"
#include "common/text.hpp"
#include "estimation/availability.hpp"
#include "estimation/estimate.hpp"
#include "estimation/queue_sim.hpp"
#include "estimation/tail.hpp"

using namespace estimation;

/// Relative error of a, measured against b.
double rel(double a, double b) { return std::fabs(a - b) / std::fabs(b); }

/// One of a few values, each equally likely.
template <class T> T pick_one(Random& rng, const std::vector<T>& values) { return rng.choice(values); }

// ---------------------------------------------------------------- 1. units

void check_units(Checks& checks) {
    checks.section("1. Units, rules of thumb and the worked examples");
    Random rng(1);
    double worst = 0;
    for (int i = 0; i < 3'000; ++i) {
        const double bytes = std::pow(10, rng.uniform(0, 21));
        const double time = std::pow(10, rng.uniform(-9, 12));
        const double count = std::pow(10, rng.uniform(0, 15));
        worst = std::max(worst, rel(parse_quantity(human_bytes(bytes)), bytes));
        worst = std::max(worst, rel(parse_quantity(human_time(time)), time));
        worst = std::max(worst, rel(parse_quantity(human_count(count), true), count));
    }
    checks.report("parse_quantity(human_*(x)) == x for bytes, times, counts", worst < 0.006,
                  f("9,000 random values from 1 ns to 10^21 B, worst error {:.2%} (3 significant digits)", worst));

    double worst_rule = 0;
    std::vector<std::string> errors;
    for (const RuleOfThumb& r : rules_of_thumb()) {
        worst_rule = std::max(worst_rule, std::fabs(r.error()));
        if (errors.size() < 4) errors.push_back(f("{} {:+.1%}", split(r.name, " ~")[0], r.error()));
    }
    checks.report("rules of thumb within their stated error", worst_rule < 0.16, join(errors, ", "));

    bool ok = true;
    for (int i = 0; i < 500; ++i) {
        const double peak = rng.uniform(1, 1e6), per = rng.uniform(10, 1e4);
        const double util = pick_one<double>(rng, {0.5, 0.6, 0.7, 0.8});
        const int zones = pick_one<int>(rng, {1, 2, 3, 4}), spares = 2;
        const auto enough = [&](i64 n) {  // does it still serve the peak after losing a zone?
            const i64 survivors = zones > 1 ? n - n / zones : n;
            return survivors * per * util >= peak;
        };
        i64 n = zones;
        while (!enough(n)) n += zones;  // smallest multiple of `zones` that is enough
        ok &= servers_needed(peak, per, util, zones, spares) - spares == n;
    }
    checks.report("servers_needed() == brute-force search (zone loss + utilization target)", ok, "500 random cases");

    ok = true;
    for (int i = 0; i < 500; ++i) {
        const double peak = rng.uniform(1, 1e6), per = rng.uniform(10, 1e4);
        const double util = pick_one<double>(rng, {0.5, 0.6, 0.7});
        const int zones = pick_one<int>(rng, {2, 3, 4});
        const double emergency = pick_one<double>(rng, {0.8, 0.85, 0.9});
        const auto enough = [&](i64 n) {  // both constraints of policy B
            return (n - 2) * per * util >= peak && (n - n / zones) * per * emergency >= peak;
        };
        i64 n = zones;
        while (!enough(n)) n += zones;  // smallest fleet spread evenly across zones
        ok &= servers_needed(peak, per, util, zones, 2, emergency) == n;
    }
    const i64 a = servers_needed(50'000, 1'000, 0.6, 3), b = servers_needed(50'000, 1'000, 0.6, 3, 2, 0.85);
    checks.report("servers_needed(emergency_util=u) == brute force; policy A vs B on one example",
                  ok && a == 128 && b == 90,
                  f("500 random cases; 50k QPS, 1k/server, 60%, 3 zones, N+2: A (survivors stay at 60%) {}, "
                    "B (survivors may reach 85%) {}, {:.0%} busy after a zone loss",
                    a, b, 50'000 / ((b - b / 3) * 1'000.0)));

    ok = true;
    double worst_amdahl = 0;
    for (int i = 0; i < 300; ++i) {
        const double sigma = rng.uniform(0.001, 0.3), kappa = std::pow(10, rng.uniform(-5, -1));
        int best = 1;
        for (int n = 2; n <= 3'000; ++n)
            if (usl(n, sigma, kappa) > usl(best, sigma, kappa)) best = n;
        const double peak = usl_peak(sigma, kappa);
        ok &= best == std::floor(peak) || best == std::ceil(peak) || peak > 3'000;
        worst_amdahl = std::max(worst_amdahl, rel(usl(1e9, sigma, 0), 1 / sigma));
    }
    checks.report("USL peak sqrt((1-sigma)/kappa) == brute-force argmax; kappa = 0 -> Amdahl 1/sigma",
                  ok && worst_amdahl < 1e-6,
                  f("300 random (sigma, kappa); sigma 0.05, kappa 0.001: peak {:.1f} nodes, {:.1f}x one node",
                    usl_peak(0.05, 0.001), usl(31, 0.05, 0.001)));

    const Calc t = twitter_like(), c = chat_app(), v = video_site();
    const std::vector<std::pair<double, double>> by_hand = {
        {t["avg read QPS"], 2e9 / 86'400},
        {t["storage/year (x3 replicas)"], (100e6 * 300 + 100e6 * 0.2 * 1e6) * 365 * 3},
        {c["storage/year (x3 replicas)"], 20e9 * 200 * 365 * 3},
        {v["avg concurrent streams"], 1e9 / 24},
        {v["avg egress"], 1e9 / 24 * 2.5e6 / 8}};
    ok = std::all_of(by_hand.begin(), by_hand.end(), [](const auto& x) { return rel(x.first, x.second) < 1e-12; });
    checks.report("worked examples == hand arithmetic", ok,
                  f("Twitter-like read QPS {:,.0f}, chat storage {}/yr, video egress {}", t["avg read QPS"],
                    human_bytes(c["storage/year (x3 replicas)"]), human_bits(v["avg egress"])));
}

// ---------------------------------------------------------------- 2. queueing

void check_queues(Checks& checks) {
    checks.section("2. Queueing: simulation vs closed forms");
    struct Queue {
        int c;
        Dist arrival, service;
    };
    double worst = 0;
    for (const Queue& q : {Queue{1, exponential(1.25), exponential(1.0)},
                           Queue{3, erlang(0.4, 2), lognormal(1.0, 1.5)},
                           Queue{2, deterministic(0.6), hyperexp(1.0, 2.0)}}) {
        const Traffic t = generate(q.arrival, q.service, 20'000, q.c);
        const std::vector<double> waits = fcfs_waits(t, q.c);
        const EventLog run = event_sim(t, q.c);
        for (std::size_t i = 0; i < waits.size(); ++i)
            worst = std::max(worst, std::fabs(waits[i] - (run.start[i] - t.arrivals[i])));
    }
    checks.report("fast FCFS recursion == discrete-event simulator", worst < 1e-9,
                  f("M/M/1, E2/LN/3, D/H2/2; 20k customers each; max |diff| {:.1e}", worst));

    std::vector<std::string> means, p99s;
    bool ok_mean = true, ok_p99 = true;
    const std::vector<std::pair<double, int>> loads = {{0.5, 60'000}, {0.7, 100'000}, {0.8, 150'000}};
    for (const auto& [rho, customers] : loads) {
        const FcfsStats sim = fcfs_sim(exponential(1 / rho), exponential(1.0), 1, customers, 11);
        const MM1 exact = mm1(rho, 1.0);
        ok_mean &= rel(sim.wait.mean, exact.Wq) < 0.05;
        ok_p99 &= rel(sim.sojourn.p99, exact.p99_W) < 0.05;
        means.push_back(f("rho {}: Wq {:.2f} vs {:.2f}", rho, sim.wait.mean, exact.Wq));
        p99s.push_back(f("rho {}: p99 {:.1f} vs {:.1f}", rho, sim.sojourn.p99, exact.p99_W));
    }
    checks.report("M/M/1 mean wait == rho/(mu - lambda) within 5%", ok_mean, join(means, "; "));
    checks.report("M/M/1 p99 sojourn == ln(100)/(mu - lambda) within 5%", ok_p99, join(p99s, "; "));

    const FcfsStats four = fcfs_sim(exponential(1 / 3.2), exponential(1.0), 4, 100'000, 21);
    const double wq = mmc_wq(3.2, 1.0, 4), p_wait = erlang_c(4, 3.2);
    checks.report("M/M/4 at rho 0.8: mean wait and P(wait) == Erlang C",
                  rel(four.wait.mean, wq) < 0.05 && std::fabs(four.p_wait - p_wait) < 0.02,
                  f("Wq {:.3f} vs {:.3f}, P(wait) {:.3f} vs {:.3f}", four.wait.mean, wq, four.p_wait, p_wait));

    // The same seed gives both queues the same arrival stream (common random numbers).
    const double md1 = fcfs_sim(exponential(1.25), deterministic(1.0), 1, 150'000, 31).wait.mean;
    const double mm = fcfs_sim(exponential(1.25), exponential(1.0), 1, 150'000, 31).wait.mean;
    checks.report("M/D/1 wait == half of M/M/1 (Pollaczek-Khinchine)",
                  std::fabs(md1 / mm - 0.5) < 0.03 && rel(md1, mg1_wq(0.8, 1.0, 0.0)) < 0.05,
                  f("rho 0.8: M/D/1 {:.2f}, M/M/1 {:.2f}, ratio {:.3f}", md1, mm, md1 / mm));

    const double uneven = fcfs_sim(exponential(1 / 0.7), hyperexp(1.0, 2.0), 1, 200'000, 41).wait.mean;
    checks.report("M/G/1 with service cv = 2 == P-K formula within 7%", rel(uneven, mg1_wq(0.7, 1, 2)) < 0.07,
                  f("rho 0.7: Wq {:.2f} vs {:.2f} (2.5x the M/M/1 wait)", uneven, mg1_wq(0.7, 1, 2)));

    bool ok = true;
    std::vector<std::string> rows;
    for (const Queue& q : {Queue{1, erlang(1 / 0.9, 4), lognormal(1.0, 0.5)},
                           Queue{1, hyperexp(1 / 0.9, 1.5), exponential(1.0)}}) {
        const double ca = q.arrival.cv, cs = q.service.cv;
        const double sim = fcfs_sim(q.arrival, q.service, 1, 100'000, 51).wait.mean;
        const double kingman = kingman_wq(0.9, 1.0, ca, cs);
        ok &= rel(sim, kingman) < 0.15;
        rows.push_back(f("ca {} cs {}: {:.2f} vs {:.2f}", ca, cs, sim, kingman));
    }
    checks.report("G/G/1 at rho 0.9 == Kingman's approximation within 15%", ok, join(rows, "; "));

    const double separate = fcfs_sim(exponential(1.25), exponential(1.0), 1, 80'000, 61).wait.mean;
    const double pooled = fcfs_sim(exponential(1.25 / 8), exponential(1.0), 8, 80'000, 61).wait.mean;
    const double formula = mmc_wq(6.4, 1.0, 8);
    checks.report("pooling: one M/M/8 waits >10x less than 8 separate M/M/1 at the same rho",
                  separate / pooled > 10 && rel(pooled, formula) < 0.08,
                  f("rho 0.8: separate {:.2f}, pooled {:.3f} (formula {:.3f})", separate, pooled, formula));

    const double lam = max_load_for_slo(8, 1.0, 2.0, 0.99);
    const double p99 = fcfs_sim(exponential(1 / lam), exponential(1.0), 8, 120'000, 71).wait.p99;
    checks.report("max_load_for_slo(): simulated p99 queueing delay == the SLO at that load", rel(p99, 2.0) < 0.10,
                  f("8 servers, p99 wait <= 2 x E[S] -> max util {:.1%}, sim p99 {:.2f}", lam / 8, p99));
}

// ---------------------------------------------------------------- 3. Little's law

void check_little(Checks& checks) {
    checks.section("3. Little's law");
    struct Queue {
        int c;
        Dist arrival, service;
        Discipline order;
    };
    double worst = 0;
    std::vector<std::string> measured;
    for (const Queue& q : {Queue{1, exponential(1.25), exponential(1.0), Discipline::Fifo},
                           Queue{1, exponential(1.25), exponential(1.0), Discipline::Lifo},
                           Queue{3, deterministic(0.4), lognormal(1.0, 2.0), Discipline::Fifo},
                           Queue{4, hyperexp(0.3, 2.0), erlang(1.0, 3), Discipline::Lifo}}) {
        const LittlesLaw r = littles_law(generate(q.arrival, q.service, 20'000, q.c * 7), q.c, q.order);
        worst = std::max({worst, rel(r.L, r.lamW), rel(r.Lq, r.lamWq)});
        measured.push_back(f("L {:.2f}", r.L));
    }
    checks.report("L == lambda W and Lq == lambda Wq in every simulation", worst < 1e-9,
                  f("M/M/1 fifo+lifo, D/LN/3, H2/E3/4 lifo: {}, max rel err {:.0e}", join(measured, ", "), worst));

    const Traffic t = generate(exponential(1.25), exponential(1.0), 50'000, 81);
    const LittlesLaw fifo = littles_law(t, 1, Discipline::Fifo), lifo = littles_law(t, 1, Discipline::Lifo);
    checks.report("LIFO: same mean (and L) as FIFO, much worse p99",
                  rel(lifo.W, fifo.W) < 0.03 && lifo.p99 > 2 * fifo.p99,
                  f("W {:.2f} vs {:.2f}; p99 {:.1f} vs {:.1f}", fifo.W, lifo.W, fifo.p99, lifo.p99));
}

// ---------------------------------------------------------------- 4. tail latency

void check_tail(Checks& checks) {
    checks.section("4. Tail latency: fan-out and hedging");
    bool ok = true;
    std::vector<std::string> rows;
    for (const int n : {1, 10, 100}) {
        const std::vector<double> latency = fanout_sim({.p_slow = 0.01}, n, 3'000, n);
        const double slow = std::count_if(latency.begin(), latency.end(), [](double ms) { return ms > 300; }) / 3'000.0;
        ok &= std::fabs(slow - p_any_slow(0.01, n)) < 0.025;
        rows.push_back(f("n={}: {:.1%} vs {:.1%}", n, slow, p_any_slow(0.01, n)));
    }
    checks.report("P(fan-out hits a slow leaf) == 1 - (1 - p)^n", ok, join(rows, "; "));

    ok = true;
    rows.clear();
    const Leaf no_slow_mode{.p_slow = 0};
    for (const int n : {10, 50}) {
        const double sim = percentile(fanout_sim(no_slow_mode, n, 4'000, 100 + n), 99);
        const auto leaf_quantile = [&](double q) { return lognormal_quantile(no_slow_mode.body, q); };
        const double exact = fanout_quantile(leaf_quantile, n, 0.99);
        ok &= rel(sim, exact) < 0.06;
        rows.push_back(f("n={}: {:.1f} vs {:.1f} ms", n, sim, exact));
    }
    checks.report("p99 of max over n leaves == leaf quantile at 0.99^(1/n)", ok, join(rows, "; "));

    const Leaf leaf{.p_slow = 0.02};
    const std::vector<double> base = hedged_sim(leaf, NEVER, 60'000, 9).latency;
    const HedgedRun hedged = hedged_sim(leaf, percentile(base, 95), 60'000, 9);
    const double before = percentile(base, 99), after = percentile(hedged.latency, 99);
    checks.report("hedging at the p95 delay: ~5% extra requests, p99 cut by >10x",
                  std::fabs(hedged.extra - 0.05) < 0.005 && before / after > 10,
                  f("p99 {:.0f} -> {:.1f} ms, extra {:.1%}", before, after, hedged.extra));

    const Dist service = lognormal(1.0, 2.0);
    const ClusterStats low = cluster_sim(20, 0.3, service, 20'000, 3);
    const ClusterStats low_hedged = cluster_sim(20, 0.3, service, 20'000, 3, {.hedge_delay = low.p95});
    checks.report("cluster with queues: hedging helps at 30% load", low_hedged.p99 < 0.7 * low.p99,
                  f("p99 {:.1f} -> {:.1f} ms, +{:.1%} load", low.p99, low_hedged.p99, low_hedged.extra));

    const ClusterStats high = cluster_sim(20, 0.85, service, 50'000, 3);
    ClusterOptions options{.hedge_delay = high.p95, .windows = 10};
    const ClusterStats storm = cluster_sim(20, 0.85, service, 50'000, 3, options);
    options.budget = 0.05;
    const ClusterStats capped = cluster_sim(20, 0.85, service, 50'000, 3, options);
    const auto growth = [](const ClusterStats& s) { return s.window_mean.back() / s.window_mean[1]; };
    const double rho_eff = storm.window_rho_eff.back();
    checks.report("negative control: unbudgeted hedging at 85% load is unstable (rho_eff > 1, the backlog grows for "
                  "the whole run)",
                  rho_eff > 1 && growth(storm) > 5,
                  f("last-tenth rho_eff = 0.85 x {:.2f} = {:.2f}; mean latency {:.0f} -> {:,.0f} ms from the 2nd to "
                    "the 10th tenth (x{:.0f})",
                    rho_eff / 0.85, rho_eff, storm.window_mean[1], storm.window_mean.back(), growth(storm)));
    checks.report("...and a 5% hedge budget keeps it stable",
                  capped.extra <= 0.051 && capped.window_rho_eff.back() < 1 && growth(capped) < 2 &&
                      capped.p99 < 2 * high.p99,
                  f("run-average rho_eff {:.2f}, latency x{:.1f} over the run, p99 {:.0f} ms vs {:.0f} without "
                    "hedging, +{:.1%} load",
                    capped.rho_eff, growth(capped), capped.p99, high.p99, capped.extra));

    const double truth = before;  // the p99 of the 60,000 calls above plays the fresh traffic
    const std::vector<double> sample = hedged_sim(leaf, NEVER, 20'000, 10).latency;
    const double empirical = percentile(sample, 99);
    const double from_mean = naive_p99_from_mean(sample), from_normal = normal_p99(sample);
    checks.report("empirical p99 from a 20k sample predicts p99 of fresh traffic within 20%",
                  rel(empirical, truth) < 0.2, f("{:.0f} vs {:.0f} ms", empirical, truth));
    checks.report("negative control: 'p99 ~ mean' and 'mean + 2.33 sd' fail the same test",
                  rel(from_mean, truth) > 0.2 && rel(from_normal, truth) > 0.2,
                  f("mean says {:.0f} ms ({:.0f}x too low), normal says {:.0f} ms", from_mean, truth / from_mean,
                    from_normal));
}

// ---------------------------------------------------------------- 5. availability and durability

/// A random block diagram that uses every name exactly once: cut the list of names into 2 to 4
/// pieces, make a diagram of each piece, and join them in series, in parallel or as a quorum.
Block random_diagram(Random& rng, const std::vector<std::string>& names) {
    if (names.size() == 1) return names[0];
    const i64 n = static_cast<i64>(names.size()), pieces = rng.randint(2, std::min<i64>(4, n));
    std::vector<i64> cuts = {0, n};
    for (const i64 i : rng.sample_indices(n - 1, pieces - 1)) cuts.push_back(i + 1);
    std::sort(cuts.begin(), cuts.end());
    std::vector<Block> parts;
    for (i64 k = 0; k < pieces; ++k)
        parts.push_back(random_diagram(rng, {names.begin() + cuts[k], names.begin() + cuts[k + 1]}));
    const char kind = rng.choice("SPK");
    if (kind == 'S') return in_series(parts);
    if (kind == 'P') return in_parallel(parts);
    return quorum(static_cast<int>(rng.randint(1, pieces)), parts);
}
std::vector<std::string> component_names(i64 n) {
    std::vector<std::string> names;
    for (i64 i = 0; i < n; ++i) names.push_back(f("c{}", i));
    return names;
}

void check_availability(Checks& checks) {
    checks.section("5. Availability and durability");
    Random rng(5);
    double worst = 0;
    for (int i = 0; i < 200; ++i) {
        const std::vector<std::string> names = component_names(rng.randint(2, 8));
        const Block diagram = random_diagram(rng, names);
        Availabilities a;
        for (const std::string& name : names) a[name] = rng.uniform(0.9, 0.9999);
        worst = std::max(worst, std::fabs(availability(diagram, a) - brute_force(diagram, a)));
    }
    checks.report("series/parallel/k-of-n composition == brute force over all 2^n states", worst < 1e-12,
                  f("200 random block diagrams, 2-8 components, max |diff| {:.1e}", worst));

    const Block shared = in_parallel({in_series({"app1", "db"}), in_series({"app2", "db"})});
    const Availabilities a = {{"app1", 0.99}, {"app2", 0.99}, {"db", 0.999}};
    const double claimed = availability(shared, a), truth = brute_force(shared, a);
    const double ratio = (1 - truth) / (1 - claimed);
    checks.report("negative control: shared DB behind 2 app replicas breaks the formula", ratio > 5,
                  f("formula {:.4%}, truth {:.4%}: unavailability {:.0f}x higher than claimed", claimed, truth, ratio));

    bool ok = true;
    for (int n = 1; n < 8; ++n)
        for (int k = 1; k <= n; ++k) {
            Availabilities same;
            std::vector<Block> parts;
            for (const std::string& name : component_names(n)) {
                same[name] = 0.97;
                parts.push_back(name);
            }
            ok &= std::fabs(k_of_n(k, n, 0.97) - brute_force(quorum(k, parts), same)) < 1e-12;
        }
    checks.report("k_of_n() == brute force (n = 1..7, all k)", ok, f("2-of-3 at 99%: {:.4%}", k_of_n(2, 3, 0.99)));

    const double up = simulate_uptime(100, 1, 2e5, 6);
    checks.report("renewal simulation uptime == MTTF / (MTTF + MTTR)", std::fabs(up - steady_state(100, 1)) < 0.001,
                  f("MTTF 100 h, MTTR 1 h: {:.4%} vs {:.4%}", up, steady_state(100, 1)));

    const double exact = mttdl_exact(3, 5, 1), sim = simulate_mttdl(3, 5, 1, 5'000, 7);
    checks.report("MTTDL: absorbing Markov chain == Monte Carlo", rel(sim, exact) < 0.05,
                  f("r=3, MTTF 5, MTTR 1 (accelerated): {:.1f} vs {:.1f}", exact, sim));
    const double mttf = HOURS_PER_YEAR / 0.02;
    const double mttdl = mttdl_exact(3, mttf, 24), approx = mttdl_approx(3, mttf, 24);
    checks.report("MTTDL ~ MTTF^3 / (3 MTTR^2) when MTTF >> MTTR", rel(approx, mttdl) < 0.01,
                  f("AFR 2%, MTTR 24 h: {:.3g} vs {:.3g} years, annual loss {:.1e}", mttdl / HOURS_PER_YEAR,
                    approx / HOURS_PER_YEAR, annual_loss_probability(mttdl)));

    ok = true;
    std::vector<std::string> rows;
    const auto compare = [&](const std::string& name, double simulated, double formula) {
        ok &= std::fabs(simulated - formula) < 0.03;
        rows.push_back(f("{}: {:.3f} vs {:.3f}", name, simulated, formula));
    };
    for (const int chunks : {50, 300})
        compare(f("{} chunks", chunks), simulate_placement_loss(30, chunks, 3, 5, 2'000, 8),
                p_loss_random(30, chunks, 3, 5));
    compare("copysets", simulate_placement_loss(30, 0, 3, 5, 2'000, 8, true), p_loss_copysets(30, 3, 5));
    checks.report("P(data loss | 5 of 30 nodes fail): formula == simulation", ok, join(rows, "; "));
}

int main() {
    Checks checks("Estimation");
    check_units(checks);
    check_queues(checks);
    check_little(checks);
    check_tail(checks);
    check_availability(checks);
    return checks.finish();
}
