/// Draw the pictures of estimation/README.md (saved to estimation/images/) from this folder's own
/// code: simulations and the closed forms they verify. Every run draws the same pictures.
///
///     ./run estimation/make_figures
#include "common/plot.hpp"
#include "common/text.hpp"
#include "estimation/availability.hpp"
#include "estimation/estimate.hpp"
#include "estimation/queue_sim.hpp"
#include "estimation/tail.hpp"

using namespace estimation;
using namespace lab::plot;

const std::string BLUE = "#1f77b4", ORANGE = "#e8710a", GREEN = "#2a9134", RED = "#d62728", PURPLE = "#7b52ab";
const std::string GREY = "#777777";

void save(Figure& fig, const std::string& name) { fig.save("estimation/images/" + name + ".svg"); }

/// fn at every x: the heights of a curve.
template <class F> Vec at_each(const Vec& xs, F fn) {
    Vec ys;
    for (const double x : xs) ys.push_back(fn(x));
    return ys;
}
/// Tick labels without powers of ten: 0.001, 1, 1,000.
std::string plain(double v) { return v >= 1 ? f("{:,.0f}", v) : f("{:g}", v); }
/// 0.2 -> "20%". Adding 0 turns a rounded -0 into 0.
std::string percent(double v) { return f("{:.0f}%", std::round(100 * v) + 0.0); }

// ---------------------------------------------------------------- 1. latency numbers

void draw_latencies(Axes& ax, std::vector<Latency> table, const std::string& name, const std::string& bar_color) {
    std::reverse(table.begin(), table.end());  // bars are drawn from the bottom up
    std::vector<std::string> names;
    Vec ns;
    for (const Latency& l : table) {
        names.push_back(replace_all(replace_all(l.operation, "<->", "↔"), "->", "→"));
        ns.push_back(l.ns);
    }
    ax.barh(names, ns, 0.72, color(bar_color));
    for (std::size_t i = 0; i < ns.size(); ++i) {
        const std::string value = replace_all(human_time(ns[i] * 1e-9), " us", " µs");
        ax.text(ns[i] * 1.5, static_cast<double>(i), value, va("center"), fontsize(9.5));
    }
    ax.set_xscale("log").set_xlim(0.2, 1e10).grid(true, "x");
    ax.set_xticks({1, 1e3, 1e6, 1e9}, {"1 ns", "1 µs", "1 ms", "1 s"});
    ax.set_xlabel("latency (log scale: each line is 1,000 × the last)").set_title(name);
}

void latency_numbers() {
    Figure fig(13, 5.8);
    const auto ax = fig.subplots(1, 2);
    draw_latencies(*ax[0], LATENCY_CLASSIC, "Classic numbers (~2010)", BLUE);
    draw_latencies(*ax[1], LATENCY_MODERN, "2020s, order of magnitude", ORANGE);
    save(fig, "latency_numbers");
}

// ---------------------------------------------------------------- 2. the hockey stick

void hockey_stick() {
    const Vec rhos = linspace(0.05, 0.97, 200).vec(), points = {0.1, 0.3, 0.5, 0.6, 0.7, 0.8, 0.85, 0.9, 0.95};
    Vec mean, p50, p99;
    for (const double rho : points) {
        const Summary s = fcfs_sim(exponential(1 / rho), exponential(1.0), 1, 150'000, 3).sojourn;
        mean.push_back(s.mean);
        p50.push_back(s.p50);
        p99.push_back(s.p99);
    }
    const auto over_idle = [&](double top) { return at_each(rhos, [&](double rho) { return top / (1 - rho); }); };

    Figure fig(10, 5.6);
    Axes& ax = fig.axes();
    ax.axvspan(0.8, 1.0, color("#fdeaea"));
    ax.text(0.815, 0.36, "the knee:\nsmall load changes,\nhuge latency changes", va("bottom"), fontsize(10.5));
    ax.plot(rhos, over_idle(std::log(100)), color(RED), lw(2), label("p99, formula ln 100 / (1 − ρ)"));
    ax.plot(rhos, over_idle(1), color(BLUE), lw(2), label("mean, formula 1 / (1 − ρ)"));
    ax.plot(rhos, over_idle(std::log(2)), color(GREEN), lw(2), label("p50, formula ln 2 / (1 − ρ)"));
    ax.scatter(points, p99, color(RED), marker("^"), ms(7), zorder(3), label("simulated p99 (150k customers)"));
    ax.scatter(points, mean, color(BLUE), ms(7), zorder(3), label("simulated mean"));
    ax.scatter(points, p50, color(GREEN), marker("s"), ms(6), zorder(3), label("simulated p50"));
    for (const double rho : {0.5, 0.8, 0.9, 0.95}) {
        const double times = 1 / (1 - rho);
        ax.text(rho - 0.008, times * 1.18, f("{:.0f}×", times), color(BLUE), bold(), ha("right"), va("bottom"));
    }
    ax.set_yscale("log").set_ylim(0.3, 200).set_xlim(0, 1).xformat(percent).yformat(plain).grid();
    ax.set_xlabel("utilization ρ = λ / μ").set_ylabel("time in system / mean service time (log scale)");
    ax.set_title("M/M/1: latency vs utilization (the hockey stick)").legend(loc("upper left"));
    save(fig, "hockey_stick");
}

// ---------------------------------------------------------------- 3. pooling

void pooling() {
    Figure fig(13, 5.4);
    const auto axes = fig.subplots(1, 2);

    Axes& wait = *axes[0];
    const Vec rhos = linspace(0.05, 0.97, 120).vec(), points = {0.5, 0.7, 0.8, 0.9};
    const auto pool = [&](int c, const std::string& col) {
        wait.plot(rhos, at_each(rhos, [&](double rho) { return mmc_wq(rho * c, 1.0, c); }), color(col), lw(2),
                  label(f("one queue, {} server{} (Erlang C)", c, c > 1 ? "s" : "")));
    };
    pool(1, RED);
    pool(2, ORANGE);
    pool(4, GREEN);
    pool(16, BLUE);
    pool(64, PURPLE);
    const auto simulated = [](double rho) {
        return fcfs_sim(exponential(1 / (4 * rho)), exponential(1.0), 4, 100'000, 5).wait.mean;
    };
    wait.scatter(points, at_each(points, simulated), color(GREEN), ms(7), zorder(3), label("simulated M/M/4"));
    wait.set_yscale("log").set_ylim(1e-3, 100).xformat(percent).yformat(plain).grid().legend(loc("upper left"));
    wait.set_xlabel("utilization per server").set_ylabel("mean wait / mean service time (log scale)");
    wait.set_title("Pooling: same utilization, one shared queue");

    Axes& limit = *axes[1];
    const std::vector<int> servers = {1, 2, 4, 8, 16, 32, 64, 128, 256};
    const auto slo = [&](double longest_wait, const std::string& col) {
        Vec utilization;
        for (const int c : servers) utilization.push_back(max_load_for_slo(c, 1.0, longest_wait, 0.99) / c);
        limit.plot(servers, utilization, "o-", color(col), lw(2),
                   label(f("p99 wait ≤ {:g} × service time", longest_wait)));
    };
    slo(10, BLUE);
    slo(5, GREEN);
    slo(2, ORANGE);
    slo(1, RED);
    limit.set_xscale("log", 2).set_ylim(0, 1.02).yformat(percent).grid().legend(loc("lower right"));
    limit.set_xticks(to_vec(servers), {"1", "2", "4", "8", "16", "32", "64", "128", "256"});
    limit.set_xlabel("servers sharing one queue (log scale)").set_ylabel("max safe utilization");
    limit.set_title("How hot can you run? (M/M/c, p99 queueing SLO)");
    save(fig, "pooling");
}

// ---------------------------------------------------------------- 4. variability

void kingman() {
    const Vec rhos = linspace(0.05, 0.95, 100).vec(), points = {0.3, 0.5, 0.7, 0.8, 0.9};
    Figure fig(10, 5.6);
    Axes& ax = fig.axes();
    const auto spread = [&](double cv, const std::string& col, const std::string& name) {
        const auto formula = [&](double rho) { return kingman_wq(rho, 1.0, 1.0, cv); };
        const auto simulated = [&](double rho) {
            return fcfs_sim(exponential(1 / rho), with_cv(1.0, cv), 1, 120'000, 7).wait.mean;
        };
        ax.plot(rhos, at_each(rhos, formula), color(col), lw(2), label(name));
        ax.scatter(points, at_each(points, simulated), color(col), ms(7), zorder(3));
    };
    spread(2, RED, "service cv = 2 (a few very long requests)");
    spread(1, ORANGE, "service cv = 1 (exponential)");
    spread(0.5, BLUE, "service cv = 0.5");
    spread(0, GREEN, "service cv = 0 (all requests take the same time)");
    ax.set_yscale("log").set_ylim(0.02, 100).xformat(percent).yformat(plain).grid().legend(loc("upper left"));
    ax.set_xlabel("utilization ρ").set_ylabel("mean wait / mean service time (log scale)");
    ax.set_title("Variance matters: M/G/1 mean wait\n"
                 "lines = Pollaczek-Khinchine formula (Kingman with $c_a$ = 1), dots = simulation");
    save(fig, "kingman");
}

// ---------------------------------------------------------------- 5. fan-out

void fanout() {
    const Leaf leaf{.p_slow = 0.01};
    const std::vector<int> sizes = {1, 5, 20, 50, 100, 300};
    Vec slow, p50, p99;
    for (const int n : sizes) {
        const std::vector<double> latency = fanout_sim(leaf, n, 1'500, n);
        slow.push_back(std::count_if(latency.begin(), latency.end(), [](double ms) { return ms > 300; }) / 1'500.0);
        p50.push_back(percentile(latency, 50));
        p99.push_back(percentile(latency, 99));
    }
    Figure fig(13, 5.4);
    const auto axes = fig.subplots(1, 2);

    Axes& chance = *axes[0];
    const Vec ns = geomspace(1, 1000, 120).vec();
    const auto leaf_slow = [&](double p, const std::string& col) {
        chance.plot(ns, at_each(ns, [&](double n) { return 1 - std::pow(1 - p, n); }), color(col), lw(2),
                    label(f("leaf slow with p = {:g}%", 100 * p)));
    };
    leaf_slow(0.05, RED);
    leaf_slow(0.01, ORANGE);
    leaf_slow(0.001, GREEN);
    chance.scatter(sizes, slow, color(ORANGE), ms(7), zorder(3), label("simulated, p = 1%"));
    chance.set_xscale("log").xformat(plain).yformat(percent).grid().legend(loc("upper left"));
    chance.set_xlabel("fan-out n (leaves per request)");
    chance.set_ylabel("P(request waits for a slow leaf) = $1 - (1 - p)^n$");
    chance.set_title("Fan-out turns a rare slow leaf into a common slow request");

    Axes& latency = *axes[1];
    latency.plot(sizes, p99, "^-", color(ORANGE), lw(2), ms(7), label("request p99"));
    latency.plot(sizes, p50, "o-", color(BLUE), lw(2), ms(7), label("request p50"));
    latency.axhline(leaf.mean(), color(GREY), ls("--"), label(f("leaf mean ({:.0f} ms)", leaf.mean())));
    latency.set_xscale("log").set_yscale("log").xformat(plain).yformat(plain).grid().legend(loc("center left"));
    latency.set_xlabel("fan-out n").set_ylabel("request latency (ms, log scale)");
    latency.set_title("Leaf: ~10 ms body, 1% slow mode at ~1 s");
    save(fig, "fanout");
}

// ---------------------------------------------------------------- 6. hedging

void hedging() {
    Figure fig(13, 5.6);
    const auto axes = fig.subplots(1, 2);

    const Leaf leaf{.p_slow = 0.02};
    const std::vector<double> base = hedged_sim(leaf, NEVER, 60'000, 7).latency;
    const Vec percentiles = {50, 70, 80, 90, 95, 97, 98, 99};
    Vec p99, p999, extra;
    for (const double q : percentiles) {
        const HedgedRun run = hedged_sim(leaf, percentile(base, q), 60'000, 7);
        p99.push_back(percentile(run.latency, 99));
        p999.push_back(percentile(run.latency, 99.9));
        extra.push_back(100 * run.extra);
    }
    Axes& left = *axes[0];
    left.axhline(percentile(base, 99), color(BLUE), ls("--"), label("p99 without hedging"));
    left.plot(percentiles, p999, "s-", color(PURPLE), lw(2), label("p99.9 with hedging"));
    left.plot(percentiles, p99, "o-", color(BLUE), lw(2), label("p99 with hedging"));
    left.set_yscale("log").yformat(plain).grid().legend(loc("upper right"), anchor(0.9, 0.91));
    left.set_xlabel("hedge after this percentile of normal latency").set_ylabel("latency (ms, log scale)");
    left.set_title("Hedged requests, independent replicas (2% slow mode)");
    Axes& right_axis = left.twinx();
    right_axis.plot(percentiles, extra, "D:", color(ORANGE), lw(2), label("extra requests (right axis)"));
    right_axis.set_ylabel("extra requests sent (%)", color(ORANGE));

    const Dist service = lognormal(1.0, 2.0);
    const Vec utils = {0.2, 0.4, 0.6, 0.7, 0.75, 0.8, 0.85, 0.9};
    struct Curve {
        Vec x, y;
        void add(double u, double p) { x.push_back(u), y.push_back(p); }
    } none, stable, storm, capped;
    for (const double u : utils) {
        const ClusterStats plain_run = cluster_sim(20, u, service, 40'000, 3);
        ClusterOptions options{.hedge_delay = plain_run.p95, .windows = 10};
        const ClusterStats hedged = cluster_sim(20, u, service, 40'000, 3, options);
        options.budget = 0.05;
        none.add(u, plain_run.p99);
        (hedged.window_rho_eff.back() > 1 ? storm : stable).add(u, hedged.p99);
        capped.add(u, cluster_sim(20, u, service, 40'000, 3, options).p99);
    }
    Axes& cluster = *axes[1];
    cluster.plot(none.x, none.y, "o-", color(GREY), lw(2), label("no hedging"));
    cluster.plot(stable.x, stable.y, "^-", color(RED), lw(2), ms(7), label("hedge at p95, no budget"));
    cluster.scatter(storm.x, storm.y, marker("x"), ms(9), mew(2), color(RED), zorder(3),
                    label("no budget, UNSTABLE: the value grows with run length"));
    cluster.plot(capped.x, capped.y, "s-", color(GREEN), lw(2), label("hedge at p95, 5% hedge budget"));
    cluster.set_yscale("log").xformat(percent).yformat(plain).grid().legend(loc("upper left"));
    cluster.set_xlabel("cluster utilization (before hedges)").set_ylabel("p99 latency (ms, log scale)");
    cluster.set_title("20 FCFS servers, service cv = 2: hedges are load too");
    save(fig, "hedging");
}

// ---------------------------------------------------------------- 7. the hedge storm

void hedge_storm() {
    Figure fig(13, 5.6);
    const auto axes = fig.subplots(1, 2);
    const Dist service = lognormal(1.0, 2.0);

    Axes& backlog = *axes[0];
    const auto one_run = [&](const ClusterOptions& options, const std::string& col, const std::string& name) {
        const ClusterStats run = cluster_sim(20, 0.85, service, 120'000, 3, options);
        backlog.plot(run.window_end_s, run.window_mean, "o-", ms(4), color(col), lw(2),
                     label(f("{} (run $ρ_{{eff}}$ {:.2f})", name, run.rho_eff)));
    };
    one_run({.hedge_delay = 43.6, .windows = 24}, RED, "hedge at 43.6 ms, no budget");
    one_run({.hedge_delay = 43.6, .budget = 0.05, .windows = 24}, GREEN, "hedge at 43.6 ms, 5% budget");
    one_run({.windows = 24}, GREY, "no hedging");
    backlog.set_yscale("log").set_ylim(5, 30'000).yformat(plain).grid().legend(loc("upper left"));
    backlog.set_xlabel("simulated time (s)").set_ylabel("mean latency per slice of arrivals (ms, log scale)");
    backlog.set_title("85% load, one 120k-request run: the storm is a growing backlog");

    Axes& tipping = *axes[1];
    const Vec utils = {0.55, 0.6, 0.65, 0.7, 0.75, 0.8, 0.85};
    Vec x_free, y_free, x_capped, y_capped;  // without and with a budget, moved apart a little
    for (const double u : utils) {
        const double delay = cluster_sim(20, u, service, 40'000, 1).p95;
        for (const int seed : {1, 2, 3, 4, 5}) {
            ClusterOptions options{.hedge_delay = delay, .windows = 10};
            x_free.push_back(u - 0.004);
            y_free.push_back(cluster_sim(20, u, service, 100'000, seed, options).window_rho_eff.back());
            options.budget = 0.05;
            x_capped.push_back(u + 0.004);
            y_capped.push_back(cluster_sim(20, u, service, 100'000, seed, options).window_rho_eff.back());
        }
    }
    tipping.scatter(x_free, y_free, marker("^"), color(RED), alpha(0.6), ms(7), label("no budget (5 seeds)"));
    tipping.scatter(x_capped, y_capped, marker("s"), color(GREEN), alpha(0.6), ms(7),
                    label("5% hedge budget (5 seeds)"));
    tipping.plot(utils, at_each(utils, [](double u) { return 2 * u; }), ":", color(RED),
                 label("2 × utilization (every request hedged)"));
    tipping.axhline(1.0, color("black"), ls("--"), lw(1.2));
    tipping.text(0.86, 0.985, "above $ρ_{eff}$ = 1 the queue has no steady state", ha("right"), va("top"));
    tipping.set_ylim(0.5, 2.05).xformat(percent).grid().legend(loc("upper left"));
    tipping.set_xlabel("utilization before hedges");
    tipping.set_ylabel("$ρ_{eff}$ = utilization × (1 + hedges per request), last tenth");
    tipping.set_title("Where unbudgeted hedging tips over (100k requests per run)");
    save(fig, "hedge_storm");
}

// ---------------------------------------------------------------- 8. availability

void availability_figure() {
    Figure fig(13, 5.4);
    const auto axes = fig.subplots(1, 2);

    Axes& chain = *axes[0];
    const Vec ns = arange(1, 101).vec();
    const auto dependencies = [&](double a, const std::string& col) {
        const auto hours_down = [&](double n) {
            return downtime(series(Vec(static_cast<std::size_t>(n), a))).year / 3600;
        };
        chain.plot(ns, at_each(ns, hours_down), color(col), lw(2), label(f("each dependency {:g}%", 100 * a)));
    };
    dependencies(0.999, RED);
    dependencies(0.9999, ORANGE);
    dependencies(0.99999, GREEN);
    for (const double target : {0.999, 0.9999}) {
        const double hours = downtime(target).year / 3600;
        chain.axhline(hours, color(GREY), ls(":"), lw(1.2));
        chain.text(100, hours * 1.1, f("{:g}% target = {:.2f} h/year", 100 * target, hours), ha("right"), va("bottom"),
                   fontsize(10), color("#555555"));
    }
    chain.set_yscale("log").set_ylim(0.05, 5000).yformat(plain).grid().legend(loc("upper left"));
    chain.set_xlabel("number of hard dependencies in series");
    chain.set_ylabel("expected downtime of the whole (hours/year, log scale)");
    chain.set_title("Dependencies multiply: A = $a^n$");

    Axes& nines = *axes[1];
    const Vec levels = {0.99, 0.999, 0.9995, 0.9999, 0.99999};
    std::vector<std::string> names;
    Vec minutes;
    for (const double a : levels) {
        const Downtime d = downtime(a);
        const std::string budget = f("{}/year\n{}/month", human_time(d.year), human_time(d.month));
        const double x = static_cast<double>(names.size()), y = d.year / 60;
        nines.text(x, y * 1.15, budget, ha("center"), va("bottom"), fontsize(10));
        names.push_back(f("{:g}%", 100 * a));
        minutes.push_back(y);
    }
    nines.bar(names, minutes, 0.72, color(BLUE));
    nines.set_yscale("log").set_ylim(1, 3e4).yformat(plain).grid(true, "y");
    nines.set_ylabel("allowed downtime per year (minutes, log scale)").set_title("The nines (30-day month)");
    save(fig, "availability");
}

// ---------------------------------------------------------------- 9. durability

void durability() {
    Figure fig(13, 5.4);
    const auto axes = fig.subplots(1, 2);

    Axes& repair = *axes[0];
    const double mttf = HOURS_PER_YEAR / 0.02;
    const Vec mttrs = geomspace(1, 24 * 30, 40).vec();
    const auto replicas = [&](int r, const std::string& col) {
        const auto loss = [&](double mttr) { return annual_loss_probability(mttdl_exact(r, mttf, mttr)); };
        repair.plot(mttrs, at_each(mttrs, loss), color(col), lw(2), label(f("{} replicas", r)));
    };
    replicas(2, RED);
    replicas(3, ORANGE);
    replicas(4, GREEN);
    repair.set_xscale("log").set_yscale("log").grid().legend(loc("upper left"));
    repair.set_xticks({1, 24, 24 * 7, 24 * 30}, {"1 hour", "1 day", "1 week", "30 days"});
    repair.set_xlabel("MTTR: time to re-replicate a lost copy (log scale)");
    repair.set_ylabel("P(lose a replica group) per year (log scale)");
    repair.set_title("Independent failures, AFR 2%: repair speed buys nines");

    Axes& placement = *axes[1];
    const Vec chunks = geomspace(100, 1e9, 80).vec();
    const auto nodes_fail = [&](int failed, const std::string& col) {
        const auto loss = [&](double n) { return p_loss_random(1'000, std::floor(n), 3, failed); };
        placement.plot(chunks, at_each(chunks, loss), color(col), lw(2),
                       label(f("random placement, {} of 1,000 nodes fail", failed)));
        placement.axhline(p_loss_copysets(999, 3, failed), color(col), ls("--"), lw(2),
                          label(f("copysets (333 groups), {} fail", failed)));
    };
    nodes_fail(20, RED);
    nodes_fail(10, ORANGE);
    placement.set_xscale("log").set_yscale("log").set_ylim(1e-6, 3).grid().legend(loc("lower right"));
    placement.set_xlabel("chunks stored (each on 3 nodes)");
    placement.set_ylabel("P(some chunk loses all 3 replicas) (log scale)");
    placement.set_title("Correlated failures: placement decides");
    save(fig, "durability");
}

int main() {
    latency_numbers();
    hockey_stick();
    pooling();
    kingman();
    fanout();
    hedging();
    hedge_storm();
    availability_figure();
    durability();
}
