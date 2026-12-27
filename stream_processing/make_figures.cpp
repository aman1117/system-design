/// Draw the pictures used in stream_processing/README.md and save them to stream_processing/images/.
///
/// Every number in every figure is computed here by the module's own code:
///   - stream.hpp: out-of-order streams, the WindowOperator (watermark trade-off, lateness sweep),
///     window assigners, the backpressure simulation;
///   - mapreduce.hpp: the straggler / backup-task cluster model and the skewed join;
///   - checkpoint.hpp: crash-and-recover runs (replay vs checkpoint interval, exactly-once matrix);
///   - lakehouse.hpp: optimistic concurrency under contention, data skipping, small files.
///
///     ./run stream_processing/make_figures
#include "common/plot.hpp"
#include "common/stats.hpp"
#include "common/text.hpp"
#include "stream_processing/checkpoint.hpp"
#include "stream_processing/lakehouse.hpp"
#include "stream_processing/mapreduce.hpp"
#include "stream_processing/stream.hpp"

using namespace stream_processing;
using namespace lab::plot;

const std::string BLUE = "#1f77b4", RED = "#d62728", GREEN = "#2ca02c", ORANGE = "#ff7f0e", GREY = "#7f7f7f";

void save(Figure& fig, const std::string& name) { fig.save("stream_processing/images/" + name + ".svg"); }

/// "10:49 25:87 ...", for checking a curve in the terminal.
std::string pairs(const Vec& x, const Vec& y, const std::string& x_spec, const std::string& y_spec) {
    std::vector<std::string> parts;
    for (std::size_t i = 0; i < x.size(); ++i)
        parts.push_back(format_one(x[i], x_spec) + ":" + format_one(y[i], y_spec));
    return join(parts, " ");
}
std::vector<std::string> tick_names(const Vec& at) {
    std::vector<std::string> names;
    for (const double v : at) names.push_back(f("{:g}", v));
    return names;
}

void fig_event_vs_processing() {
    Vec event_time, arrival, watermark, delay;
    double newest = 0;
    for (const Event& e : make_stream({.seed = 1})) {
        event_time.push_back(e.event_time / 1000.0);
        arrival.push_back(e.arrival / 1000.0);
        newest = std::max(newest, event_time.back());
        watermark.push_back(newest - 2.0);
        delay.push_back(static_cast<double>(e.arrival - e.event_time));
    }
    Figure fig(12.5, 5);
    const auto ax = fig.subplots(1, 2);
    const double last = arrival.back();
    ax[0]->scatter(event_time, arrival, color(BLUE), ms(2.6), alpha(0.5), label("event (event time, arrival time)"));
    ax[0]->plot({0, last}, {0, last}, "--", color(GREY), lw(1.2), label("ideal: no delay"));
    ax[0]->plot(watermark, arrival, color(RED), lw(1.8), label("watermark W(t) = max event time - 2 s"));
    ax[0]->text(-1, 50, "above the red line: stragglers\nthat arrive after the watermark", color(BLUE), fontsize(10.5));
    ax[0]->set_xlabel("event time (s)").set_ylabel("processing (arrival) time (s)");
    ax[0]->set_title("Event time vs processing time: 3,000 events").legend(loc("upper left"));

    const auto [shortest, longest] = std::minmax_element(delay.begin(), delay.end());
    Vec edges;  // 49 bins of equal width on the log axis
    for (int i = 0; i < 50; ++i) edges.push_back(*shortest * std::pow(*longest / *shortest, i / 49.0));
    ax[1]->hist(delay, edges, color(BLUE), alpha(0.8));
    ax[1]->set_xscale("log");
    for (const auto& [q, c] : {std::pair(50, GREEN), std::pair(99, RED)}) {
        const double v = percentile(delay, q);
        ax[1]->axvline(v, "--", color(c), lw(2), label(f("p{} = {:,.0f} ms", q, v)));
    }
    ax[1]->set_xlabel("delay = arrival - event time (ms, log scale)").set_ylabel("events");
    ax[1]->set_title("The skew: a fast body and a long straggler tail").legend(loc("upper center"));
    save(fig, "event_vs_processing_time");
}

void fig_watermark_tradeoff() {
    struct Profile {
        std::string name, color;
        StreamOptions stream;
        bool above;  // where the labels go
    };
    const std::vector<Profile> profiles = {
        {"mobile clients: 2% stragglers delayed 2-15 s", BLUE, {.n = 15000, .seed = 11}, false},
        {"datacenter logs: jitter only, no stragglers",
         GREEN,
         {.n = 15000, .mean_jitter_ms = 100, .straggler_p = 0, .seed = 11},
         true}};
    const TumblingWindows windows(5000);
    Figure fig(10, 5.4);
    Axes& ax = fig.axes();
    for (const Profile& p : profiles) {
        const std::vector<Event> events = make_stream(p.stream);
        const View truth = batch_windows(events, windows);
        Vec latency_s, percent;
        std::vector<std::string> shown;
        for (const i64 delay : {0, 100, 250, 500, 1000, 2000, 4000, 8000, 12000, 16000}) {
            const OnTime r = on_time_completeness(run_operator(events, windows, delay), truth);
            latency_s.push_back(r.latency_ms / 1000);
            percent.push_back(100 * r.completeness);
            shown.push_back(f("D={}ms -> {:.2f}% @ {:.2f}s", delay, percent.back(), latency_s.back()));
            const bool named =
                delay == 0 || delay == 500 || delay == 2000 || delay == 8000 || (delay == 16000 && !p.above);
            if (named)
                ax.text(latency_s.back(), percent.back(), f("D = {:g} s", delay / 1000.0), offset(6, p.above ? 9 : -9),
                        va(p.above ? "bottom" : "top"), color(p.color), fontsize(10),
                        ha(delay == 16000 ? "right" : "left"));
        }
        print("    {}: {}", p.name, join(shown, ", "));
        ax.plot(latency_s, percent, "o-", color(p.color), lw(2), label(p.name));
    }
    ax.set_xlabel("mean on-time result latency after the window closes (s)")
        .set_ylabel("events included in the on-time result (%)");
    ax.set_title("Watermark delay D: completeness vs latency (5 s tumbling windows)");
    ax.set_ylim(95, 100.5).grid().legend(loc("lower right"), fontsize(10.5));
    save(fig, "watermark_tradeoff");
}

void fig_lateness() {
    const std::vector<Event> events = make_stream({.n = 15000, .seed = 12});
    const TumblingWindows windows(1000);
    const Vec lateness_s = {0, 1, 2, 4, 6, 8, 10, 12, 15, 20};
    Figure fig(12.5, 4.8);
    const auto ax = fig.subplots(1, 2);
    for (const auto& [delay, c] : {std::pair(500, BLUE), std::pair(2000, ORANGE), std::pair(5000, RED)}) {
        Vec dropped, peak;
        std::vector<std::string> dropped_text, peak_text;
        for (const double s : lateness_s) {
            const WindowOperator op = run_operator(events, windows, delay, static_cast<i64>(1000 * s));
            dropped.push_back(100.0 * static_cast<double>(op.side_output.size()) / static_cast<double>(events.size()));
            peak.push_back(static_cast<double>(op.peak_windows));
            dropped_text.push_back(f("{:.2f}", dropped.back()));
            peak_text.push_back(f("{}", op.peak_windows));
        }
        print("    D={}ms: dropped% {} | peak windows {}", delay, join(dropped_text, " "), join(peak_text, " "));
        ax[0]->plot(lateness_s, dropped, "o-", color(c), lw(2), label(f("watermark delay {:g} s", delay / 1000.0)));
        ax[1]->plot(lateness_s, peak, "o-", color(c), lw(2), label(f("watermark delay {:g} s", delay / 1000.0)));
    }
    ax[0]
        ->set_xlabel("allowed lateness (s)")
        .set_ylabel("events sent to the side output (%)")
        .set_title("Dropped as too late");
    ax[1]->set_xlabel("allowed lateness (s)").set_ylabel("peak windows held in state").set_ylim(0, std::nullopt);
    ax[1]->set_title("The price: state kept alive longer (3 keys, 1 s windows)");
    ax[0]->grid().legend(loc("upper right"));
    ax[1]->grid().legend(loc("upper left"));
    save(fig, "late_vs_lateness");
}

void fig_windows() {
    Random rng(4);  // 7 busy seconds, then 5 quiet ones, repeated
    std::vector<Event> events;
    Vec times;
    for (double t = 0;;) {
        t += rng.expovariate(1 / (std::fmod(t, 12) < 7 ? 0.35 : 3.0));
        if (t >= 30) break;
        const i64 ms = static_cast<i64>(t * 1000);
        events.push_back({static_cast<i64>(events.size()), "k", 1, ms, ms});
        times.push_back(t);
    }
    struct Assigner {
        std::string name;
        Windows windows;
        int lanes;
    };
    const std::vector<Assigner> assigners = {{"tumbling 5 s", TumblingWindows(5000), 1},
                                             {"sliding 10 s every 5 s", SlidingWindows(10000, 5000), 2},
                                             {"session, gap 2 s", SessionWindows(2000), 1}};
    Figure fig(12, 6);
    const auto ax = fig.subplots(3, 1, {{}, {1.35, 1.75, 1.35}});
    for (std::size_t k = 0; k < assigners.size(); ++k) {
        const auto& [name, windows, lanes] = assigners[k];
        const View view = batch_windows(events, windows);
        std::vector<std::string> lengths;
        int i = 0;
        for (const auto& [key, acc] : view) {  // sorted by window
            const double start = key.second.start / 1000.0, length = (key.second.end - key.second.start) / 1000.0;
            const double bottom = 0.5 + i % lanes * 0.55;
            ax[k]->rect(start, bottom, length, 0.45, fc(i % 2 ? "#ffd9b5" : "#b9d5ea"), ec("#333333"), lw(1));
            ax[k]->text(start + length / 2, bottom + 0.225, f("{}", acc.count), ha("center"), va("center"),
                        fontsize(11.5));
            lengths.push_back(f("{:.1f}", length));
            ++i;
        }
        ax[k]->plot(times, Vec(times.size(), 0.2), color("#111111"), ls("none"), marker("|"), ms(13), mew(1.3));
        ax[k]->set_yticks(Vec{}).set_ylim(0, 0.5 + lanes * 0.55).set_xlim(-5.5, 36).spines("left", false);
        ax[k]->set_title(f("{}: {} windows (numbers = events per window)", name, view.size()));
        print("    {}: {} events in {} windows of {} s", name, events.size(), view.size(), join(lengths, ", "));
    }
    ax[2]->set_xlabel("event time (s); black ticks = events of one key");
    save(fig, "windows");
}

double mean_makespan(int n_tasks, int n_workers, const ClusterOptions& o) {
    double sum = 0;
    for (i64 seed = 0; seed < 3; ++seed) sum += simulate_makespan(n_tasks, n_workers, seed, o);
    return sum / 3;
}

void fig_stragglers() {
    const Vec workers = {10, 25, 50, 100, 200, 400};
    struct Series {
        std::string name, color;
        ClusterOptions cluster;
    };
    Figure fig(12.5, 5);
    const auto ax = fig.subplots(1, 2);
    for (const auto& [name, c, cluster] :
         std::vector<Series>{{"no stragglers", GREEN, {}},
                             {"5% of machines 5x slow", RED, {.slow_frac = 0.05}},
                             {"5% slow + backup tasks", BLUE, {.slow_frac = 0.05, .backup = true}}}) {
        Vec speedup;
        for (const double w : workers) {
            double sum = 0;
            for (i64 seed = 0; seed < 3; ++seed)
                sum += 1000 / simulate_makespan(1000, static_cast<int>(w), seed, cluster);
            speedup.push_back(sum / 3);
        }
        print("    speed-up {}: {}", name, pairs(workers, speedup, ".0f", ".0f"));
        ax[0]->plot(workers, speedup, "o-", color(c), lw(2), label(name));
    }
    ax[0]->plot(workers, workers, "--", color(GREY), label("ideal (linear)"));
    ax[0]
        ->set_xscale("log")
        .set_yscale("log")
        .set_xticks(workers, tick_names(workers))
        .set_yticks(workers, tick_names(workers));
    ax[0]
        ->set_xlabel("workers")
        .set_ylabel("speed-up vs 1 worker")
        .set_title("1,000 equal tasks: speed-up vs cluster size")
        .grid()
        .legend(loc("upper left"));

    const Vec slow = {0.0, 0.01, 0.02, 0.05, 0.1, 0.2};
    for (const bool backup : {false, true}) {
        Vec percent, time;
        for (const double s : slow) {
            percent.push_back(100 * s);
            time.push_back(mean_makespan(1000, 100, {.slow_frac = s, .backup = backup}));
        }
        const std::string name = backup ? "backup tasks" : "no backup tasks";
        print("    100 workers {}: {}", name, pairs(slow, time, ".0%", ".2f"));
        ax[1]->plot(percent, time, "o-", color(backup ? BLUE : RED), lw(2), label(name));
    }
    ax[1]->axhline(10, "--", color(GREY), label("ideal: 1,000 / 100 = 10"));
    ax[1]
        ->set_xlabel("machines that are 5x slow (%)")
        .set_ylabel("job time (task-times)")
        .set_title("100 workers: job time vs straggler rate")
        .grid()
        .legend(loc("center right"));
    save(fig, "mapreduce_stragglers");
}

void fig_join_skew() {
    const JoinTables tables = make_join_tables(1.1, 1000, 50000, 5);
    const int n = 16;
    const JobStats plain = run_job(reduce_side_join(), tag_join_input(tables), {.n_reduce = n}).stats;
    const JobStats salted =
        run_job(salted_join(), salted_join_input(tables, hottest_users(tables.clicks, 8), n), {.n_reduce = n}).stats;
    print("    join skew: plain max {} mean {:.0f} ({:.2f}); salted max {} mean {:.0f} ({:.2f})", plain.max_partition(),
          plain.mean_partition(), plain.skew(), salted.max_partition(), salted.mean_partition(), salted.skew());
    Figure fig(11, 4.8);
    Axes& ax = fig.axes();
    const auto draw = [&](const JobStats& stats, double shift, const std::string& c, const std::string& name) {
        Vec sizes = to_vec(stats.partition_sizes), at;
        std::sort(sizes.rbegin(), sizes.rend());
        for (int r = 0; r < n; ++r) at.push_back(r + 1 + shift);
        ax.bar(at, sizes, 0.4, color(c), label(f("{}: max/mean {:.2f}", name, stats.skew())));
    };
    draw(plain, -0.2, RED, "hash(user_id) mod 16");
    draw(salted, 0.2, BLUE, "8 hottest keys salted x16");
    ax.axhline(plain.mean_partition(), "--", color(GREY), label(f("mean {:,.0f} records", plain.mean_partition())));
    Vec reducers(n);
    std::iota(reducers.begin(), reducers.end(), 1.0);
    ax.set_xticks(reducers);
    ax.set_xlabel("reducer (sorted by input size)").set_ylabel("records shuffled to the reducer");
    ax.set_title("Reduce-side join of 50,000 Zipf(1.1) clicks with 1,000 users, 16 reducers")
        .legend(loc("upper right"), fontsize(10.5));
    save(fig, "join_skew");
}

void fig_checkpoint_interval() {
    const Log log = make_log(3, 300, 3);
    const Vec intervals = {5, 10, 20, 40, 80, 160, 320};
    Vec replayed, checkpoints, half;
    std::vector<std::string> shown;
    for (const double interval : intervals) {
        double records = 0, completed = 0;
        for (i64 seed = 0; seed < 12; ++seed) {
            const PipelineResult r = run_pipeline(
                log,
                {.interval = static_cast<int>(interval), .seed = seed, .crash_at = {Random(seed).randint(300, 2400)}});
            records += static_cast<double>(r.replayed);
            completed += r.checkpoints;
        }
        replayed.push_back(records / 12);
        checkpoints.push_back(completed / 12 / 900 * 1000);
        half.push_back(interval / 2);
        shown.push_back(f("{:.0f}: {:.0f}, {:.1f}", interval, replayed.back(), checkpoints.back()));
    }
    print("    interval: replayed, ckpts per 1000: {}", join(shown, "; "));
    Figure fig(10.5, 5.2);
    Axes& left = fig.axes();
    left.plot(intervals, replayed, "o-", color(RED), lw(2), label("records replayed after a crash (left axis)"));
    left.plot(intervals, half, ":", color(RED), lw(2), label("interval / 2: if checkpoints were instant (left axis)"));
    left.set_xscale("log").set_xticks(intervals, tick_names(intervals)).set_ylim(0, 200).grid();
    left.set_xlabel("checkpoint interval (records emitted between triggers)").set_ylabel("records replayed per crash");
    left.set_title("Checkpoint interval: recovery work vs checkpoint overhead (900-record log, 12 crashes each)");
    Axes& right = left.twinx();
    right.plot(intervals, checkpoints, "s-", color(BLUE), lw(2), label("checkpoints per 1,000 records (right axis)"));
    right.set_ylabel("checkpoints per 1,000 records").set_ylim(0, 40);
    std::vector<Handle> entries = left.handles();
    entries.insert(entries.end(), right.handles().begin(), right.handles().end());
    left.legend(entries, loc("upper center"));
    save(fig, "checkpoint_interval");
}

void fig_exactly_once() {
    const Log log = make_log(3, 150, 6);
    struct Variant {
        std::string name;
        bool align;
        Sink sink;
    };
    const std::vector<Variant> variants = {{"aligned +\ntransactional sink", true, Sink::Transactional},
                                           {"aligned +\nidempotent sink", true, Sink::Idempotent},
                                           {"no alignment +\ntransactional sink", false, Sink::Transactional},
                                           {"aligned +\ndirect sink", true, Sink::Direct}};
    std::vector<std::pair<double, double>> wrong;  // % of runs with 1 crash, with 2 crashes
    const auto percent_wrong = [&](const Variant& v, i64 n_crashes) {
        int bad = 0;
        for (i64 seed = 0; seed < 20; ++seed) {
            std::vector<i64> crashes = Random(100 + seed).sample_indices(1150, n_crashes);
            for (i64& step : crashes) step += 150;
            bad += !exactly_once(
                run_pipeline(log, {.align = v.align, .sink = v.sink, .seed = seed, .crash_at = crashes}), log);
        }
        return 100.0 * bad / 20;
    };
    for (const Variant& v : variants) wrong.emplace_back(percent_wrong(v, 1), percent_wrong(v, 2));
    print("    exactly-once wrong % (1 crash, 2 crashes): {}", wrong);

    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    Vec at, one, two;
    std::vector<std::string> names;
    for (std::size_t i = 0; i < variants.size(); ++i) {
        at.push_back(static_cast<double>(i));
        names.push_back(variants[i].name);
        one.push_back(wrong[i].first);
        two.push_back(wrong[i].second);
        ax.text(at[i] - 0.2, one[i] + 1.5, f("{:.0f}%", one[i]), ha("center"));
        ax.text(at[i] + 0.2, two[i] + 1.5, f("{:.0f}%", two[i]), ha("center"));
    }
    const auto left = [](Vec v) {
        for (double& x : v) x -= 0.2;
        return v;
    };
    const auto right = [](Vec v) {
        for (double& x : v) x += 0.2;
        return v;
    };
    ax.bar(left(at), one, 0.4, color(ORANGE), label("1 crash per run"));
    ax.bar(right(at), two, 0.4, color(RED), label("2 crashes per run"));
    ax.set_xticks(at, names, fontsize(11)).set_ylim(0, 112).set_ylabel("runs whose committed output is wrong (%)");
    ax.set_title("Exactly-once needs BOTH consistent snapshots and a cooperating sink (20 runs each)")
        .legend(loc("upper left"), fontsize(10.5));
    save(fig, "exactly_once");
}

void fig_backpressure() {
    const Backpressure free = simulate_backpressure({}, 90), capped = simulate_backpressure(1000, 90);
    print("    backpressure: peak queue {} vs {}, peak lag {}", free.peak_queue(), capped.peak_queue(),
          capped.peak_lag());
    Figure fig(11, 4.8);
    Axes& ax = fig.axes();
    ax.axvspan(10, 30, color("#eeeeee"), label("burst: 1,500 ev/s into a 1,000 ev/s job"));
    ax.plot(free.t, free.queue, color(RED), lw(2), label("no backpressure: in-memory queue"));
    ax.plot(capped.t, capped.queue, color(BLUE), lw(2), label("bounded buffer (1,000): in-memory queue"));
    ax.plot(capped.t, capped.lag, "--", color(BLUE), lw(2), label("bounded buffer: consumer lag in the log"));
    ax.text(21.5, 6100, "+500/s", color(RED), ha("right"));
    ax.text(57, 5000, "800/s still arrive:\n−200/s", color(RED));
    ax.set_xlabel("time (s)").set_ylabel("events waiting");
    ax.set_title("Backpressure moves the backlog from RAM to the durable log")
        .grid()
        .legend(loc("upper right"), fontsize(10));
    save(fig, "backpressure");
}

void fig_lakehouse() {
    const std::vector<Contention> appends = contention({1, 2, 4, 8, 16}, OpKind::Append),
                                  updates = contention({1, 2, 4, 8, 16}, OpKind::Update);
    const auto read = skipping_table();
    const Vec never = to_vec(small_files()), compacted = to_vec(small_files(10));
    Vec writers, append_writes, update_writes, update_reruns;
    std::vector<std::string> append_text, update_text, read_text;
    for (std::size_t i = 0; i < appends.size(); ++i) {
        writers.push_back(appends[i].writers);
        append_writes.push_back(appends[i].log_writes);
        update_writes.push_back(updates[i].log_writes);
        update_reruns.push_back(updates[i].reexecutions);
        append_text.push_back(f("{}:{:.2f}", appends[i].writers, appends[i].log_writes));
        update_text.push_back(
            f("{}:{:.2f}/{:.2f}", updates[i].writers, updates[i].log_writes, updates[i].reexecutions));
    }
    for (const auto& [layout, share] : read) read_text.push_back(f("{} {:.3f}/{:.3f}", name(layout), share.x, share.y));
    print("    appends (writers, log writes/commit): {}", join(append_text, " "));
    print("    updates (writers, log writes/commit, re-executions/commit): {}", join(update_text, " "));
    print("    skipping share x/y: {}", join(read_text, "; "));
    print("    small files after 60 commits: {:.0f} vs {:.0f}", never.back(), compacted.back());

    Figure fig(15, 5);
    const auto ax = fig.subplots(1, 3);
    ax[0]->plot(writers, append_writes, "o-", color(BLUE), lw(2),
                label("blind appends: log writes per commit\n(lost races rebase, data reused)"));
    ax[0]->plot(writers, update_reruns, "s-", color(RED), lw(2),
                label("same-partition updates: re-executions\nper commit (re-read, rewrite data)"));
    ax[0]->plot(writers, update_writes, "s--", color("#eb9394"), lw(2), label("updates: log writes per commit"));
    ax[0]->set_xscale("log", 2).set_xticks(writers, tick_names(writers)).set_ylim(0, 11).grid();
    ax[0]
        ->set_xlabel("concurrent writers on one table")
        .set_ylabel("per committed operation")
        .set_title("Optimistic concurrency under contention")
        .legend(loc("upper left"));

    const Vec at = {0, 1, 2};
    const auto bars = [&](double shift, const std::string& c, double FilesRead::* column, const std::string& text) {
        Vec x, percent;
        for (const auto& [layout, share] : read) {
            x.push_back(at[x.size()] + shift);
            percent.push_back(100 * share.*column);
            ax[1]->text(x.back(), percent.back() + 1.5, f("{:.0f}%", percent.back()), ha("center"), fontsize(10));
        }
        ax[1]->bar(x, percent, 0.4, color(c), label(text));
    };
    bars(-0.2, BLUE, &FilesRead::x, "predicate on x");
    bars(0.2, ORANGE, &FilesRead::y, "predicate on y");
    ax[1]
        ->set_xticks(at, {"no clustering", "sorted by x", "Z-order (x, y)"}, fontsize(11))
        .set_yticks({0, 20, 40, 60, 80, 100})
        .set_ylim(0, 125)
        .set_ylabel("share of the 200 files read (%)");
    ax[1]
        ->set_title("Data skipping with min/max stats\n(range covering 3% of a column)")
        .legend(loc("upper center"), ncol(2));

    Vec commits(never.size());
    std::iota(commits.begin(), commits.end(), 1.0);
    ax[2]->plot(commits, never, color(RED), lw(2), label("never compacted"));
    ax[2]->plot(commits, compacted, color(GREEN), lw(2), label("OPTIMIZE every 10 commits"));
    ax[2]
        ->set_xlabel("streaming commits (8 tiny files each)")
        .set_ylabel("files a full scan opens")
        .set_title("The small-file problem")
        .set_ylim(0, 500)
        .grid()
        .legend(loc("upper left"));
    save(fig, "lakehouse");
}

int main() {
    fig_event_vs_processing();
    fig_watermark_tradeoff();
    fig_lateness();
    fig_windows();
    fig_stragglers();
    fig_join_skew();
    fig_checkpoint_interval();
    fig_exactly_once();
    fig_backpressure();
    fig_lakehouse();
}
