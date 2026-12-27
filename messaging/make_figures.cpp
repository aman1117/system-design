/// Draws every figure in messaging/README.md from this folder's own simulations (fixed seeds), and
/// prints the numbers that the README quotes.
///
///     ./run messaging/make_figures
#include "common/plot.hpp"
#include "messaging/consumer_group.hpp"
#include "messaging/log_broker.hpp"
#include "messaging/outbox.hpp"
#include "messaging/sizing.hpp"
#include "messaging/work_queue.hpp"

using namespace messaging;
using namespace lab::plot;

namespace {

const std::string BLUE = "C0", ORANGE = "C1", GREEN = "C2", RED = "C3", GREY = "#777777";

void save(Figure& fig, const std::string& name) { fig.save("messaging/images/" + name + ".svg"); }

template <class T>
Vec thousands(const std::vector<T>& v) {
    Vec out;
    for (const T& x : v) out.push_back(static_cast<double>(x) / 1000);
    return out;
}
/// n evenly spaced numbers from lo to hi.
Vec spaced(double lo, double hi, int n) {
    Vec v;
    for (int i = 0; i < n; ++i) v.push_back(lo + (hi - lo) * i / (n - 1));
    return v;
}
template <class T>
std::vector<T> without_first(const std::vector<T>& v) {
    return {v.begin() + 1, v.end()};
}

void consumer_lag() {
    Figure fig(10.5, 4.3);
    const auto ax = fig.subplots(1, 2);
    const auto draw = [&](int consumers, const std::string& line_color, const std::string& legend_entry) {
        const LagCurve l = simulate_lag(consumers);
        ax[0]->plot(l.time, thousands(l.lag), color(line_color), lw(2.2), label(legend_entry));
    };
    draw(3, RED, "3 consumers");
    draw(4, ORANGE, "4 consumers");
    draw(5, BLUE, "5 consumers");
    draw(6, GREEN, "6, 12 or 16 consumers");  // all three give the same flat line
    draw(12, GREEN, "");
    draw(16, GREEN, "");
    ax[0]->set_title("12 partitions x 1,000 msg/s, 2,500 msg/s per consumer");
    ax[0]->legend(loc("upper left"));

    struct Case {
        int consumers;
        double timeout;
        std::string color, style;
    };
    for (const Case& k : {Case{8, 10, GREEN, "-"}, Case{8, 45, ORANGE, "--"}, Case{6, 10, RED, ":"}}) {
        const LagCurve l = simulate_lag(k.consumers, {.duration = 120, .crash_at = 20, .session_timeout = k.timeout});
        ax[1]->plot(l.time, thousands(l.lag), color(k.color), ls(k.style), lw(2.2),
                    label(f("{} consumers, session.timeout {:.0f} s", k.consumers, k.timeout)));
        print("    lag {} consumers, timeout {:.0f}s: peak {:,.0f}, end {:,.0f}", k.consumers, k.timeout,
              *std::max_element(l.lag.begin(), l.lag.end()), l.lag.back());
    }
    ax[1]->axvline(20, color(GREY), lw(0.9));
    ax[1]->text(17.5, 45, "one consumer dies", color(GREY), rotation(90), ha("right"), va("center"));
    ax[1]->set_title("One consumer crashes at t = 20 s");
    ax[1]->set_ylim(-4, 155);  // room for the legend above the curves
    ax[1]->legend(loc("upper left"));
    for (Axes* a : ax) a->set_xlabel("time (s)").set_ylabel("total consumer lag (thousand messages)").grid();
    save(fig, "consumer_lag");
}

void batching_linger() {
    Figure fig(12.5, 4.3);
    const auto ax = fig.subplots(1, 3);
    Vec bytes, kilobytes;
    for (const double exponent : spaced(2, 6.3, 60))
        bytes.push_back(std::pow(10, exponent)), kilobytes.push_back(bytes.back() / 1024);
    for (const double cost : {0.2, 1.0, 5.0}) {
        Vec mb_s;
        for (const double b : bytes) mb_s.push_back(batching_throughput(b, {.request_cost_ms = cost}));
        ax[0]->plot(kilobytes, mb_s, lw(2.2), label(f("{:g} ms per request", cost)));
    }
    ax[0]->axhline(100, color(GREY), ls(":"), lw(1.2));
    ax[0]->set_xscale("log").set_title("Model: throughput of one connection");
    ax[0]->set_xlabel("batch size (KB = 1,024 bytes)").set_ylabel("throughput (MB/s), link = 100 MB/s");
    ax[0]->legend(loc("upper left"));

    const std::vector<int> rates = {200, 500, 1000, 2000, 4000, 6000, 8000, 10000, 12000, 13000};
    for (const double linger : {0.0, 5.0, 20.0}) {
        Vec latency, batch;
        std::vector<std::string> shown;
        for (const int rate : rates) {
            const LingerResult r = simulate_linger(rate, linger, {.n = 8000});
            latency.push_back(r.mean_ms), batch.push_back(r.mean_batch);
            shown.push_back(f("{:.2f}", r.mean_ms));
        }
        const std::string who = f("linger.ms = {:g}", linger);
        ax[1]->plot(thousands(rates), latency, "o-", ms(4), lw(1.8), label(who));
        ax[2]->plot(thousands(rates), batch, "o-", ms(4), lw(1.8), label(who));
        print("    linger {:g}: mean latency {} ms at {}", linger, shown, rates);
    }
    ax[1]->set_yscale("log").set_title("Simulated: send-to-ack latency").set_ylabel("mean latency (ms, log scale)");
    ax[1]->set_ylim(0.9, 20).set_yticks({1, 2, 5, 10, 20});
    ax[2]->set_title("Simulated: records per request").set_ylabel("mean batch (records, at most 16)");
    ax[2]->set_ylim(0, 17).set_yticks({0, 4, 8, 12, 16});
    for (Axes* a : {ax[1], ax[2]}) a->set_xlabel("offered load (thousand 1 KB records/s)");
    ax[1]->legend(loc("upper right"));
    ax[2]->legend(loc("lower right"));
    for (Axes* a : ax) a->grid();
    save(fig, "batching_linger");
}

void acks_loss() {
    const int trials = 200, writes = trials * 600;
    std::vector<std::string> settings, bar_colors;
    Vec lost, errors;
    for (const LossRow& r : loss_table(trials)) {
        print("    acks={} min_isr={} unclean={}: lost {} / {}, errors {}, offline {} ms", name(r.acks), r.min_isr,
              r.unclean, r.sum.lost, r.sum.acked, r.sum.errors, r.sum.offline_ms);
        settings.push_back(f("acks={}\nmin.isr={}{}", name(r.acks), r.min_isr, r.unclean ? "\nunclean" : ""));
        lost.push_back(1e5 * r.sum.lost / r.sum.acked);
        errors.push_back(100.0 * r.sum.errors / writes);
        bar_colors.push_back(r.sum.lost > 0 ? RED : GREEN);
    }
    Figure fig(11, 4.6);
    const auto ax = fig.subplots(1, 2);
    ax[0]->bar(settings, lost, 0.72, colors(bar_colors));
    ax[1]->bar(settings, errors, 0.72, color(BLUE));
    for (std::size_t i = 0; i < settings.size(); ++i) {
        const auto x = static_cast<double>(i);
        ax[0]->text(x, lost[i], f("{:,.0f}", lost[i]), ha("center"), va("bottom"), offset(0, 2), bold(),
                    color(bar_colors[i]));
        ax[1]->text(x, errors[i], f("{:.1f}%", errors[i]), ha("center"), va("bottom"), offset(0, 2));
    }
    ax[0]->set_title("Acknowledged writes lost (200 random failure histories)");
    ax[0]->set_ylabel("lost per 100,000 acknowledged writes").set_ylim(0, 1400);
    ax[1]->set_title("The price: produce requests refused or unavailable");
    ax[1]->set_ylabel("% of produce attempts that got an error").set_ylim(0, 5.7);
    for (Axes* a : ax) a->grid(true, "y");
    save(fig, "acks_loss");
}

void commit_interval() {
    const std::vector<int> ks = {1, 2, 5, 10, 20, 50, 100};
    Vec duplicated, lost, model_duplicated, model_lost;  // per crash
    for (const int k : ks) {
        double duplicates = 0, crashes = 0, losses = 0, crashes_amo = 0;
        for (int seed = 0; seed < 10; ++seed) {
            const ConsumptionOptions one = {
                .n_messages = 4000, .n_partitions = 1, .n_consumers = 1, .p_crash = 0.002, .seed = seed};
            ConsumptionOptions alo = one, amo = one;
            alo.commit_every = k;
            amo.mode = Semantics::AtMostOnce, amo.batch = k;
            const Consumption a = simulate_consumption(alo), b = simulate_consumption(amo);
            duplicates += a.duplicates, crashes += a.crashes;
            losses += b.lost, crashes_amo += b.crashes;
        }
        duplicated.push_back(duplicates / crashes), lost.push_back(losses / crashes_amo);
        model_duplicated.push_back((k + 1) / 2.0), model_lost.push_back((k - 1) / 2.0);
        print(
            "    commit every {}: {:.1f} duplicates per crash ({:.0f} crashes); "
            "at-most-once batch {}: {:.1f} lost per crash",
            k, duplicated.back(), crashes, k, lost.back());
    }
    Figure fig(10.5, 4.5);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(ks, duplicated, "o-", lw(2.2), color(BLUE), label("measured (10 runs x 4,000 messages)"));
    ax[0]->plot(ks, model_duplicated, "k--", lw(1.4), label("model: (k + 1) / 2"));
    ax[0]->set_title("At-least-once: duplicates per consumer crash");
    ax[0]->set_xlabel("commit every k records").set_ylabel("duplicate deliveries per crash");
    ax[1]->plot(ks, duplicated, "o-", lw(2.2), color(BLUE), label("at-least-once: duplicates per crash"));
    // k = 1 loses nothing, and a log axis cannot show 0.
    ax[1]->plot(without_first(ks), without_first(lost), "o-", lw(2.2), color(RED),
                label("at-most-once: lost per crash"));
    ax[1]->plot(without_first(ks), without_first(model_lost), "k:", lw(1.6), label("model: (k - 1) / 2 lost"));
    ax[1]->set_title("Same knob, opposite failure");
    ax[1]->set_xlabel("k (records per commit / per batch)").set_ylabel("messages per crash");
    for (Axes* a : ax) {
        a->set_xscale("log").set_yscale("log").set_ylim(0.4, 80);
        a->set_xticks({1, 2, 5, 10, 20, 50, 100}).set_yticks({0.5, 1, 2, 5, 10, 20, 50});
        a->grid().legend(loc("upper left"));
    }
    save(fig, "commit_interval");
}

void sizing() {
    Figure fig(10.5, 4.3);
    const auto ax = fig.subplots(1, 2);
    const Vec targets = spaced(10, 1000, 100), ingress = spaced(5, 300, 60);
    for (const double c : {1.0, 5.0, 20.0}) {
        Vec n;
        for (const double t : targets) n.push_back(partitions_needed(t, 10, c));
        ax[0]->plot(targets, n, lw(2.2), label(f("consumer: {:g} MB/s per partition", c)));
    }
    ax[0]->set_title("Partitions = max(T/p, T/c), producer p = 10 MB/s");
    ax[0]->set_xlabel("target topic throughput T (MB/s)").set_ylabel("partitions needed");
    const std::vector<std::pair<double, std::string>> retentions = {{1, ":"}, {7, "-"}, {30, "--"}};
    for (const auto& [days, style] : retentions) {
        Vec n;
        for (const double avg : ingress) {
            const Workload w = {.peak_in_mb_s = 3 * avg, .avg_in_mb_s = avg, .retention_days = days};
            n.push_back(size_cluster(w).brokers);
        }
        ax[1]->plot(ingress, n, ls(style), lw(2.2), label(f("retention {:.0f} d", days)));
    }
    ax[1]->set_title("Brokers needed (RF 3, 3 groups, peak = 3 x average)");
    ax[1]->set_xlabel("average ingress (MB/s)").set_ylabel("brokers (max of the budgets, + 1)");
    for (Axes* a : ax) a->grid().legend(loc("upper left"));
    save(fig, "sizing");
}

void latency_cdf() {
    const LatencySamples one = e2e_latency_samples(Acks::One), all = e2e_latency_samples(Acks::All);
    const LatencySamples smooth = e2e_latency_samples(Acks::All, {.p_stall = 0});
    struct Curve {
        Vec ms;
        std::string label, color, style;
        double width;
    };
    Figure fig(11, 4.6);
    const auto ax = fig.subplots(1, 2);
    for (Curve& c : std::vector<Curve>{{one.ack, "producer ack, acks=1", BLUE, "-", 2.2},
                                       {all.ack, "producer ack, acks=all", ORANGE, "-", 3.6},
                                       {all.end_to_end, "end-to-end to consumer (either acks)", GREEN, "--", 1.8},
                                       {smooth.end_to_end, "end-to-end, no follower stalls", RED, ":", 2.0}}) {
        print("    {}: p50 {:.2f} ms, p99 {:.2f} ms, p99.9 {:.2f} ms", c.label, sample_percentile(c.ms, 50),
              sample_percentile(c.ms, 99), sample_percentile(c.ms, 99.9));
        std::sort(c.ms.begin(), c.ms.end());
        Vec faster, slower;
        const auto n = static_cast<double>(c.ms.size());
        for (double i = 1; i <= n; ++i) faster.push_back(i / n), slower.push_back((n - i + 1) / n);
        ax[0]->plot(c.ms, faster, color(c.color), ls(c.style), lw(c.width), label(c.label));
        ax[1]->plot(c.ms, slower, color(c.color), ls(c.style), lw(c.width), label(c.label));
    }
    ax[0]->set_title("Model: latency CDF (linger 5 ms, 2 followers)").set_ylabel("fraction of records faster");
    ax[0]->legend(loc("upper left"), fontsize(9)).set_ylim(-0.03, 1.42).set_yticks({0, 0.25, 0.5, 0.75, 1});
    ax[1]->set_yscale("log").set_title("The tail: 1% of follower fetches stall up to 40 ms");
    ax[1]->set_ylabel("fraction of records slower (log scale)").legend(loc("lower left"), fontsize(9));
    ax[1]->set_ylim(5e-6, 1.6).yformat([](double v) { return f("{:g}%", 100 * v); });
    for (const auto& [slower, text] : {std::pair(1e-2, "p99"), std::pair(1e-3, "p99.9")}) {
        ax[1]->axhline(slower, color(GREY), ls(":"), lw(1.2));
        ax[1]->text(0.24, slower * 1.15, text, color(GREY));
    }
    for (Axes* a : ax) {
        a->set_xscale("log").set_xlim(0.2, 60).set_xlabel("latency (ms, log scale)").grid();
        a->set_xticks({0.2, 0.5, 1, 2, 5, 10, 20, 50});
    }
    save(fig, "latency_cdf");
}

void outbox_consistency() {
    const Vec crash_rates = {0, 0.02, 0.05, 0.1, 0.2, 0.3};
    struct Line {
        Publish mode;
        std::string label, color, format;
        double size;  // the larger marker stays visible where two curves lie on each other
    };
    Figure fig(10.5, 4.4);
    const auto ax = fig.subplots(1, 2);
    for (const Line& l : {Line{Publish::DualWrite, "dual write: save, then publish", BLUE, "o-", 9},
                          Line{Publish::DualWritePublishFirst, "dual write: publish, then save", ORANGE, "s--", 5},
                          Line{Publish::OutboxPoll, "outbox + polling relay", GREEN, "o-", 9},
                          Line{Publish::OutboxCdc, "outbox + CDC (WAL tail)", RED, "s--", 5}}) {
        Vec wrong, duplicated;  // per 1,000 orders
        for (const double p : crash_rates) {
            double orders = 0, disagree = 0, duplicates = 0;
            for (int seed = 0; seed < 5; ++seed) {
                const OutboxCounts c = simulate_outbox(l.mode, {.p_crash = p, .seed = seed});
                orders += c.orders, disagree += c.missing_events + c.phantom_events, duplicates += c.duplicate_events;
            }
            wrong.push_back(1000 * disagree / orders), duplicated.push_back(1000 * duplicates / orders);
        }
        ax[0]->plot(crash_rates, wrong, l.format, color(l.color), ms(l.size), lw(2), label(l.label));
        ax[1]->plot(crash_rates, duplicated, l.format, color(l.color), ms(l.size), lw(2), label(l.label));
        print("    {}: inconsistent per 1000 orders {:.0f} at p=0.1, duplicates {:.0f}", name(l.mode), wrong[3],
              duplicated[3]);
    }
    ax[0]->set_title("Database and event stream disagree").set_ylabel("missing + phantom events per 1,000 orders");
    ax[1]->set_title("The price: duplicate events (the inbox absorbs them)");
    ax[1]->set_ylabel("duplicate events per 1,000 orders");
    for (Axes* a : ax) a->set_xlabel("crash probability at each crash point").grid().legend(loc("upper left"));
    save(fig, "outbox_consistency");
}

void rebalance_moves() {
    const Partitions tps = partitions_of("t", 24);
    std::vector<int> sizes;  // of the group: 1 .. 12, then back to 1
    for (int n = 1; n <= 12; ++n) sizes.push_back(n);
    for (int n = 11; n >= 1; --n) sizes.push_back(n);
    Vec change;  // 1, 2, ...: the x axis
    std::vector<std::string> change_names;
    for (std::size_t i = 1; i < sizes.size(); ++i) {
        change.push_back(static_cast<double>(i));
        change_names.push_back(f("{}→{}", sizes[i - 1], sizes[i]));
    }
    Figure fig(10.5, 4.5);
    Axes& ax = fig.axes();
    Dict<std::string, int> totals;
    Vec minimum;
    for (const auto& [assignor, assign] : assignors()) {
        Members members = {"c00"};
        int next_id = 1;
        Assignment previous = assign(members, tps, {});
        Vec moves;
        minimum.clear();
        for (std::size_t i = 1; i < sizes.size(); ++i) {
            if (sizes[i] > sizes[i - 1]) members.push_back(f("c{:02d}", next_id++));
            else members.erase(members.begin() + std::ssize(members) / 2);  // a consumer in the middle leaves
            const Assignment now = assign(members, tps, previous);
            moves.push_back(moved(previous, now));
            minimum.push_back(min_moves_bruteforce(members, tps, previous));
            previous = now;
        }
        totals[assignor] = static_cast<int>(total(moves));
        const std::string shown = assignor == "roundrobin" ? "round-robin" : assignor;
        ax.plot(change, moves, "o-", lw(2.2), ms(5), label(f("{} (total {})", shown, totals[assignor])));
    }
    ax.plot(change, minimum, "k:", lw(1.8),
            label(f("minimum possible for sticky's history (total {:.0f})", total(minimum))));
    ax.set_xticks(change, change_names, rotation(55), fontsize(9.5));
    ax.set_title("24 partitions: partitions that change owner per membership change");
    ax.set_xlabel("group size change (consumers)").set_ylabel("partitions moved").set_ylim(0, 29);
    ax.grid().legend(loc("upper center"), ncol(2));
    print("    total moves over {} changes: {}", change.size(), totals);
    save(fig, "rebalance_moves");
}

void backlog() {
    Figure fig(10.5, 4.3);
    const auto ax = fig.subplots(1, 2);
    ax[0]->axvspan(60, 120, color(RED), alpha(0.12), label("consumer outage (60 s)"));
    for (const double h : {0.1, 0.25, 0.5, 1.0}) {
        const BacklogResult r = simulate_backlog({.headroom = h});
        ax[0]->plot(spaced(0, 899, 900), thousands(r.backlog), lw(2.2),
                    label(f("headroom {:.0%}: drained in {} s", h, *r.drain_time)));
    }
    ax[0]->set_title("Backlog after a 60 s outage, 100 msg/s arriving");
    ax[0]->set_xlabel("time (s)").set_ylabel("messages waiting (thousands)").legend(loc("upper right"));

    const Vec headroom = {0.05, 0.1, 0.25, 0.5, 1, 2};
    Vec percent;
    std::vector<std::string> percent_names;
    for (const double h : headroom) percent.push_back(100 * h), percent_names.push_back(f("{:.0%}", h));
    for (const ServeOrder order : {ServeOrder::Fifo, ServeOrder::Lifo}) {
        const bool fifo = order == ServeOrder::Fifo;
        Vec on_time;
        std::vector<std::string> shown;
        for (const double h : headroom) {
            on_time.push_back(100 * simulate_backlog({.headroom = h, .order = order}).within_sla);
            shown.push_back(f("{:.0f}%", on_time.back()));
        }
        ax[1]->plot(percent, on_time, fifo ? "o-" : "s--", lw(2.2), color(fifo ? BLUE : ORANGE),
                    label(fifo ? "FIFO: oldest message first" : "LIFO: newest message first"));
        print("    {}: within 30 s SLA {} for headroom {}", fifo ? "fifo" : "lifo", shown, headroom);
    }
    ax[1]->set_xscale("log").set_xticks(percent, percent_names);
    ax[1]->set_title("Messages served within a 30 s SLA").set_ylim(0, 103);
    ax[1]->set_xlabel("capacity headroom over the arrival rate (log scale)").set_ylabel("% served within 30 s");
    ax[1]->legend(loc("lower right"));
    for (Axes* a : ax) a->grid();
    save(fig, "backlog");
}

}  // namespace

int main() {
    print("Drawing messaging figures:");
    consumer_lag();
    batching_linger();
    acks_loss();
    commit_interval();
    sizing();
    latency_cdf();
    outbox_consistency();
    rebalance_moves();
    backlog();
}
