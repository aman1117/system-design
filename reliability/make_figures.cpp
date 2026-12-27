/// Draws every figure in reliability/README.md from the module's own simulations (reliability/images/):
///
///   retry_jitter          retry waves with and without jitter; calls and completion time
///   goodput_vs_load       congestion collapse: goodput vs offered load, with/without shedding
///   metastable_timeline   a trigger, a retry storm that outlives it, and four mitigations
///   limiter_accuracy      what each rate limiter really lets through in a sliding window
///   distributed_limiter   overshoot vs sync interval for a limit shared by 10 gateways
///   shuffle_sharding      blast radius vs shard size; overlap distribution vs the formula
///   circuit_breaker       a 30-s outage with and without a breaker
///   retry_amplification   success vs load of k attempts; amplification through a call stack
///   hedged_requests       tail latency vs hedge delay and the extra load it costs
///   graceful_shutdown     failed requests per rolling deploy by shutdown policy; preStop sweep
///
///     ./run reliability/make_figures        (about 1 s)
#include <map>
#include <numeric>

#include "common/check.hpp"
#include "common/plot.hpp"
#include "common/text.hpp"
#include "reliability/draining.hpp"
#include "reliability/metastable.hpp"
#include "reliability/rate_limiters.hpp"
#include "reliability/resilience.hpp"
#include "reliability/shuffle_sharding.hpp"

using namespace reliability;
using namespace lab::plot;

const std::string RED = "#d62728", ORANGE = "#ff7f0e", GREEN = "#2ca02c", BLUE = "#1f77b4", PURPLE = "#9467bd",
                  GREY = "#7f7f7f";
const std::map<std::string, std::string> COLORS = {{"none", RED},     {"exponential", ORANGE}, {"full", GREEN},
                                                   {"equal", PURPLE}, {"decorrelated", BLUE},  {"no_retries", GREY},
                                                   {"budget", BLUE},  {"shed", GREEN},         {"lifo", PURPLE}};

void save(Figure& fig, const std::string& name) { fig.save("reliability/images/" + name + ".svg"); }

/// 0, 1, 2, ...: one x position per element.
template <class T> Vec positions(const std::vector<T>& items) {
    Vec x(items.size());
    std::iota(x.begin(), x.end(), 0.0);
    return x;
}

void fig_retry_jitter() {
    Figure fig(13, 4.6);
    const auto ax = fig.subplots(1, 3);
    for (const std::string kind : {"exponential", "full"}) {
        const Contention r = simulate_contention(kind);
        Vec ms, attempts;
        for (int slot = 0; slot < 100; ++slot) {
            ms.push_back(slot * 10);
            attempts.push_back(r.arrivals.count(slot) ? r.arrivals.at(slot) : 0);
            if (kind == "exponential" && slot > 0 && attempts.back() > 0)  // the size of each retry wave
                ax[0]->text(ms.back() + 18, attempts.back(), f("{:.0f}", attempts.back()), fontsize(9.5), color(ORANGE),
                            va("center"));
        }
        ax[0]->step(ms, attempts, where("post"), color(COLORS.at(kind)), lw(1.8),
                    label(kind == "full" ? "full jitter" : "exponential (no jitter)"));
    }
    ax[0]->axhline(5, color("black"), ls(":"), lw(1.2), label("server capacity (5 per slot)"));
    ax[0]->set_xlabel("time since the outage ended (ms)");
    ax[0]->set_ylabel("attempts per 10-ms slot");
    ax[0]->set_title("100 clients retry at once");
    ax[0]->set_ylim(0, std::nullopt);
    ax[0]->legend(loc("upper right"));

    const std::vector<int> clients = {10, 25, 50, 100, 150, 200};
    for (const std::string& kind : BACKOFFS) {
        Vec calls, done;
        for (const int c : clients) {
            const Contention r = simulate_contention(kind, {.clients = c});
            calls.push_back(r.calls);
            done.push_back(std::max(r.done_at, 1e-3));
        }
        // Constant and exponential backoff make exactly the same number of calls: draw one wider.
        const double width = kind == "none" ? 5 : 1.6, opacity = kind == "none" ? 0.45 : 1;
        ax[1]->plot(clients, calls, "o-", color(COLORS.at(kind)), lw(width), alpha(opacity), label(kind));
        ax[2]->plot(clients, done, "o-", color(COLORS.at(kind)), label(kind));
    }
    ax[1]->set_ylabel("total calls (work)");
    ax[1]->set_title("Work: jitter cuts calls, 4x at 200 clients");
    ax[2]->set_ylabel("time until the last client succeeds (s)");
    ax[2]->set_yscale("log");
    ax[2]->set_title("Completion time (cap 10 s)");
    ax[2]->set_ylim(0.005, 500);
    for (const int i : {1, 2})
        ax[i]->set_xlabel("contending clients"), ax[i]->legend(loc(i == 1 ? "upper left" : "lower right"));
    save(fig, "retry_jitter");
}

void fig_goodput() {
    const Vec loads = {20, 40, 60, 80, 90, 100, 110, 120, 150, 200, 250, 300};
    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    Vec ideal;
    for (const double load : loads) ideal.push_back(std::min(load, 100.0));
    ax.plot(loads, ideal, "k:", label("ideal: min(offered, capacity)"));
    const std::map<std::string, std::string> names = {
        {"none", "FIFO (with or without client retries: almost identical)"},
        {"shed", "deadline drop + admission control"},
        {"lifo", "adaptive LIFO"}};
    for (const std::string m : {"none", "shed", "lifo"}) {
        const Vec g = goodput_curve(loads, m);
        ax.plot(loads, g, "o-", color(COLORS.at(m)), label(names.at(m)));
        std::vector<std::string> cells;
        for (std::size_t i = 0; i < g.size(); ++i) cells.push_back(f("{:.0f}:{:.0f}", loads[i], g[i]));
        print("    goodput {}: {}", m, join(cells, ", "));
    }
    ax.axvline(100, color("gray"), lw(0.8));
    ax.set_xlabel("offered load (new requests/s); capacity = 100 req/s, timeout 1 s");
    ax.set_ylabel("goodput (replies within the timeout / s)");
    ax.set_title("Congestion collapse: past capacity, an unprotected server does only useless work");
    ax.legend(loc("center right"));
    save(fig, "goodput_vs_load");
}

void fig_metastable() {
    Figure fig(10.5, 9);
    const auto ax = fig.subplots(3, 1);
    for (Axes* a : ax) a->axvspan(20, 30, color("orange"), alpha(0.2), label("trigger: capacity 40%"));
    for (const std::string& m : MITIGATIONS) {
        const OverloadSeries s = simulate_overload(m);
        const Vec t = positions(s.goodput);
        Vec queue;
        for (const double q : s.queue) queue.push_back(std::max(q, 0.5));  // an empty queue still shows on a log axis
        ax[0]->plot(t, s.goodput, color(COLORS.at(m)), label(m), lw(1.4));
        if (m == "none" || m == "budget" || m == "shed")
            ax[1]->plot(t, s.arrivals, color(COLORS.at(m)), label(m), lw(1.4));
        ax[2]->plot(t, queue, color(COLORS.at(m)), label(m), lw(1.4));
    }
    ax[1]->axhline(100, color("black"), ls(":"), lw(1.2), label("capacity"));
    ax[0]->set_title("Goodput (offered: 70 req/s)");
    ax[0]->set_ylabel("successful replies / s");
    ax[1]->set_title("Attempts reaching the server");
    ax[1]->set_ylabel("attempts / s (new + retries)");
    ax[2]->set_title("Queue length");
    ax[2]->set_ylabel("requests waiting");
    ax[2]->set_yscale("log");
    ax[2]->set_xlabel("time (s)");
    ax[0]->set_ylim(-5, 130);  // headroom for the legends
    ax[1]->set_ylim(0, 400);
    ax[2]->set_ylim(0.35, 300000);
    for (Axes* a : ax) a->set_xlim(0, 120), a->legend(loc("upper center"), ncol(6));
    save(fig, "metastable_timeline");
}

void fig_limiters() {
    const std::vector<Accuracy> rows = accuracy_table();
    const Vec x = positions(rows);
    std::vector<std::string> names;
    Vec allowed, denied;
    for (const Accuracy& r : rows) {
        names.push_back(replace_all(r.limiter, "_", "\n"));
        allowed.push_back(r.false_allow_pct), denied.push_back(r.false_deny_pct);
    }
    Figure fig(13, 4.8);
    const auto ax = fig.subplots(1, 2, {.width_ratios = {3, 2}});
    for (std::size_t i = 0; i < TRACES.size(); ++i) {
        Vec at, worst;
        for (std::size_t k = 0; k < rows.size(); ++k)
            at.push_back(x[k] + (i - 1.5) * 0.2), worst.push_back(rows[k].worst[i]);
        ax[0]->bar(at, worst, 0.2, label(TRACES[i]));
    }
    ax[0]->axhline(1, color("black"), ls(":"), lw(1.2));
    ax[0]->set_xticks(x, names);
    ax[0]->set_ylabel("max admitted in any 1-s window / limit");
    ax[0]->set_ylim(0, 2.4);
    ax[0]->set_title("Same headline policy (100 req/s), different promises");
    ax[0]->legend(ncol(4), loc("upper center"));
    ax[1]->bar(x, allowed, 0.6, label("allowed, exact log would deny"), color(RED));
    ax[1]->bar(x, denied, 0.6, base(allowed), label("denied, exact log would allow"), color(BLUE));
    ax[1]->set_xticks(x, names);
    ax[1]->set_ylim(0, 26);
    ax[1]->set_ylabel("% of requests (bursty trace)");
    ax[1]->set_title("Disagreement with the exact sliding log");
    ax[1]->legend(loc("upper right"));
    save(fig, "limiter_accuracy");
}

void fig_distributed() {
    const Vec syncs = {0.005, 0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1.0};
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);
    const std::vector<std::pair<double, std::string>> demands = {{600, GREEN}, {300, ORANGE}, {150, BLUE}};
    for (const auto& [demand, line] : demands) {
        Vec admitted, predicted, round_trips;
        for (const double s : syncs) {
            const DistributedRun r = simulate_distributed("sync", 10, 100, demand, 30.0, Random(7), s);
            admitted.push_back(std::accumulate(r.admitted.begin(), r.admitted.end(), 0.0) / 30 / 100);
            predicted.push_back(std::min(demand / 100, 1 + demand * s / 100));
            round_trips.push_back(static_cast<double>(r.round_trips) / 30);
        }
        ax[0]->plot(syncs, admitted, "o-", color(line), label(f("local + sync, demand {:.0f}/s", demand)));
        ax[0]->plot(syncs, predicted, ":", color(line), lw(1.4));
        if (demand == 300) ax[1]->plot(syncs, round_trips, "o-", color(GREEN), label("local + sync (10 nodes)"));
    }
    ax[0]->axhline(1, color("black"), lw(1.2), label("central counter (exact)"));
    ax[0]->set_ylabel("admitted / limit (limit 100 req/s)");
    ax[0]->set_title("Overshoot ~ 1 + demand x S / limit (dotted)");
    ax[1]->axhline(300, color(RED), ls("--"), label("central counter (demand 300/s)"));
    ax[1]->set_yscale("log");
    ax[1]->set_ylabel("round trips to the shared store / s");
    ax[1]->set_title("Coordination cost");
    for (Axes* a : ax) a->set_xscale("log"), a->set_xlabel("sync interval S (s)"), a->legend();
    save(fig, "distributed_limiter");
}

void fig_shuffle() {
    const int n = 100;
    Vec ks, all, cells, shuffled, degraded;
    for (int k = 1; k <= 10; ++k) {
        ks.push_back(k);
        all.push_back(1);
        cells.push_back(static_cast<double>(k) / n);
        shuffled.push_back(p_full_overlap(n, k));
        degraded.push_back(1 - overlap_pmf(n, k)[0]);
    }
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(ks, all, "s-", color(RED), label("no sharding: all down"));
    ax[0]->plot(ks, degraded, "--", color(GREEN), label("shuffle shards: degraded (≥ 1 worker lost)"));
    ax[0]->plot(ks, cells, "o-", color(ORANGE), label("cells of k: k/n down"));
    ax[0]->plot(ks, shuffled, "o-", color(GREEN), label("shuffle shards: 1/C(n,k) down"));
    const std::vector<int> some = {2, 5, 10};
    Vec simulated;
    for (const int k : some) simulated.push_back(simulate_blast_radius("cells", n, k, 2000, 10).down);
    ax[0]->plot(some, simulated, "kx", ms(9), mew(1.8), label("simulated (cells)"));
    ax[0]->set_yscale("log");
    ax[0]->set_xlabel("shard size k (workers per customer), n = 100 workers");
    ax[0]->set_ylabel("fraction of other customers affected");
    ax[0]->set_title("Blast radius of one poison customer");
    ax[0]->legend(loc("lower left"));

    const int k = 5;
    const Vec formula = overlap_pmf(n, k), pairs = overlap_histogram(n, k, 200000);
    Vec left, right;
    for (int m = 0; m <= k; ++m) left.push_back(m - 0.2), right.push_back(m + 0.2);
    ax[1]->bar(left, formula, 0.4, label("formula C(k,m)C(n−k,k−m)/C(n,k)"));
    ax[1]->bar(right, pairs, 0.4, label("200,000 random pairs"));
    for (int m = 0; m <= k; ++m)
        if (pairs[m] == 0)
            ax[1]->text(m + 0.2, 1.5e-9, "none\nseen", ha("center"), va("bottom"), fontsize(9), color(ORANGE));
    ax[1]->set_yscale("log");
    ax[1]->set_ylim(1e-9, 2);
    ax[1]->set_xlabel("workers shared with another customer (n = 100, k = 5)");
    ax[1]->set_ylabel("probability");
    ax[1]->set_title("Overlap of two shuffle shards");
    ax[1]->legend(loc("upper right"));
    save(fig, "shuffle_sharding");
}

void fig_breaker() {
    const BreakerRun off = simulate_breaker(false), on = simulate_breaker(true);
    const Vec t = positions(off.sent);
    Figure fig(11, 6.4);
    const auto ax = fig.subplots(2, 1);
    for (Axes* a : ax) a->axvspan(20, 50, color("orange"), alpha(0.15), label("dependency hangs"));
    ax[0]->plot(t, off.sent, color(RED), label("no breaker"));
    ax[0]->plot(t, on.sent, color(GREEN), label("with breaker"));
    ax[1]->plot(t, off.busy, color(RED), label("no breaker"));
    ax[1]->plot(t, on.busy, color(GREEN), label("with breaker"));
    std::map<BreakerState, std::pair<std::string, std::string>> looks = {
        {BreakerState::Open, {RED, "breaker opens"}},
        {BreakerState::HalfOpen, {ORANGE, "half-open: 3 probes"}},
        {BreakerState::Closed, {GREEN, "breaker closes"}}};
    for (const auto& move : on.transitions) {
        auto& [line, text] = looks.at(move.to);
        for (Axes* a : ax) a->axvline(move.t, color(line), lw(1), ls("--"), label(a == ax[0] ? text : ""));
        text = "";  // one legend entry per kind of transition
    }
    ax[0]->set_ylabel("calls sent / s");
    ax[0]->set_title("Calls to the dependency (50 req/s, 1 s timeout; breaker: 50% of last 20, open 5 s, 3 probes)",
                     fontsize(12));
    ax[0]->set_ylim(-3, 100);
    ax[0]->legend(loc("upper right"), ncol(2));
    ax[1]->set_ylabel("caller thread-seconds / s");
    ax[1]->set_xlabel("time (s)");
    ax[1]->set_title("Threads the caller ties up waiting (≈ concurrency by Little's law)", fontsize(12));
    ax[1]->legend(loc("upper right"));
    for (Axes* a : ax) a->set_xlim(0, 90);
    save(fig, "circuit_breaker");
}

void fig_amplification() {
    Figure fig(13, 4.6);
    const auto ax = fig.subplots(1, 3);
    const Vec p = linspace(0.0, 0.9, 91).vec();
    for (const int k : {1, 2, 3, 4}) {
        Vec success, load;
        for (const double x : p) success.push_back(retry_math(x, k).success), load.push_back(retry_math(x, k).load);
        const std::string name = f("k = {} attempt{}", k, k > 1 ? "s" : "");
        ax[0]->plot(p, success, label(name));
        ax[1]->plot(p, load, label(name));
    }
    ax[0]->set_ylabel("P(success) = $1 - p^k$");
    ax[0]->set_title("Retries buy availability...");
    ax[0]->legend(loc("lower left"));
    ax[1]->set_ylabel("attempts per request = $(1 - p^k)/(1 - p)$");
    ax[1]->set_title("...with load, worst exactly when overloaded");
    ax[1]->legend(loc("upper left"));
    for (const int i : {0, 1}) ax[i]->set_xlabel("p = probability an attempt fails (independent)");

    const std::vector<int> depths = {1, 2, 3, 4, 5};
    const auto curve = [&](int attempts, const StackOptions& o) {
        Vec y;
        for (const int d : depths) y.push_back(stack_amplification(d, attempts, o));
        return y;
    };
    ax[2]->plot(depths, curve(3, {.requests = 50}), "o-", color(RED), label("3 attempts per layer (3^depth)"));
    ax[2]->plot(depths, curve(2, {.requests = 50}), "o-", color(ORANGE), label("2 attempts per layer (2^depth)"));
    ax[2]->plot(depths, curve(3, {.requests = 50, .edge_only = true}), "s--", color(BLUE),
                label("3 attempts at the edge only"));
    ax[2]->plot(depths, curve(3, {.budget = 0.1}), "o-", color(GREEN), label("3 attempts + 10% budget per layer"));
    ax[2]->set_yscale("log");
    ax[2]->set_ylim(0.9, 1500);
    ax[2]->set_xticks(to_vec(depths));
    ax[2]->set_xlabel("depth of the call stack");
    ax[2]->set_ylabel("calls reaching the failing layer per request");
    ax[2]->set_title("Amplification when the bottom is down");
    ax[2]->legend(loc("upper left"));
    save(fig, "retry_amplification");
}

void fig_hedging() {
    const std::vector<double> plain = simulate_hedging().latencies;
    const double p95 = percentile(plain, 95);
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);
    for (const std::optional<double>& delay : std::vector<std::optional<double>>{std::nullopt, p95, 0.05}) {
        const HedgingRun r = simulate_hedging(delay);
        std::string name = "no hedging";
        if (delay)
            name = f("hedge at {}{:.0f} ms (+{:.1f}% load)", *delay == p95 ? "p95 = " : "", *delay * 1000,
                     r.extra_load * 100);
        std::vector<double> sorted = r.latencies;
        std::sort(sorted.begin(), sorted.end());
        const auto count = static_cast<double>(sorted.size());
        Vec ms, slower;  // share of the requests that take longer than x
        for (std::size_t i = 0; i < sorted.size(); ++i)
            ms.push_back(sorted[i] * 1000), slower.push_back(1 - static_cast<double>(i) / count);
        ax[0]->plot(ms, slower, label(name), lw(1.8));
    }
    ax[0]->set_xscale("log");
    ax[0]->set_yscale("log");
    ax[0]->set_xlabel("latency x (ms)");
    ax[0]->set_ylabel("P(latency > x)");
    ax[0]->set_title("Latency tail (2% of calls hit a 100-500 ms hiccup)");
    ax[0]->legend(loc("upper right"));

    const Vec delays = {12, 15, 20, 30, 50, 100, 200, 400};
    Vec p99, p999, extra;
    for (const double ms : delays) {
        const HedgingRun r = simulate_hedging(ms / 1000);
        p99.push_back(percentile(r.latencies, 99) * 1000), p999.push_back(percentile(r.latencies, 99.9) * 1000);
        extra.push_back(r.extra_load * 100);
    }
    ax[1]->plot(delays, p99, "o-", color(BLUE), label("p99"));
    ax[1]->plot(delays, p999, "s-", color(ORANGE), label("p99.9"));
    ax[1]->axhline(percentile(plain, 99) * 1000, color("gray"), ls(":"), label("p99 without hedging"));
    ax[1]->set_xscale("log");
    ax[1]->set_xticks({10, 20, 50, 100, 200, 400});
    ax[1]->set_xlabel("hedge delay (ms)");
    ax[1]->set_ylabel("latency (ms)");
    ax[1]->set_title("Earlier hedge: shorter tail, more load");
    Axes& load = ax[1]->twinx();
    load.plot(delays, extra, "^--", color(RED), label("extra load (right axis)"));
    load.set_ylabel("extra requests sent (%)", color(RED));
    ax[1]->legend(loc("upper center"));
    save(fig, "hedged_requests");
}

void fig_draining() {
    const std::vector<PolicyRow> rows = policy_table();
    const Vec x = positions(rows);
    std::vector<std::string> names;
    Vec refused, killed;
    for (const PolicyRow& r : rows) {
        names.push_back(replace_all(replace_all(r.name, ", ", ",\n"), " + ", " +\n"));
        refused.push_back(r.refused), killed.push_back(r.killed);
    }
    Figure fig(13, 4.8);
    const auto ax = fig.subplots(1, 2, {.width_ratios = {3, 2}});
    ax[0]->bar(x, refused, 0.6, color(RED), label("refused: routed to an instance that stopped accepting"));
    ax[0]->bar(x, killed, 0.6, base(refused), color(ORANGE), label("killed in flight: process exited first"));
    for (std::size_t i = 0; i < rows.size(); ++i)
        ax[0]->text(x[i], refused[i] + killed[i] + 5, f("{:.0f}", refused[i] + killed[i]), ha("center"), fontsize(10));
    ax[0]->set_xticks(x, names);
    ax[0]->set_ylabel("failed requests per rolling deploy");
    ax[0]->set_title("Replacing 4 instances at 200 req/s; the LB learns 1-3 s late");
    ax[0]->legend(loc("upper right"));

    const Vec pre_stops = {0.0, 0.25, 0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 4.0};
    const std::vector<std::pair<std::pair<double, double>, std::string>> ranges = {{{0.5, 1.0}, GREEN},
                                                                                   {{1.0, 3.0}, BLUE}};
    for (const auto& [propagation, line] : ranges) {
        const Vec failed = pre_stop_sweep(pre_stops, propagation);
        ax[1]->plot(pre_stops, failed, "o-", color(line),
                    label(f("LB propagation {:g}-{:g} s", propagation.first, propagation.second)));
        ax[1]->axvline(propagation.second, color(line), ls(":"), lw(1.4));
        std::vector<std::string> cells;
        for (std::size_t i = 0; i < failed.size(); ++i) cells.push_back(f("{}:{:.1f}", pre_stops[i], failed[i]));
        print("    preStop sweep {}: {}", propagation, join(cells, ", "));
    }
    ax[1]->set_xlabel("preStop delay: keep serving after termination starts (s)");
    ax[1]->set_ylabel("failed requests per rolling deploy");
    ax[1]->set_title("Lame duck: wait out the propagation delay");
    ax[1]->grid();
    ax[1]->legend(loc("upper center"));
    for (const PolicyRow& r : rows)
        print("    {}: refused {:.1f}, killed {:.1f} of {:.0f}", r.name, r.refused, r.killed, r.total);
    save(fig, "graceful_shutdown");
}

int main() {
    now();
    fig_retry_jitter();
    fig_goodput();
    fig_metastable();
    fig_limiters();
    fig_distributed();
    fig_shuffle();
    fig_breaker();
    fig_amplification();
    fig_hedging();
    fig_draining();
    print("done in {:.0f} s", now());
}
