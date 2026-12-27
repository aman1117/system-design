/// Draw every figure in networking/README.md from the module's own simulations and formulas.
/// Deterministic (seeded): the same pictures on every machine.
///
///   lb_p99           p50 / p99 per load-balancing algorithm with one 5x slow backend
///   lb_slow_queue    requests held by the slow backend over time, per algorithm
///   balls_bins       max load: random vs two/three choices vs n; stale load info and herding
///   bounded_loads    consistent hashing with bounded loads: max/avg load and keys moved vs eps
///   setup_latency    time to last byte vs RTT per protocol; where the time goes
///   hol_blocking     stream completion vs packet loss, HTTP/2 (TCP) vs HTTP/3 (QUIC)
///   cdn_origin       origin load vs TTL and number of PoPs, with and without an origin shield
///   ws_servers       connection servers needed vs concurrent users; pub/sub copies per message
///   reconnect_storm  reconnect attempts/s after a connection server dies: lockstep vs jitter
///   rtc_topologies   mesh vs SFU vs MCU: per-participant and server bandwidth vs call size
///   rtc_media        jitter buffer trade-off; delay-based vs loss-based congestion control
///
///     ./run networking/make_figures
#include <cmath>
#include <set>

#include "common/plot.hpp"
#include "common/text.hpp"
#include "networking/cdn.hpp"
#include "networking/lb_sim.hpp"
#include "networking/request_timeline.hpp"
#include "networking/rtc.hpp"
#include "networking/ws_fanout.hpp"

using namespace networking;
using namespace lab::plot;

const std::string BLUE = "#1f77b4", RED = "#d62728", GREEN = "#2ca02c", ORANGE = "#ff7f0e", PURPLE = "#9467bd",
                  BROWN = "#8c564b", CYAN = "#17becf", GREY = "#bbbbbb", NOTE = "#555555";

void save(Figure& fig, const std::string& name) { fig.save("networking/images/" + name + ".svg"); }

/// y = fn(x) for every x.
template <class Xs, class Fn>
Vec over(const Xs& xs, Fn fn) {
    Vec ys;
    for (const auto& x : xs) ys.push_back(static_cast<double>(fn(x)));
    return ys;
}
/// n values from 10^lo to 10^hi, evenly spaced on a log axis.
Vec log_spaced(double lo, double hi, int n) {
    return over(linspace(lo, hi, n), [](double e) { return std::pow(10, e); });
}

// ---------------------------------------------------------------- load balancing

std::string algorithm_color(const std::string& name) {
    static const std::set<std::string> load_aware = {"least outstanding", "P2C", "peak EWMA", "CH bounded loads"};
    return load_aware.count(name) ? BLUE : RED;
}

void fig_lb_p99(const Race& race) {
    std::vector<SimResult> rows = race.results;
    std::stable_sort(rows.begin(), rows.end(), [](const SimResult& a, const SimResult& b) { return a.p99 < b.p99; });
    rows.insert(rows.begin(), race.healthy);
    Figure fig(11, 5);
    Axes& ax = fig.axes();
    Vec at;
    std::vector<std::string> names;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const double x = static_cast<double>(i);
        ax.bar(Vec{x - 0.2}, Vec{rows[i].p50}, 0.4, color(GREY));
        ax.bar(Vec{x + 0.2}, Vec{rows[i].p99}, 0.4, color(i == 0 ? GREEN : algorithm_color(rows[i].name)));
        ax.text(x + 0.2, rows[i].p99 * 1.12, f("{:,.0f}", rows[i].p99), ha("center"), fontsize(10));
        at.push_back(x);
        names.push_back(replace_all(rows[i].name, " ", "\n"));
    }
    ax.axhline(race.healthy.p99, color(GREEN), ls("--"), lw(1.2));
    ax.set_yscale("log").set_ylim(10, 100000).set_xlim(-0.6, 9.6).set_xticks(at, names);
    ax.set_ylabel("latency (ms, log scale)");
    ax.set_title("10 backends, one silently 5x slower, 60% load with bursts, 20,000 requests");
    ax.legend({patch_handle("p50", color(GREY)), patch_handle("p99, load-aware algorithm", color(BLUE)),
               patch_handle("p99, load-blind algorithm", color(RED)),
               line_handle(f("healthy fleet p99 = {:.0f} ms", race.healthy.p99), color(GREEN), ls("--"))},
              loc("upper left"));
    save(fig, "lb_p99");
}

void fig_lb_slow_queue(const Race& race) {
    const double last_arrival_s = race.results[0].last_arrival / 1000;
    Figure fig(12.5, 4.8);
    const auto ax = fig.subplots(1, 2, {.width_ratios = {3, 2}, .height_ratios = {}});
    const std::vector<std::pair<std::string, std::string>> shown = {
        {"round robin", RED},          {"random", ORANGE},  {"CH bounded loads", GREEN}, {"P2C", BLUE},
        {"least outstanding", PURPLE}, {"peak EWMA", BROWN}};
    for (const auto& [name, hue] : shown)
        for (const SimResult& r : race.results)
            if (r.name == name)
                ax[0]->plot(over(r.samples, [](const Sample& s) { return s.at / 1000; }),
                            over(r.samples, [](const Sample& s) { return std::max<double>(s.held, 0.5); }), color(hue),
                            lw(1.2), label(name));
    ax[0]->axvline(last_arrival_s, color("black"), ls(":"), lw(1.2));
    ax[0]->text(last_arrival_s + 0.7, 0.55, "arrivals stop", fontsize(10));
    ax[0]->set_yscale("log").set_ylim(0.4, 3000);
    ax[0]->set_xlabel("simulated time (s)").set_ylabel("requests held by the slow backend (log)");
    ax[0]->set_title("Slow backend: 4 workers, capacity 40 req/s");
    ax[0]->legend(loc("left"), anchor(0.36, 0.4));

    std::vector<std::string> names, hues;
    Vec share;
    for (const SimResult& r : race.results) {
        names.push_back(r.name), hues.push_back(algorithm_color(r.name));
        share.push_back(100 * r.share.back());
    }
    const double arrivals_per_s = race.results[0].count / last_arrival_s;  // bursts included
    const double capacity_share = 100 * 40 / arrivals_per_s;
    ax[1]->barh(names, share, 0.75, colors(hues));
    ax[1]->axvline(capacity_share, color("black"), ls("--"), lw(1.2));
    ax[1]->annotate("the slow backend's\ncapacity share", {capacity_share, 7.5}, {6.9, 7.5}, fontsize(10));
    ax[1]->set_xlabel("% of requests sent to the slow backend");
    ax[1]->set_title("Traffic share of the slow backend");
    save(fig, "lb_slow_queue");
}

void fig_balls_bins() {
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    Random rng(11);
    const Vec ns = {10, 30, 100, 300, 1000, 3000, 10000, 30000, 100000};
    const std::vector<std::string> hues = {RED, BLUE, GREEN};
    for (const int d : {1, 2, 3})
        ax[0]->plot(ns, over(ns, [&](double n) { return mean_max_load(static_cast<int>(n), d, 10, rng); }), "o-",
                    color(hues[d - 1]),
                    label(d == 1 ? "random (d = 1), simulated" : f("best of d = {}, simulated", d)));
    ax[0]->plot(ns, over(ns, theory_random), "--", color(RED), lw(1.1), label("ln n / ln ln n"));
    ax[0]->plot(ns, over(ns, [](double n) { return theory_d_choice(n); }), "--", color(BLUE), lw(1.1),
                label("ln ln n / ln 2"));
    ax[0]->set_xscale("log").set_ylim(0, 9);
    ax[0]->set_xlabel("n bins = n balls").set_ylabel("maximum load (mean of 10 trials)");
    ax[0]->set_title("Balls into bins: two choices are exponentially better");
    ax[0]->grid().legend(loc("upper left"));

    const Vec batches = {1, 2, 5, 10, 20, 50, 100, 200};
    const std::vector<std::tuple<std::string, Placement, std::string>> policies = {
        {"random", Placement::random, RED},
        {"least loaded", Placement::least_loaded, ORANGE},
        {"P2C", Placement::two_choices, BLUE}};
    for (const auto& [name, policy, hue] : policies) {
        const auto worst = [policy = policy](double batch) {
            Random same(5);
            return stale_herding(50, 20000, static_cast<int>(batch), policy, same) / 25.0;
        };
        ax[1]->plot(batches, over(batches, worst), "o-", color(hue), label(name));
    }
    ax[1]->set_xscale("log").set_xticks(batches).set_ylim(0, 9);
    ax[1]->set_xlabel("placements between load snapshots (staleness)").set_ylabel("worst backend load / mean load");
    ax[1]->set_title("Stale load info: 'least loaded' herds, P2C degrades gracefully");
    ax[1]->grid().legend(loc("upper left"));
    save(fig, "balls_bins");
}

void fig_bounded_loads() {
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    const Vec eps = {0.05, 0.1, 0.25, 0.5, 1, 2};
    const std::vector<std::tuple<std::string, double, std::string>> popularity = {{"uniform keys", 0, BLUE},
                                                                                  {"Zipf(1.0) keys", 1, ORANGE}};
    for (const auto& [name, alpha, hue] : popularity) {
        std::vector<BoundedLoad> runs;
        for (const double e : eps) runs.push_back(bounded_load_experiment(e, alpha));
        const double plain = bounded_load_experiment(std::nullopt, alpha).worst_ratio;
        ax[0]->plot(eps, over(runs, [](const BoundedLoad& r) { return r.worst_ratio; }), "o-", color(hue),
                    label("bounded loads, " + name));
        ax[0]->axhline(plain, color(hue), ls(":"), lw(1.8), label(f("plain ring, {}: {:.2f}", name, plain)));
        ax[1]->plot(eps, over(runs, [](const BoundedLoad& r) { return 100 * r.off_home; }), "o-", color(hue),
                    label(name));
    }
    ax[0]->plot(eps, over(eps, [](double e) { return 1 + e; }), "k--", lw(1.1), label("bound 1 + eps"));
    for (Axes* a : ax) a->set_xscale("log").set_xticks(eps).grid();
    ax[0]->set_xlabel("eps (capacity = ceil((1 + eps) x average))").set_ylabel("worst max load / average load");
    ax[0]->set_title("10 backends, ~400 requests in flight, 2,000 keys").set_ylim(0.8, 4.2);
    ax[0]->legend(loc("upper left"), anchor(0.02, 0.9));
    ax[1]->set_ylim(-1, 45).set_xlabel("eps").set_ylabel("% of requests not sent to their home backend");
    ax[1]->set_title("Price of the bound: lost cache affinity");
    ax[1]->legend(loc("upper right"));
    save(fig, "bounded_loads");
}

// ---------------------------------------------------------------- one request

void fig_setup_latency() {
    Figure fig(13, 4.8);
    const auto ax = fig.subplots(1, 2, {.width_ratios = {6, 5}, .height_ratios = {}});
    struct Curve {
        std::string key, hue, style;
        double width, opacity;
    };
    // Two pairs of protocols need the same number of round trips: draw one wide and one dashed on top of it.
    const std::vector<Curve> curves = {{"h1-tls12", BLUE, "-", 2, 1},    {"h2-tls13", ORANGE, "-", 2, 1},
                                       {"h3", RED, "-", 5, 0.4},         {"h2-tls13-0rtt", GREEN, "--", 2, 1},
                                       {"h3-0rtt", PURPLE, "-", 5, 0.4}, {"warm", "black", "--", 1.6, 1}};
    const Vec rtts = linspace(5, 300, 60).vec();
    const RequestOptions request{.response_bytes = 50000, .server_ms = 20};
    for (const Curve& c : curves) {
        const Vec ms = over(rtts, [&](double rtt) { return total_ms(timeline(c.key, rtt, request)); });
        ax[0]->plot(rtts, ms, color(c.hue), ls(c.style), lw(c.width), alpha(c.opacity),
                    label(PROTOCOLS.at(c.key).label));
        if (c.style == "-")
            ax[0]->text(305, ms.back(), f("{} RTTs", total_rtts(timeline(c.key, 1, request))), va("center"),
                        fontsize(10));
    }
    ax[0]->set_xlim(0, 338).set_ylim(0, 1950).grid();
    ax[0]->set_xlabel("round-trip time (ms)").set_ylabel("time to last byte (ms)");
    ax[0]->set_title("50 KB response, 20 ms server, DNS cached");
    ax[0]->legend(loc("upper left"));

    const std::vector<std::string> hues = {PURPLE, BROWN, "#e377c2", BLUE, GREEN, ORANGE};
    const std::vector<Step> steps =
        timeline("h2-tls13", 100, {.dns = Dns::recursive, .response_bytes = 100000, .server_ms = 30});
    std::vector<std::string> names;
    Vec rows;
    double clock = 0;
    for (std::size_t i = 0; i < steps.size(); ++i) {
        rows.push_back(static_cast<double>(i));
        names.push_back(replace_all(replace_all(steps[i].name, " (S", "\n(S"), " for ", "\nfor "));
        ax[1]->barh(Vec{rows[i]}, Vec{steps[i].ms}, 0.7, base(clock), color(hues[i]));
        clock += steps[i].ms;
        ax[1]->text(clock + 10, rows[i], f("{:.0f} ms", steps[i].ms), va("center"), fontsize(10));
    }
    ax[1]->set_yticks(rows, names).invert_y().set_xlim(0, 790).grid(true, "x");
    ax[1]->set_xlabel("ms since Enter was pressed");
    ax[1]->set_title(f("Cold request at RTT 100 ms: {:.0f} ms total", clock));
    save(fig, "setup_latency");
}

void fig_hol_blocking() {
    const Vec losses = {0, 0.0025, 0.005, 0.01, 0.02, 0.03, 0.05, 0.08};
    std::vector<HolResult> rows;
    for (const double loss : losses) rows.push_back(hol_experiment(loss, {.seed = 13}));
    const Vec percent = over(losses, [](double loss) { return 100 * loss; });
    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    const auto curve = [&](double HolResult::* field) {
        return over(rows, [=](const HolResult& r) { return r.*field; });
    };
    ax.plot(percent, curve(&HolResult::h2_p95), "s--", color(RED), label("HTTP/2 over TCP, p95"));
    ax.plot(percent, curve(&HolResult::h2_mean), "o-", color(RED), label("HTTP/2 over TCP, mean"));
    ax.plot(percent, curve(&HolResult::h3_p95), "s--", color(BLUE), label("HTTP/3 over QUIC, p95"));
    ax.plot(percent, curve(&HolResult::h3_mean), "o-", color(BLUE), label("HTTP/3 over QUIC, mean"));
    ax.plot(percent, curve(&HolResult::page), ":", color("black"), lw(2), label("whole page, mean (same for both)"));
    ax.set_xlabel("packet loss (%)").set_ylabel("stream completion time (ms)");
    ax.set_title("10 streams x 10 packets multiplexed on one connection, RTT 50 ms");
    ax.set_ylim(110, 225).grid().legend(loc("upper left"));
    save(fig, "hol_blocking");
}

// ---------------------------------------------------------------- CDN

void fig_cdn_origin() {
    const Vec weights = zipf_weights(20000, 0.9), ttls = log_spaced(0, std::log10(3600), 25);
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    const std::vector<std::pair<int, std::string>> fleets = {{100, RED}, {10, BLUE}, {1, GREEN}};
    for (const auto& [pops, hue] : fleets) {
        const auto origin = [&, n = pops](double ttl) { return origin_rate_analytic(500, weights, n, ttl).no_shield; };
        ax[0]->plot(ttls, over(ttls, origin), color(hue), lw(2),
                    label(f("{} PoP{}, no shield (formula)", pops, pops > 1 ? "s" : "")));
    }
    const Vec simulated_ttls = {10, 60, 300};
    const auto shielded = [&](int pops) {
        return over(simulated_ttls, [&](double ttl) {
            const CdnRun run{.duration = 4 * ttl + 240, .warmup = 2 * ttl + 60, .seed = static_cast<int>(ttl) + pops};
            return simulate_cdn(500, weights, {pops, ttl, true}, run).origin_rate;
        });
    };
    ax[0]->plot(simulated_ttls, shielded(10), "o", mfc("none"), mec("black"), mew(1.6), ms(11),
                label("10 PoPs + shield (simulated)"));
    ax[0]->plot(simulated_ttls, shielded(100), "s", color("black"), ms(5), label("100 PoPs + shield (simulated)"));
    ax[0]->set_xscale("log").set_yscale("log").set_ylim(4, 700).grid();
    ax[0]->set_xlabel("TTL (s)").set_ylabel("origin requests/s (of 500 req/s total)");
    ax[0]->set_title("20,000 objects, Zipf 0.9");
    ax[0]->legend(loc("lower left"));

    const Vec pops = {1, 2, 5, 10, 20, 50, 100, 200, 500};
    const std::vector<std::pair<double, std::string>> lifetimes = {{600, ORANGE}, {60, BLUE}};
    for (const auto& [ttl, hue] : lifetimes) {
        const auto hit = [&, t = ttl](double n) {
            return 100 * origin_rate_analytic(500, weights, static_cast<int>(n), t).edge_hit_ratio;
        };
        ax[1]->plot(pops, over(pops, hit), "o-", color(hue), label(f("TTL {:.0f} s", ttl)));
    }
    ax[1]->set_xscale("log").set_xticks(pops).set_ylim(0, 100).grid();
    ax[1]->set_xlabel("number of PoPs sharing the traffic").set_ylabel("edge hit ratio (%)");
    ax[1]->set_title("More PoPs = less traffic per cache = lower hit ratio");
    ax[1]->legend(loc("upper right"));
    save(fig, "cdn_origin");
}

// ---------------------------------------------------------------- WebSockets

std::string users_text(double n) { return n >= 1e6 ? f("{:g} M", n / 1e6) : f("{:g} k", n / 1e3); }

void fig_ws_servers() {
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    const Vec users = log_spaced(5, 8.3, 30);
    const auto servers = [&](double rate) {
        return over(users, [&](double u) { return servers_needed(u, rate).servers; });
    };
    ax[0]->plot(users, servers(2.0), color(RED), label("2.0 msg/s delivered per user"));
    ax[0]->plot(users, servers(0.5), color(BLUE), label("0.5 msg/s delivered per user"));
    ax[0]->plot(users, servers(0.1), color(GREEN), lw(5), alpha(0.45), label("0.1 msg/s delivered per user"));
    ax[0]->plot(users, servers(0), color("black"), ls(":"), lw(1.8), label("connections alone (no messages)"));
    ax[0]->set_xscale("log").set_yscale("log").set_ylim(2, 4000).xformat(users_text).grid();
    ax[0]->set_xlabel("concurrent connected users").set_ylabel("connection servers (incl. N+2)");
    ax[0]->set_title("64 GB boxes, 32 KB/conn, 1 M fds, 200k frames/s, 70% util");
    ax[0]->legend(loc("upper left"));

    const Vec sizes = {2, 5, 10, 20, 50, 100, 200, 500, 1000};
    const std::vector<std::pair<int, std::string>> fleets = {{500, RED}, {50, BLUE}};
    for (const auto& [n, hue] : fleets) {
        const auto simulated = [n = n](double g) {
            const int group = static_cast<int>(g);
            return fanout_experiment(n, group, std::max(15, 1500 / group), 0.6, group).topic;
        };
        ax[1]->plot(sizes, over(sizes, simulated), "o", color(hue),
                    label(f("{} servers, topic routing (simulated)", n)));
        ax[1]->plot(sizes, over(sizes, [n = n](double g) { return expected_servers(n, static_cast<int>(g), 0.6); }),
                    color(hue), lw(1.2), label("S(1 - (1 - p/S)^g)"));
        ax[1]->axhline(n, color(hue), ls(":"), lw(1.4));
        ax[1]->text(2, n * 1.12, f("broadcast: every message to all {} servers", n), fontsize(10), color(hue));
    }
    ax[1]->set_xscale("log").set_xticks(sizes).xformat([](double g) { return f("{:,.0f}", g); });
    ax[1]->set_yscale("log").set_ylim(1, 1000).grid();
    ax[1]->set_xlabel("group / channel size (members, 60% online)").set_ylabel("pub/sub copies per message");
    ax[1]->set_title("Fan-out cost: route only to servers with members");
    ax[1]->legend(loc("lower right"));
    save(fig, "ws_servers");
}

void fig_reconnect_storm() {
    Figure fig(11, 4.8);
    Axes& ax = fig.axes();
    const std::vector<std::tuple<std::string, Retry, std::string>> policies = {
        {"wait 1 s, then retry (lockstep)", Retry::fixed, RED},
        {"exponential backoff + full jitter", Retry::jitter, BLUE}};
    for (const auto& [name, policy, hue] : policies) {
        const Storm r = reconnect_storm(50000, 5000, policy);
        Vec at;
        for (std::size_t i = 0; i < r.per_step.size(); ++i) at.push_back(static_cast<double>(i) * r.step_s);
        ax.plot(at, over(r.per_step, [&](int attempts) { return attempts / r.step_s; }), color(hue), lw(1.2),
                label(f("{}: {:,} attempts, median reconnect {:.1f} s", name, r.attempts, r.p50_reconnect_s)));
    }
    ax.axhline(5000, color("black"), ls("--"), lw(1.2), label("fleet can accept 5,000 handshakes/s"));
    ax.set_yscale("log").set_ylim(5, 2e7).set_xlim(0, 120);
    ax.set_xlabel("seconds after the connection server died").set_ylabel("reconnect attempts per second (log)");
    ax.set_title("50,000 clients reconnect after one connection server dies (100 ms buckets)");
    ax.legend(loc("upper right"));
    save(fig, "reconnect_storm");
}

// ---------------------------------------------------------------- real-time media

void fig_rtc_topologies() {
    Figure fig(13, 5.2);
    const auto ax = fig.subplots(1, 2);
    const double b = LAYERS.back().kbps / 1000, tile = LAYERS.front().kbps / 1000;  // Mb/s
    const double ladder = ladder_kbps() / 1000;
    Vec ns;
    for (int n = 2; n <= 50; ++n) ns.push_back(n);
    const auto each = [&](Topology kind, double send, double recv, auto value) {
        return over(ns, [&](double n) { return value(topology_load(static_cast<int>(n), kind, send, recv)); });
    };
    const auto up = [](const CallLoad& c) { return c.client_up; };
    const auto down = [](const CallLoad& c) { return c.client_down; };
    const auto egress = [](const CallLoad& c) { return c.server_out; };
    ax[0]->plot(ns, each(Topology::mesh, b, b, up), color(RED), lw(5), alpha(0.45),
                label("mesh: up (and down), (n-1) x 1.5 Mb/s"));
    ax[0]->plot(ns, each(Topology::sfu, b, b, down), color(BLUE), label("SFU, 720p from everyone: down"));
    ax[0]->plot(ns, each(Topology::sfu, ladder, tile, down), color(CYAN), label("SFU + simulcast, 180p tiles: down"));
    ax[0]->plot(ns, each(Topology::sfu, ladder, tile, up), color(CYAN), ls("--"),
                label("SFU + simulcast: up (all 3 layers, 2.15 Mb/s)"));
    ax[0]->plot(ns, each(Topology::mcu, b, b, up), color(GREEN), ls("--"),
                label("SFU up without simulcast; MCU up and down (1.5 Mb/s)"));
    ax[0]->axhline(10, color("#888888"), ls(":"), lw(1.4));
    ax[0]->text(50, 11, "a 10 Mb/s home uplink", ha("right"), fontsize(10), color(NOTE));
    ax[0]->set_ylim(0.03, 120).set_ylabel("per-participant bandwidth (Mb/s, log)");
    ax[0]->set_title("What each participant sends and receives");

    ax[1]->plot(ns, each(Topology::sfu, b, b, egress), color(BLUE), label("SFU, 720p to all: egress"));
    ax[1]->plot(ns, each(Topology::sfu, ladder, tile, egress), color(CYAN),
                label("SFU + simulcast, 180p tiles: egress"));
    ax[1]->plot(ns, each(Topology::mcu, b, b, egress), color(GREEN), label("MCU: egress"));
    ax[1]->plot(ns, each(Topology::mcu, b, b, [](const CallLoad& c) { return c.transcodes; }), color(GREEN), ls(":"),
                lw(2), label("MCU: decodes + encodes (count, same axis)"));
    ax[1]->set_ylim(0.2, 6000).set_ylabel("server egress (Mb/s, log)");
    ax[1]->set_title("Server cost: SFU egress grows as n(n-1), MCU pays in CPU");
    for (Axes* a : ax) a->set_yscale("log").set_xlabel("participants on camera").grid().legend(loc("lower right"));
    save(fig, "rtc_topologies");
}

void fig_rtc_media() {
    Figure fig(13.5, 4.8);
    const auto ax = fig.subplots(1, 3);
    const Vec jitter = jitter_trace(2);
    Vec delays;
    for (int d = 0; d <= 120; d += 5) delays.push_back(d);
    const AdaptiveBuffer adaptive = adaptive_buffer(jitter);
    ax[0]->plot(delays, over(delays, [&](double d) { return 100 * fixed_buffer(jitter, d); }), "o-", ms(4), color(RED),
                label("fixed playout delay"));
    ax[0]->scatter({adaptive.mean_delay_ms}, {100 * adaptive.late}, marker("*"), ms(15), color(GREEN), zorder(3),
                   label(f("adaptive (p95 of last 5 s):\n{:.1%} at {:.0f} ms", adaptive.late, adaptive.mean_delay_ms)));
    ax[0]->set_yscale("log").set_ylim(0.2, 150).grid().legend(loc("upper right"));
    ax[0]->set_xlabel("added playout delay (ms)").set_ylabel("packets late (%, log)");
    ax[0]->set_title("Jitter buffer: delay vs late packets");

    const CcTrace delay = cc_sim(Controller::delay), loss = cc_sim(Controller::loss);
    const auto mbps = [](const Vec& kbps) { return over(kbps, [](double v) { return v / 1000; }); };
    ax[1]->plot(loss.t, mbps(loss.rate), color(RED), alpha(0.7), label("loss-based AIMD"));
    ax[1]->plot(delay.t, mbps(delay.rate), color(GREEN), label("delay-based (GCC-like)"));
    ax[1]->plot(delay.t, mbps(delay.capacity), color("black"), lw(1.8), label("bottleneck capacity"));
    ax[1]->set_ylim(0, 4.6).grid().legend(loc("upper left"));
    ax[1]->set_xlabel("time (s)").set_ylabel("sending rate (Mb/s)");
    ax[1]->set_title("Sending rate vs capacity");

    ax[2]->plot(loss.t, loss.qdelay_ms, color(RED), alpha(0.7), label("loss-based AIMD"));
    ax[2]->plot(delay.t, delay.qdelay_ms, color(GREEN), label("delay-based (GCC-like)"));
    ax[2]->axhline(150, color("#888888"), ls(":"), lw(1.6), label("150 ms: conversation starts to feel laggy"));
    ax[2]->set_ylim(-60, 3500).grid().legend(loc("upper left"));
    ax[2]->set_xlabel("time (s)").set_ylabel("queueing delay at the bottleneck (ms)");
    ax[2]->set_title("1 s drop-tail buffer: who keeps it empty?");
    save(fig, "rtc_media");
}

int main() {
    const Race race = run_all(20000);
    fig_lb_p99(race);
    fig_lb_slow_queue(race);
    fig_balls_bins();
    fig_bounded_loads();
    fig_setup_latency();
    fig_hol_blocking();
    fig_cdn_origin();
    fig_ws_servers();
    fig_reconnect_storm();
    fig_rtc_topologies();
    fig_rtc_media();
}
