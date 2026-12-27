/// Draw every figure of replication/README.md from the module's own simulations (deterministic).
///
///   pbs_staleness        P(read sees a write) vs time since commit, per R/W (PBS)
///   replication_lag      follower lag CDF, and p99 lag vs write load (queueing)
///   lag_anomalies        read-your-writes, monotonic reads, consistent prefix: rate and fix
///   failover_tradeoff    acked writes lost at failover vs stall length, per replication mode
///   merkle_exchanges     hashes exchanged by Merkle anti-entropy vs differing keys
///   crdt_gossip          gossip rounds to converge vs fanout, with message loss
///   lww_skew             writes silently lost by last-writer-wins vs clock skew
///   hlc_drift            HLC stays within the clock skew of physical time
///   quorum_availability  write availability vs node failure probability: strict vs sloppy
///   failure_detectors    phi vs silence on two links; fleet trade-off of phi vs fixed timeouts
///   swim                 SWIM: detection and dissemination vs n, load, false suspicions, group size
///
///     ./run replication/make_figures
#include "common/check.hpp"
#include "common/plot.hpp"
#include "replication/crdt.hpp"
#include "replication/leader_follower.hpp"
#include "replication/leaderless.hpp"
#include "replication/membership.hpp"

using namespace replication;
using namespace lab::plot;

const double INF = std::numeric_limits<double>::infinity();

void save(Figure& fig, const std::string& name) { fig.save("replication/images/" + name + ".svg"); }

/// y = fn(x) for every x.
template <class F>
Vec map(const Vec& xs, F fn) {
    Vec ys;
    for (const double x : xs) ys.push_back(fn(x));
    return ys;
}
/// n evenly spaced numbers from a to b.
Vec grid(double a, double b, int n) {
    Vec xs;
    for (int i = 0; i < n; ++i) xs.push_back(a + (b - a) * i / (n - 1));
    return xs;
}

// ---------------------------------------------------------------- leaderless: staleness and availability

void fig_pbs() {
    const Vec ts = {0, 0.25, 0.5, 1, 1.5, 2, 3, 4, 6, 8, 10};
    const std::vector<std::pair<int, int>> configs = {{1, 1}, {1, 2}, {2, 1}, {2, 2}, {1, 3}};
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    const auto panel = [&](Axes& a, const Latency& latency, const std::string& name) {
        for (const auto& config : configs) {
            const int R = config.first, W = config.second;
            const auto p = [&](double t) {
                return pbs_consistency(3, R, W, t, 2500, static_cast<int>(t * 100) + R * 10 + W, latency);
            };
            const std::string quorum = f("R={}, W={}", R, W);
            if (R + W <= 3) a.plot(ts, map(ts, p), "o-", ms(4), label(quorum));
            else
                a.plot(ts, map(ts, p), "--", lw(R == 2 ? 6 : 1.6), alpha(R == 2 ? 0.35 : 1), zorder(1.5),
                       label(quorum + "  (R+W > N)"));
        }
        a.set_title("N = 3, " + name);
        a.set_xlabel("time between write commit and read start (ms)");
        a.set_ylim(0.7, 1.01);
        a.grid();
    };
    panel(*ax[0], exp_latency(1.0), "every hop exponential, mean 1 ms");
    panel(*ax[1], pareto_latency(0.5, 1.5), "heavy tail: Pareto(0.5 ms, alpha 1.5)");
    ax[0]->set_ylabel("P(read returns the committed write)");
    ax[0]->legend(loc("lower right"));
    save(fig, "pbs_staleness");
}

void fig_availability() {
    const Vec ps = {0, 0.02, 0.05, 0.1, 0.2, 0.3, 0.4, 0.5};
    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    const auto measured = [&](int W, bool sloppy) {
        return map(ps, [&](double p) { return write_availability(10, 3, W, p, 3000, 9, sloppy); });
    };
    ax.plot(ps, measured(2, true), "o-", color("C2"), label("sloppy quorum, N=3, W=2 (10-node ring)"));
    ax.plot(ps, measured(2, false), "o-", color("C0"), label("strict quorum, N=3, W=2"));
    ax.plot(ps, measured(3, false), "o-", color("C1"), label("strict quorum, N=3, W=3"));
    const Vec fine = grid(0, 0.5, 51);
    for (const int W : {2, 3})
        ax.plot(fine, map(fine, [&](double p) { return strict_availability_closed_form(3, W, p); }), ":", color("0.25"),
                label(W == 2 ? "binomial closed form" : ""));
    ax.set_xlabel("probability that each node is down (independent)");
    ax.set_ylabel("fraction of writes that reach W replicas");
    ax.set_title("Write availability: why Dynamo chose sloppy quorums");
    ax.set_ylim(0, 1.04);
    ax.grid();
    ax.legend(loc("lower left"));
    save(fig, "quorum_availability");
}

// ---------------------------------------------------------------- single leader: lag, anomalies, failover

void fig_lag() {
    const std::vector<std::string> colors = {"C3", "C0", "C2"};
    Figure fig(12.5, 5);
    const auto ax = fig.subplots(1, 2);
    const Run run = simulate({.n_writes = 20000, .slow_follower = 2.5, .seed = 1});
    for (const int follower : {0, 1, 2}) {
        Vec lag = lag_samples(run, follower), share;
        std::sort(lag.begin(), lag.end());
        for (std::size_t i = 1; i <= lag.size(); ++i)
            share.push_back(static_cast<double>(i) / static_cast<double>(lag.size()));
        ax[0]->plot(lag, share, color(colors[follower]),
                    label(f("follower {}{}", follower, follower == 0 ? " (applies 2.5x slower)" : "")));
    }
    ax[0]->set_xlabel("replication lag = apply time − commit time (ms)");
    ax[0]->set_ylabel("fraction of writes with at most this lag (CDF)");
    ax[0]->set_title("Lag at 1,000 writes/s\n(apply cost 0.3 ms, network 0.5 ms + Exp(1 ms))");
    ax[0]->grid();
    ax[0]->legend(loc("lower right"));

    const Vec rates = {0.5, 1.0, 1.5, 2.0, 2.5, 2.8, 3.0, 3.1};
    for (const int follower : {0, 1}) {
        Vec p50, p99;
        for (const double rate : rates) {
            const Run r = simulate({.n_writes = 12000, .rate_per_ms = rate, .slow_follower = 2.5, .seed = 2});
            Vec lag = lag_samples(r, follower);
            lag.erase(lag.begin(), lag.begin() + 2000);  // the queue is still filling up
            p50.push_back(percentile(lag, 50));
            p99.push_back(percentile(lag, 99));
        }
        const std::string name = follower == 0 ? "slow follower" : "normal follower";
        ax[1]->plot(rates, p99, "o-", color(colors[follower]), label("p99, " + name));
        ax[1]->plot(rates, p50, ".:", color(colors[follower]), label("p50, " + name));
        const double capacity = 1 / (0.3 * (follower == 0 ? 2.5 : 1));
        ax[1]->axvline(capacity, color(colors[follower]), ls("-."), lw(1));
        ax[1]->text(capacity + 0.04, 2e4, f("applies at most\n{:.1f} writes/ms", capacity), color(colors[follower]),
                    fontsize(9.5), va("center"));
    }
    ax[1]->set_yscale("log");
    ax[1]->set_xlim(0.4, 4.1);
    ax[1]->set_ylim(1, 1e5);
    ax[1]->set_xlabel("write rate (writes per ms)");
    ax[1]->set_ylabel("replication lag (ms, log scale)");
    ax[1]->set_title("Lag explodes as the write rate nears\na follower's apply rate");
    ax[1]->grid();
    ax[1]->legend(loc("center"), anchor(0.55, 0.42));  // between the slow and the normal follower
    save(fig, "replication_lag");
}

void fig_anomalies() {
    const Run run = simulate({.n_writes = 12000, .slow_follower = 2.5, .seed = 3});
    Figure fig(13, 4.8);
    const auto ax = fig.subplots(1, 3);

    const Vec delays = {0, 0.5, 1, 2, 3, 4, 6, 8, 10, 14};
    ax[0]->plot(delays, map(delays, [&](double d) { return read_your_writes(run, d).stale; }), "o-", color("C3"),
                label("random follower: stale"));
    ax[0]->plot(delays, map(delays, [&](double d) { return read_your_writes(run, d, true).to_leader; }), "^--",
                color("C0"), label("LSN token: sent to the leader"));
    ax[0]->plot(delays, map(delays, [&](double d) { return read_your_writes(run, d, true).stale; }), "s-", color("C2"),
                label("LSN token: stale"));
    ax[0]->set_title("Read-your-writes");
    ax[0]->set_xlabel("time from the write's ack to the read (ms)");
    ax[0]->set_ylabel("fraction of reads");

    const Vec gaps = {0, 0.25, 0.5, 1, 2, 4, 8};
    ax[1]->plot(gaps, map(gaps, [&](double g) { return monotonic_reads(run, g); }), "o-", color("C3"),
                label("a random follower per read"));
    ax[1]->plot(gaps, map(gaps, [&](double g) { return monotonic_reads(run, g, true); }), "s-", color("C2"),
                label("one sticky follower per user"));
    ax[1]->set_title("Monotonic reads");
    ax[1]->set_xlabel("time between a user's two reads (ms)");
    ax[1]->set_ylabel("fraction of second reads that are\nolder than the first");

    const Vec answers = {0, 0.5, 1, 2, 4, 8, 16};
    ax[2]->plot(answers, map(answers, [](double a) { return consistent_prefix(a); }), "o-", color("C3"),
                label("two partitions"));
    ax[2]->plot(answers, map(answers, [](double a) { return consistent_prefix(a, true); }), "s-", color("C2"),
                label("one partition (one ordered log)"));
    ax[2]->set_title("Consistent prefix (5 ms mean lag)");
    ax[2]->set_xlabel("time from the question to its answer (ms)");
    ax[2]->set_ylabel("fraction of observers who see the\nanswer but not the question");
    for (Axes* a : ax) {
        a->grid();
        a->legend(loc("upper right"));
    }
    save(fig, "lag_anomalies");
}

void fig_failover() {
    struct Setting {
        std::string name;
        Mode mode;
        double timeout_ms;
        std::string color, line;
        double width;
    };
    const std::vector<Setting> settings = {{"async", Mode::Async, INF, "C3", "o-", 1.6},
                                           {"semi-sync, 200 ms timeout → async", Mode::SemiSync, 200, "C1", "o-", 1.6},
                                           {"semi-sync, no timeout", Mode::SemiSync, INF, "C0", "o-", 4},
                                           {"sync (all followers)", Mode::Sync, INF, "C2", "o--", 1.6}};
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    const Vec stalls = {0, 100, 250, 500, 1000, 1500, 2000};
    for (const Setting& s : settings) {
        const auto lost = [&](double stall) {
            SimulateOptions o{.n_writes = 8000, .mode = s.mode, .slow_follower = 2.0, .seed = 4};
            o.semisync_timeout_ms = s.timeout_ms;
            if (stall > 0) o.stall = Stall{4000 - stall, 4000};
            return static_cast<double>(failover(simulate(o), 4000).lost);
        };
        ax[0]->plot(stalls, map(stalls, lost), s.line, color(s.color), lw(s.width), ms(s.width > 2 ? 9 : 5),
                    label(s.name));
    }
    ax[0]->set_xlabel("replication stall before the leader dies (ms)");
    ax[0]->set_ylabel("acknowledged writes lost at failover");
    ax[0]->set_title("Lost writes = write rate × unreplicated window\n(1,000 writes/s)");
    ax[0]->grid();
    ax[0]->legend(loc("upper left"));

    const std::vector<std::string> names = {"async", "semi-sync", "sync (all)"};
    const std::vector<Mode> modes = {Mode::Async, Mode::SemiSync, Mode::Sync};
    const Vec x = {0, 1, 2};
    Vec p50, p99;
    for (const Mode mode : modes) {
        const Run run = simulate({.n_writes = 8000, .mode = mode, .slow_follower = 2.0, .seed = 4});
        Vec latency;
        for (std::size_t i = 0; i < run.ack.size(); ++i) latency.push_back(run.ack[i] - run.commit[i]);
        p50.push_back(percentile(latency, 50));
        p99.push_back(percentile(latency, 99));
    }
    ax[1]->bar(map(x, [](double v) { return v - 0.2; }), p50, 0.4, color("C0"), label("p50"));
    ax[1]->bar(map(x, [](double v) { return v + 0.2; }), p99, 0.4, color("C1"), label("p99"));
    for (std::size_t i = 0; i < x.size(); ++i) {
        ax[1]->text(x[i] - 0.2, p50[i] + 0.12, f("{:.1f}", p50[i]), ha("center"), va("bottom"), fontsize(10));
        ax[1]->text(x[i] + 0.2, p99[i] + 0.12, f("{:.1f}", p99[i]), ha("center"), va("bottom"), fontsize(10));
    }
    ax[1]->set_xticks(x, names);
    ax[1]->set_ylim(0, 10.6);
    ax[1]->set_ylabel("extra commit latency seen by the client (ms)");
    ax[1]->set_title("What durability costs on the write path\n(no stall)");
    ax[1]->grid(true, "y");
    ax[1]->legend(loc("upper left"));
    save(fig, "failover_tradeoff");
}

// ---------------------------------------------------------------- Merkle trees and gossip

void fig_merkle() {
    const int n = 50'000;
    const Vec ds = {1, 3, 10, 30, 100, 300, 1000, 3000};
    Figure fig(11, 5.4);
    Axes& ax = fig.axes();
    for (const int depth : {10, 14}) {
        Vec hashes, keys;
        for (const double d : ds) {
            const auto [a, b] = make_replicas(n, static_cast<int>(d), static_cast<int>(d));
            const Diff found = diff(MerkleTree(a, depth), MerkleTree(b, depth));
            hashes.push_back(static_cast<double>(found.hashes));
            keys.push_back(static_cast<double>(found.keys_sent));
        }
        const std::string c = depth == 10 ? "C1" : "C0";
        ax.plot(ds, hashes, "o-", color(c), label(f("hashes exchanged, depth {} ({:,} leaves)", depth, 1 << depth)));
        ax.plot(ds, keys, "s--", color(c), label(f("keys shipped, depth {}", depth)));
    }
    ax.axhline(n, color("black"), ls(":"), lw(1.8), label(f("naive: one hash per key ({:,})", n)));
    ax.plot(ds, map(ds, [](double d) { return 2 * d * 14; }), "-.", color("0.5"), lw(1.2),
            label("2 × d × depth (depth 14)"));
    ax.set_xscale("log");
    ax.set_yscale("log");
    ax.set_xlabel("d = number of keys that differ between the two replicas");
    ax.set_ylabel("items sent over the network");
    ax.set_title(f("Merkle anti-entropy between two replicas of {:,} keys", n));
    ax.grid();
    ax.legend(loc("lower right"));
    save(fig, "merkle_exchanges");
}

void fig_gossip() {
    const Vec fanouts = {1, 2, 3, 4, 6, 8};
    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    const auto line = [&](int n, double loss, const std::string& c) {
        const auto mean_rounds = [&](double fanout) {
            Vec rounds;
            for (int seed = 0; seed < 5; ++seed)
                rounds.push_back(gossip_rounds(n, static_cast<int>(fanout), seed, loss));
            return average(rounds);
        };
        ax.plot(fanouts, map(fanouts, mean_rounds), "o-", color(c),
                label(f("{:,} replicas, {:.0%} message loss", n, loss)));
    };
    line(1000, 0.3, "C3");
    line(1000, 0.0, "C1");
    line(100, 0.0, "C0");
    ax.set_xlabel("fanout (peers each replica pushes its state to, per round)");
    ax.set_ylabel("rounds until every replica has every update");
    ax.set_title("Gossip convergence of a state-based CRDT (grow-only set, merge = union)");
    ax.set_ylim(0, 32);
    ax.grid();
    ax.legend(loc("upper right"));
    save(fig, "crdt_gossip");
}

// ---------------------------------------------------------------- clocks

/// Each point averages 40 independent draws of the five clock offsets: the loss depends strongly on
/// which offsets you happen to draw, so a single draw would misstate the typical case.
void fig_lww() {
    const Vec skews = {0, 0.5, 1, 2, 5, 10, 20, 50, 100, 200, 500};
    const int n_nodes = 5, draws = 40;
    Figure fig(11, 5);
    Axes& ax = fig.axes();
    const std::vector<std::pair<double, std::string>> gaps = {{1, "C3"}, {10, "C1"}, {100, "C2"}, {1000, "C0"}};
    for (const auto& [gap, c] : gaps) {
        Vec xs, lost, small, predicted;
        for (const double skew : skews) {
            double sum = 0;
            for (int seed = 0; seed < draws; ++seed) sum += lww_lost_writes(skew, gap, 4000, seed);
            xs.push_back(std::max(skew, 0.2));  // a log axis has no 0
            lost.push_back(sum / draws);
            if (skew > 0 && skew <= 0.5 * gap) {
                small.push_back(skew);
                predicted.push_back((1 - 1.0 / n_nodes) * skew / (6 * gap));
            }
        }
        ax.plot(xs, lost, "o-", color(c), label(f("one write every {:,.0f} ms on average", gap)));
        ax.plot(small, predicted, "--", color("black"), lw(1.1), zorder(3),
                label(gap == 1000 ? "formula (1 − 1/n) · s / (6G), valid for s ≪ G" : ""));
    }
    ax.set_xscale("log");
    ax.set_xlabel("s = clock skew between the nodes (ms, spread of the offsets; 0 is drawn at 0.2)");
    ax.set_ylabel("fraction of writes silently discarded");
    ax.set_title(
        "Last-writer-wins with wall-clock timestamps: 5 nodes, causally ordered writes\n(mean of 40 offset draws)");
    ax.grid();
    ax.legend(loc("upper left"));
    save(fig, "lww_skew");
}

void fig_hlc() {
    const std::vector<std::string> colors = {"C0", "C1", "C2", "C3"};
    Figure fig(12.5, 5);
    const auto ax = fig.subplots(1, 2);
    const auto [events, clocks] = random_history(4, 600, 3, {.max_skew_ms = 40, .step_ms = 0.3});
    for (const int p : {2, 1, 0, 3}) {  // the fastest clock first
        Vec t, ahead;
        for (const Event& e : events)
            if (e.proc == p) t.push_back(e.true_ms - 1000), ahead.push_back(static_cast<double>(e.hlc.l - e.pt));
        const std::string offset = replace_all(f("{:+.1f}", clocks[p].offset_ms), "-", "−");
        ax[0]->plot(t, ahead, "o", color(colors[p]), ms(3), label(f("P{}, clock offset {} ms", p, offset)));
    }
    ax[0]->set_ylim(-1, 32);
    ax[0]->set_xlabel("true time (ms)");
    ax[0]->set_ylabel("HLC l − own physical clock (ms)");
    ax[0]->set_title("Slow clocks get pulled up to the fastest clock\nthey have heard from");
    ax[0]->grid();
    ax[0]->legend(loc("upper center"), ncol(2));

    const Vec skews = {0, 5, 10, 20, 40, 80};
    Vec gap, counter;
    for (const double skew : skews) {
        i64 worst_gap = 0, worst_counter = 0;
        for (int seed = 0; seed < 20; ++seed)
            for (const Event& e : random_history(4, 200, seed, {.max_skew_ms = skew, .step_ms = 0.3}).events) {
                worst_gap = std::max(worst_gap, e.hlc.l - e.pt);
                worst_counter = std::max(worst_counter, e.hlc.c);
            }
        gap.push_back(static_cast<double>(worst_gap));
        counter.push_back(static_cast<double>(worst_counter));
    }
    ax[1]->plot(skews, map(skews, [](double s) { return s + 1; }), "--", color("0.5"),
                label("bound: skew + 1 ms (truncation)"));
    ax[1]->plot(skews, gap, "o-", color("C0"), label("max (l − pt) observed"));
    ax[1]->plot(skews, counter, "s:", color("C1"), label("max logical counter c (a count, not ms)"));
    ax[1]->set_ylim(0, 105);
    ax[1]->set_xlabel("max clock skew between processes (ms)");
    ax[1]->set_ylabel("ms (blue, grey) or count (orange)");
    ax[1]->set_title("HLC drift from physical time is bounded\nby the skew");
    ax[1]->grid();
    ax[1]->legend(loc("upper left"));
    save(fig, "hlc_drift");
}

// ---------------------------------------------------------------- failure detection

void fig_detectors() {
    const Heartbeats quiet = heartbeat_link(30000, 7, QUIET), busy = heartbeat_link(30000, 7, BUSY);
    Figure fig(13, 5.2);
    const auto ax = fig.subplots(1, 2);
    const auto curve = [&](const Heartbeats& h, const std::string& name, const std::string& c, double text_x,
                           const std::string& side) {
        PhiAccrual det;
        for (const double t : h.arrivals) det.heartbeat(t);
        Vec silence, phi;
        for (const double s : grid(0, 3000, 1201)) {
            silence.push_back(s);
            phi.push_back(det.phi(det.last() + s));
            if (phi.back() > 20) break;  // off the top of the panel
        }
        const double timeout = det.timeout(8);
        ax[0]->plot(silence, phi, color(c), lw(2), label("phi, " + name));
        ax[0]->plot({timeout}, {8}, "o", color(c), ms(7), zorder(4));
        ax[0]->text(timeout + text_x, 6.2, f("timeout\n{:,.0f} ms", timeout), color(c), fontsize(10.5), ha(side),
                    va("center"));
    };
    curve(quiet, "quiet link", "C0", -50, "right");
    curve(busy, "busy JVM (GC pauses)", "C3", 50, "left");
    ax[0]->axhline(8, color("black"), ls("--"), lw(1.1));
    ax[0]->text(2970, 8.2, "threshold 8 (Akka, Cassandra)", fontsize(9.5), ha("right"), va("bottom"));
    ax[0]->axvline(1100, color("0.45"), ls("-."), lw(1.1), label("fixed timeout, 1,100 ms"));
    ax[0]->set_xlabel("time since the last heartbeat (ms); one heartbeat every 1,000 ms");
    ax[0]->set_ylabel("phi = −log10 P(next heartbeat comes even later)");
    ax[0]->set_xlim(0, 3000);
    ax[0]->set_ylim(0, 20);
    ax[0]->set_title("One threshold, two adaptive timeouts");
    ax[0]->grid();
    ax[0]->legend(loc("lower right"));

    const double busy_share = 0.2;
    struct Setting {
        double detect_ms, mistakes;
    };
    const auto fleet = [&](const auto& detector, double threshold) {
        auto on_quiet = detector, on_busy = detector;  // each link has its own copy
        const DetectorScore q = detector_run(quiet, on_quiet, threshold), b = detector_run(busy, on_busy, threshold);
        const auto mean = [&](double of_quiet, double of_busy) {
            return (1 - busy_share) * of_quiet + busy_share * of_busy;
        };
        return Setting{mean(q.detect_ms, b.detect_ms), mean(q.per_hour, b.per_hour)};
    };
    const auto draw = [&](const std::vector<Setting>& settings, const std::string& line, const std::string& c,
                          const std::string& name) {
        Vec x, y;
        for (const Setting& s : settings)
            if (s.mistakes > 0) x.push_back(s.detect_ms), y.push_back(s.mistakes);  // 0 mistakes: off the log axis
        ax[1]->plot(x, y, line, color(c), label(name));
    };
    std::vector<Setting> phi, akka, fixed;
    for (const double threshold : {1, 2, 3, 4, 6, 8, 10, 12, 16}) phi.push_back(fleet(PhiAccrual(), threshold));
    for (const double threshold : {1, 2, 3, 8}) akka.push_back(fleet(PhiAccrual(1000, 100, 1000), threshold));
    for (const double timeout : {1050, 1100, 1200, 1300, 1600, 2000, 2500, 3000, 3500})
        fixed.push_back(fleet(FixedTimeout(timeout), 0));
    draw(phi, "o-", "C0", "phi accrual (threshold 1 ... 16)");
    draw(fixed, "s-", "C2", "fixed timeout (1,050 ... 3,000 ms)");
    draw(akka, "^-", "C1", "phi + Akka's margins (min std 100 ms, pause 1 s)");
    const Setting phi8 = phi[5], fixed1600 = fixed[4];
    ax[1]->annotate(f("phi 8:\n{:,.0f} ms, {:.1f}/h", phi8.detect_ms, phi8.mistakes), {phi8.detect_ms, phi8.mistakes},
                    {1010, 0.4}, fontsize(10.5), color("C0"));
    ax[1]->annotate(f("fixed 1,600 ms:\n{:,.0f} ms, {:.1f}/h", fixed1600.detect_ms, fixed1600.mistakes),
                    {fixed1600.detect_ms, fixed1600.mistakes}, {1750, 14}, fontsize(10.5), color("C2"));
    ax[1]->set_yscale("log");
    ax[1]->set_xlim(780, 3150);
    ax[1]->set_ylim(0.04, 1500);
    ax[1]->set_xlabel("mean crash-detection time over the fleet (ms)");
    ax[1]->set_ylabel("false suspicions per link per hour (log)");
    ax[1]->set_title("Fleet: 80% quiet links, 20% busy JVMs (lower left is better)");
    ax[1]->grid();
    ax[1]->legend(loc("upper right"));
    save(fig, "failure_detectors");
}

void fig_swim() {
    const Vec sizes = {8, 16, 32, 64, 128, 256};
    const std::vector<std::string> size_names = {"8", "16", "32", "64", "128", "256"};
    Figure fig(12.5, 9.4);
    const auto ax = fig.subplots(2, 2);

    Vec first, spread;
    for (const double n : sizes) {
        Vec f1, s1;
        for (int seed = 0; seed < 300; ++seed) {
            const Detection d = detection_run(static_cast<int>(n), seed, WaitFor::Suspected);
            f1.push_back(*d.first);
            s1.push_back(*d.spread);
        }
        first.push_back(average(f1));
        spread.push_back(average(s1));
    }
    ax[0]->plot(sizes, spread, "s-", color("C1"), label("the suspicion reaches every member (measured)"));
    ax[0]->plot(sizes, map(sizes, [](double n) { return std::log(n); }), "--", color("C1"), label("$\\ln n$"));
    ax[0]->plot(sizes, first, "o-", color("C0"), label("first detection by any member (measured)"));
    ax[0]->plot(sizes, map(sizes, [](double n) { return first_detection_formula(static_cast<int>(n)); }), "--",
                color("C0"), label("formula, tends to $e/(e−1)$ = 1.58"));
    ax[0]->set_ylabel("protocol periods");
    ax[0]->set_ylim(0, 8.4);
    ax[0]->set_title("Detection is O(1), dissemination O(log n)");

    ax[1]->plot(sizes, map(sizes, [](double n) { return n - 1; }), "s-", color("C1"),
                label("all-to-all heartbeats: n − 1"));
    ax[1]->plot(
        sizes,
        map(sizes, [](double n) { return false_positive_run(static_cast<int>(n), 1, 12, {}).msgs_per_member_period; }),
        "o-", color("C0"), label("SWIM: ping + ack (measured)"));
    ax[1]->set_yscale("log");
    ax[1]->set_ylim(1, 1000);
    ax[1]->set_ylabel("messages sent per member per period (log)");
    ax[1]->set_title("Load per member stays constant");
    for (Axes* a : {ax[0], ax[1]}) {
        a->set_xscale("log", 2);
        a->set_xticks(sizes, size_names);
        a->set_xlabel("group size n");
        a->legend(loc("upper left"));
    }

    const Vec losses = {0.02, 0.05, 0.1, 0.15, 0.2}, fine = grid(0.005, 0.2, 79);
    const std::vector<std::string> by_helpers = {"C3", "C1", "", "C0"};
    for (const int k : {0, 1, 3}) {
        const std::string c = by_helpers[k];
        Vec x, y;
        for (const double loss : losses) {
            const double rate = false_positive_run(24, 5, 120, {.loss = loss, .k = k}).fail_rate;
            if (rate > 0) x.push_back(loss), y.push_back(rate);  // no failure at all: off the log axis
        }
        ax[2]->plot(fine, map(fine, [&](double loss) { return false_probe_formula(loss, k); }), "--", color(c));
        ax[2]->plot(x, y, "o", color(c), label(f("k = {} ping-req helpers (simulated)", k)));
    }
    ax[2]->plot(Vec{}, Vec{}, "--", color("black"), label("formula $(1 − q^2)(1 − q^4)^k$"));
    ax[2]->set_yscale("log");
    ax[2]->set_ylim(1e-5, 1);
    ax[2]->set_xlabel("message loss probability (1 − q)");
    ax[2]->set_ylabel("P(probe of a live member gets no ack)");
    ax[2]->set_title("Indirect probes cut false suspicions exponentially in k");
    ax[2]->legend(loc("lower right"));

    struct Variant {
        std::string name, color;
        SwimOptions options;
    };
    for (const Variant& v :
         std::vector<Variant>{{"suspicion + incarnations, k = 3", "C0", {.loss = 0.1, .k = 3}},
                              {"suspicion + incarnations, k = 1", "C1", {.loss = 0.1, .k = 1}},
                              {"basic SWIM (no suspicion), k = 3", "C3", {.loss = 0.1, .k = 3, .suspicion = false}}}) {
        Swim sim(32, 3, v.options);
        const Vec periods = grid(1, 150, 150);
        const Vec alive = map(periods, [&](double p) {
            sim.run_until(p * sim.period_ms);
            return static_cast<double>(sim.live().size());
        });
        ax[3]->plot(periods, alive, color(v.color), lw(2), label(v.name));
    }
    ax[3]->set_xlabel("protocol periods (no member ever crashes)");
    ax[3]->set_ylabel("members still in the group");
    ax[3]->set_title("10% message loss: live members falsely removed");
    ax[3]->set_ylim(0, 34);
    ax[3]->legend(loc("lower left"));
    for (Axes* a : ax) a->grid();
    save(fig, "swim");
}

int main() {
    const double start = now();
    fig_pbs();
    fig_lag();
    fig_anomalies();
    fig_failover();
    fig_merkle();
    fig_gossip();
    fig_lww();
    fig_hlc();
    fig_availability();
    fig_detectors();
    fig_swim();
    print("done in {:.0f} s", now() - start);
}
