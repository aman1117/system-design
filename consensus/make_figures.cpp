/// Draws every figure in consensus/README.md from the module's own simulations (deterministic seeds,
/// simulated time). Output: consensus/images/*.svg.
///
///     ./run consensus/make_figures
#include "common/plot.hpp"
#include "consensus/experiments.hpp"
#include "consensus/lock.hpp"
#include "consensus/quorum_latency.hpp"
#include "consensus/two_pc.hpp"

using namespace consensus;
using namespace lab::plot;

namespace {

void save(Figure& fig, const std::string& name) { fig.save("consensus/images/" + name + ".svg"); }

/// Two figures share the election trials.
const Elections& elections(double lo, double hi) {
    static std::map<std::pair<double, double>, Elections> done;
    const auto [it, is_new] = done.try_emplace({lo, hi});
    if (is_new) it->second = election_times({lo, hi});
    return it->second;
}

/// Empirical CDF: after each value, the fraction of `total` that is no larger.
template <class... O> void cdf(Axes& ax, std::vector<double> values, double total, const O&... options) {
    std::sort(values.begin(), values.end());
    std::vector<double> fraction;
    for (std::size_t i = 1; i <= values.size(); ++i) fraction.push_back(static_cast<double>(i) / total);
    ax.step(values, fraction, where("post"), options...);
}

void fig_election_cdf() {
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    for (const double hi : {150, 151, 155, 175, 200, 300}) {
        const Elections& e = elections(150, hi);
        const std::string late = e.unresolved ? f(" ({} of 200 need > 10 s)", e.unresolved) : "";
        cdf(*ax[0], e.times, 200, label(f("150-{:.0f} ms{}", hi, late)));
    }
    ax[0]->set_xscale("log").set_xlim(50, 12'000).set_ylim(0, 1.45).set_yticks({0, 0.2, 0.4, 0.6, 0.8, 1.0});
    ax[0]->set_xlabel("time from leader crash to new leader (ms, log scale)");
    ax[0]->set_ylabel("fraction of 200 trials");
    ax[0]->set_title("Randomization: same 150 ms minimum, different spread");
    ax[0]->legend(loc("upper center"), ncol(2)).grid();
    for (const auto& [lo, hi] : std::vector<Point>{{12, 24}, {25, 50}, {50, 100}, {100, 200}, {150, 300}})
        cdf(*ax[1], elections(lo, hi).times, 200, label(f("{:.0f}-{:.0f} ms", lo, hi)));
    ax[1]->set_xlabel("time from leader crash to new leader (ms)");
    ax[1]->set_ylabel("fraction of 200 trials");
    ax[1]->set_title("Scaling the timeout: down time vs timeout (one-way delay 1-5 ms)");
    ax[1]->legend(loc("lower right"), title("election timeout")).grid();
    save(fig, "election_cdf");
}

void fig_split_votes() {
    std::vector<double> x, split, terms, down;
    std::vector<std::string> names;
    for (const double spread : {0, 1, 2, 5, 10, 25, 50, 100, 150}) {
        const Elections& e = elections(150, 150 + spread);
        x.push_back(static_cast<double>(x.size()));
        names.push_back(f("+{:.0f}", spread));
        split.push_back(100 * e.split());
        terms.push_back(e.mean_terms());
        down.push_back(rank_percentile(e.capped_times(10'000.0), 50) / 150.0);
    }
    Figure fig(12, 4.4);
    const auto ax = fig.subplots(1, 2);
    ax[0]->bar(x, split, 0.8, color("tab:red"), alpha(0.8));
    for (std::size_t i = 0; i < x.size(); ++i)
        ax[0]->text(x[i], split[i] + 1.5, f("{:.0f}%", split[i]), ha("center"), fontsize(9.5));
    ax[0]->set_xticks(x, names).set_ylim(0, 105);
    ax[0]->set_xlabel("election timeout spread above 150 ms (ms)");
    ax[0]->set_ylabel("elections needing > 1 term (%)");
    ax[0]->set_title("Split votes vs timeout randomization (5 servers)").grid(true, "y");
    ax[1]->plot(x, terms, "o-", label("mean terms per election"));
    ax[1]->plot(x, down, "s--", label("median down time / 150 ms"));
    ax[1]->set_yscale("log").set_xticks(x, names);
    ax[1]->set_xlabel("election timeout spread above 150 ms (ms)");
    ax[1]->set_ylabel("ratio (log scale)");
    ax[1]->set_title("Cost of too little randomness").legend().grid(true, "both", true);
    save(fig, "split_votes");
}

void fig_commit_latency() {
    const std::vector<int> sizes = {3, 5, 7, 9};
    std::vector<double> raft50, raft99, all50, all99;
    for (const int n : sizes) {
        const std::vector<double> raft = commit_latencies(n, 10.0), all = wait_for_k_latencies(n, 10.0, n - 1);
        raft50.push_back(rank_percentile(raft, 50)), raft99.push_back(rank_percentile(raft, 99));
        all50.push_back(rank_percentile(all, 50)), all99.push_back(rank_percentile(all, 99));
    }
    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    ax.plot(sizes, all99, "s--", color("tab:orange"), label("wait for ALL replicas, p99"));
    ax.plot(sizes, all50, "s-", color("tab:orange"), label("wait for ALL replicas, p50"));
    ax.plot(sizes, raft99, "o--", color("tab:blue"), label("Raft (majority), p99"));
    ax.plot(sizes, raft50, "o-", color("tab:blue"), label("Raft (majority), p50"));
    const double above = 7, below = -15;  // points from the marker to its number
    const auto numbers = [&](const std::vector<double>& ys, const std::string& c, double side, double last_side) {
        for (std::size_t i = 0; i < sizes.size(); ++i)
            ax.text(sizes[i], ys[i], f("{:.1f}", ys[i]), offset(0, i + 1 < sizes.size() ? side : last_side),
                    ha("center"), color(c), fontsize(10));
    };
    numbers(all99, "tab:orange", above, above);
    numbers(all50, "tab:orange", below, above);  // at 9 servers the two middle lines cross
    numbers(raft99, "tab:blue", above, below);
    numbers(raft50, "tab:blue", below, below);
    ax.set_xticks({3, 5, 7, 9}).set_ylim(5, 42);
    ax.set_xlabel("cluster size (servers)");
    ax.set_ylabel("commit latency (ms)");
    ax.set_title("Commit latency vs cluster size (lognormal link delays, median RTT about 10 ms)");
    ax.legend(loc("upper left"), ncol(2)).grid();
    save(fig, "commit_latency");
}

void fig_throughput() {
    const std::vector<int> batches = {1, 4, 16, 64, 256, 1024, 4096};
    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    std::vector<double> no_limit;
    const DrainOptions times;
    for (const int b : batches) no_limit.push_back(b / (times.rtt + times.fsync) * 1000);
    ax.plot(batches, no_limit, "k:", label("B / (RTT + fsync), no bandwidth limit"));
    for (const auto& [n, style] : {std::pair(3, "C0o-"), std::pair(5, "C1s-"), std::pair(7, "C2^-")}) {
        std::vector<double> ys;
        for (const int b : batches) ys.push_back(drain_throughput(n, b));
        ax.plot(batches, ys, style, label(f("{} servers", n)));
    }
    for (const auto& [n, c] : {std::pair(3, "C0"), std::pair(7, "C2")}) {
        const double cap = uplink_cap(n);
        ax.axhline(cap, color(c), alpha(0.5), lw(1));
        ax.text(1, cap * 1.12, f("uplink cap, {} servers: {:,.0f}k/s", n, cap / 1e3), fontsize(10), color(c));
    }
    ax.set_xscale("log").set_yscale("log").set_xticks(to_vec(batches), {"1", "4", "16", "64", "256", "1,024", "4,096"});
    ax.set_yticks({1e3, 1e4, 1e5, 1e6}, {"1k", "10k", "100k", "1M"});
    ax.set_xlabel("max entries per AppendEntries (batch size B, log scale)");
    ax.set_ylabel("committed entries per second (log)");
    ax.set_title("Throughput vs batching (RTT 0.5 ms, fsync 1 ms, 100-byte entries, 1 Gb/s)");
    ax.legend(loc("lower right")).grid();
    save(fig, "throughput_batch");
}

void fig_partition() {
    const PartitionTimeline tl = partition_timeline();
    const auto seconds = [](double ms) { return ms / 1000; };
    std::vector<double> t;
    for (std::size_t i = 0; i <= tl.minority_rate.size(); ++i) t.push_back(seconds(static_cast<double>(i) * tl.bin_ms));
    const auto closed = [](std::vector<double> rate) {  // draw the last bin to its end
        rate.push_back(rate.back());
        return rate;
    };
    Figure fig(11, 4.6);
    Axes& ax = fig.axes();
    ax.axvspan(seconds(tl.t_cut), seconds(tl.t_heal), color("#e4e4e4"), label("partition"));
    ax.step(t, closed(tl.majority_rate), where("post"), lw(2), color("C0"),
            label(f("clients on the majority side ({})", join(tl.majority, ", "))));
    ax.step(t, closed(tl.minority_rate), where("post"), lw(2), color("C1"),
            label(f("clients with the old leader ({})", join(tl.minority, ", "))));
    for (const auto& [term, at] : tl.elected_at) {
        if (at < tl.t_cut) continue;
        ax.axvline(seconds(at), color("tab:green"), ls("--"), lw(1.2));
        ax.text(seconds(at) + 0.04, 25,
                f("new leader {}: term {},\n{:.0f} ms after the cut", tl.leaders.at(term), term, at - tl.t_cut),
                fontsize(10), color("tab:green"));
    }
    ax.set_xlim(0, seconds(tl.t_end)).set_ylim(0, 190);
    ax.set_xlabel("time (s)");
    ax.set_ylabel("successful writes per second");
    ax.set_title("A partition: the majority side keeps working; the minority side stops");
    ax.legend(loc("upper center"), ncol(3)).grid();
    save(fig, "partition_availability");
}

void fig_geo() {
    const std::vector<PlacementCost> rows = table();
    std::vector<double> y, best, worst, farthest;
    std::vector<std::string> names;
    for (const PlacementCost& r : rows) {
        y.push_back(static_cast<double>(y.size()));
        names.push_back(r.name);
        best.push_back(r.best), worst.push_back(r.worst), farthest.push_back(r.farthest);
    }
    Figure fig(11, 4.8);
    Axes& ax = fig.axes();
    const double h = 0.27;
    const auto bars = [&](const std::vector<double>& ms, double shift, const std::string& c, const std::string& what) {
        std::vector<double> at;
        for (const double v : y) at.push_back(v + shift);
        ax.barh(at, ms, h, color(c), label(what));
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const std::string leader = shift < 0 ? " (leader " + rows[i].leader + ")" : "";
            ax.text(ms[i] + 2.5, at[i], f("{:.1f} ms{}", ms[i], leader), va("center"), fontsize(9.5));
        }
    };
    bars(best, -h, "C0", "commit, best leader placement");
    bars(worst, 0, "C1", "commit, worst leader placement");
    bars(farthest, h, "C2", "write seen by the farthest client (best leader)");
    ax.set_yticks(y, names).invert_y().set_xlim(0, 290);
    ax.set_xlabel("latency (ms), from approximate inter-region RTTs + 0.5 ms fsync");
    ax.set_title("Where the replicas live sets the price of every write");
    ax.legend(loc("upper right")).grid(true, "x");
    save(fig, "geo_latency");
}

void fig_stale_read() {
    const StaleRead found = find_stale_read().value();
    const Op bad = found.verdict.culprits[0];
    const double lo = bad.invoke - 450, hi = *bad.response + 120;
    std::vector<Op> ops;
    std::set<std::string> clients;
    for (const Op& o : found.history)
        if (o.key == bad.key && o.invoke < hi && o.response.value_or(INF) > lo)
            ops.push_back(o), clients.insert(o.process);
    Figure fig(12, 4.2);
    Axes& ax = fig.axes();
    for (const Op& o : ops) {
        const auto row = static_cast<double>(std::distance(clients.begin(), clients.find(o.process)));
        const double from = std::max(o.invoke, lo), to = std::min(o.response.value_or(INF), hi);
        const bool is_bad = o.process == bad.process && o.invoke == bad.invoke;
        const std::string fill = is_bad ? "tab:red" : o.kind == Kind::Put ? "tab:blue" : "#8c8c8c";
        ax.rect(from, row - 0.07, to - from, 0.14, fc(fill));
        std::string what = name(o.kind) + " ";
        if (o.kind == Kind::Put) what += show(o.a);
        if (o.kind == Kind::Get) what += "→ " + show(o.result);
        if (o.kind == Kind::Cas) what += show(o.a) + " → " + show(o.b) + ": " + show(o.result);
        ax.text((from + to) / 2, row + 0.17, what, ha("center"), fontsize(10.5), color(is_bad ? "tab:red" : "#1a1a1a"));
    }
    std::vector<double> rows;
    std::vector<std::string> names;
    for (const std::string& c : clients)
        rows.push_back(static_cast<double>(rows.size())), names.push_back("client " + c);
    ax.set_yticks(rows, names).set_ylim(-0.5, static_cast<double>(rows.size()) - 0.4).set_xlim(lo, hi);
    ax.set_xlabel("simulated time (ms): each bar is one operation, invocation to response");
    ax.set_title(
        f("Reads served from a leader's local state (seed {}): the red read cannot be placed anywhere", found.seed));
    ax.grid(true, "x");
    save(fig, "stale_read");
}

void fig_fencing() {
    const std::vector<double> pauses = {0, 250, 500, 750, 1000, 1250, 1500, 2000, 3000};
    Figure fig(10, 4.6);
    Axes& ax = fig.axes();
    const std::vector<std::tuple<Fencing, std::string, std::string>> lines = {
        {Fencing::None, "o-", "lease only (no fencing)"},
        {Fencing::Writes, "s-", "fencing on writes only"},
        {Fencing::All, "^-", "fencing on every access"}};
    for (const auto& [fencing, style, what] : lines) {
        std::vector<double> lost_per_1000;
        for (const double max_pause : pauses) {
            double lost = 0, acked = 0;
            for (int seed = 0; seed < 4; ++seed) {
                const LockStats s =
                    simulate(fencing, max_pause, {.seed = seed, .pause_prob = 0.1, .duration = 40'000.0});
                lost += static_cast<double>(s.lost), acked += static_cast<double>(s.acked);
            }
            lost_per_1000.push_back(1000 * lost / std::max(1.0, acked));
        }
        ax.plot(pauses, lost_per_1000, style, label(what));
    }
    ax.axvline(1000, color("#777777"), ls("--"), lw(1.2));
    ax.text(1020, 0.92, "lease = 1,000 ms", xdata_yaxes(), fontsize(10));
    ax.set_xlabel("maximum pause length (ms); 10% of steps pause for U(0, max)");
    ax.set_ylabel("lost updates per 1,000 acknowledged");
    ax.set_title("A lease alone cannot protect a resource from a paused client");
    ax.legend(loc("upper left")).grid();
    save(fig, "fencing");
}

void fig_two_pc() {
    const std::vector<std::pair<std::string, TransactionOptions>> variants = {
        {"single coordinator, down 50-2,000 ms", {}},
        {"+ cooperative termination", {.cooperative = true}},
        {"coordinator replicated by consensus (fail-over 150-300 ms)", {.downtime = {150.0, 300.0}}}};
    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    for (const auto& [name, options] : variants) {
        std::vector<double> holds;
        for (int seed = 0; seed < 2000; ++seed)
            if (const double ms = run_transaction(seed, options).lock_hold_ms; ms > 0) holds.push_back(ms);
        cdf(ax, holds, static_cast<double>(holds.size()),
            label(f("{}, p99 {:,.0f} ms", name, rank_percentile(holds, 99))));
    }
    ax.set_xscale("log");
    ax.set_xlabel("how long a prepared participant holds its locks (ms, log scale)");
    ax.set_ylabel("fraction of transactions");
    ax.set_title("2PC blocks while the coordinator is down (2,000 transactions, crash at a random moment)");
    ax.legend(loc("lower right")).grid();
    save(fig, "two_pc_lock_hold");
}

}  // namespace

int main() {
    fig_election_cdf();
    fig_split_votes();
    fig_commit_latency();
    fig_throughput();
    fig_partition();
    fig_geo();
    fig_stale_read();
    fig_fencing();
    fig_two_pc();
}
