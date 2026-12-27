/// Draw every figure of databases/README.md from the module's own code (real runs, no hand-typed
/// numbers): the anomaly x isolation matrix, random-history correctness and abort cost, 2PL vs SI vs
/// SSI vs READ COMMITTED under contention, MVCC version bloat behind a long transaction, index vs scan
/// cost vs selectivity, composite index column order, join cost and pool sizing.
///
///     ./run databases/make_figures        (writes databases/images/*.svg)
#include "common/nd.hpp"
#include "common/plot.hpp"
#include "common/text.hpp"
#include "databases/anomalies.hpp"
#include "databases/contention.hpp"
#include "databases/pooling.hpp"
#include "databases/query_plan.hpp"

using namespace databases;
using namespace lab::plot;

namespace {

const std::string RED = "#d62728", BLUE = "#1f77b4", GREEN = "#2ca02c", ORANGE = "#ff7f0e", PURPLE = "#9467bd",
                  GREY = "#777777";

std::string path(const std::string& name) { return "databases/images/" + name + ".svg"; }
/// A count as a coordinate.
template <class N>
double real(N n) {
    return static_cast<double>(n);
}

void anomaly_matrix() {
    const Matrix<std::string> verdicts = matrix();
    const std::map<std::string, std::string> shade = {
        {"ANOMALY", "#e45756"}, {"abort", "#72b7f2"}, {"wait", "#f2cf5b"}, {"ok", "#8fd18f"}};
    const std::map<std::string, std::string> names = {{"RU", "READ\nUNCOMMITTED"},
                                                      {"RC", "READ\nCOMMITTED"},
                                                      {"MySQL RR", "InnoDB\nREPEATABLE READ"},
                                                      {"SI", "SNAPSHOT\n(PG REPEATABLE READ)"},
                                                      {"SSI", "SSI\n(PG SERIALIZABLE)"},
                                                      {"2PL", "strict 2PL\n(lock-based\nSERIALIZABLE)"}};
    Figure fig(13, 7.6);
    Axes& ax = fig.axes();
    Vec rows, columns;
    std::vector<std::string> titles, headers;
    for (std::size_t c = 0; c < ENGINES.size(); ++c) {
        columns.push_back(real(c));
        headers.push_back(names.at(ENGINES[c].label));
    }
    for (std::size_t r = 0; r < ANOMALIES.size(); ++r) {
        rows.push_back(real(r));
        titles.push_back(ANOMALIES[r].title);
        for (std::size_t c = 0; c < ENGINES.size(); ++c) {
            const std::string& verdict = verdicts.at(ANOMALIES[r].key).at(ENGINES[c].label);
            const double x = real(c), y = real(r);
            ax.rect(x - 0.5, y - 0.5, 1, 1, fc(shade.at(verdict)), ec("white"), lw(1.5));
            if (verdict == "ANOMALY") ax.text(x, y, verdict, ha("center"), va("center"), fontsize(10.5), bold());
            else ax.text(x, y, verdict, ha("center"), va("center"), fontsize(10.5));
        }
    }
    ax.set_xlim(-0.5, real(columns.size()) - 0.5).set_ylim(-0.5, real(rows.size()) - 0.5).invert_y();
    ax.set_xticks(columns, headers, fontsize(9.5)).set_yticks(rows, titles, fontsize(10.5));
    ax.set_xlabel(
        "engine / isolation level (each cell = one scripted interleaving, judged by "
        "the brute-force serializability oracle)");
    ax.set_title("Which anomalies each isolation level lets through (red) and how the others prevent them");
    ax.legend({patch_handle("ANOMALY: no serial order explains it", fc(shade.at("ANOMALY"))),
               patch_handle("abort: engine aborts one (retry)", fc(shade.at("abort"))),
               patch_handle("wait: a lock serializes them", fc(shade.at("wait"))),
               patch_handle("ok: snapshot hides the conflict", fc(shade.at("ok")))},
              loc("upper center"), anchor(0.42, -0.15), ncol(4), fontsize(10), no_frame());
    fig.save(path("anomaly_matrix"));
}

void random_histories() {
    Random rng(2024);
    std::vector<History> histories;
    for (int i = 0; i < 250; ++i) histories.push_back(random_history(rng, rng.choice(std::vector{3, 4})));
    const std::vector<std::pair<std::string, Runner>> engines = {
        {"READ\nCOMMITTED", on_mvcc(Level::ReadCommitted)},
        {"2PL short\nread locks", on_2pl({.short_read_locks = true})},
        {"InnoDB\nREPEATABLE READ", on_mvcc(Level::MySqlRepeatableRead)},
        {"SNAPSHOT", on_mvcc(Level::Snapshot)},
        {"SSI", on_mvcc(Level::Serializable)},
        {"strict 2PL", on_2pl()}};
    Figure fig(11, 4.8);
    Axes& ax = fig.axes();
    Vec at, wrong_at, aborted_at, wrong, aborted;
    std::vector<std::string> names;
    for (const auto& [name, run_on] : engines) {
        double bad = 0, aborts = 0, txns = 0;
        for (const History& h : histories) {
            const Outcome out = run_on(INITIAL, h.programs, h.schedule);
            bad += !find_serial_order(h.programs, INITIAL, out);
            aborts += real(out.aborted.size());
            txns += real(h.programs.size());
        }
        at.push_back(real(at.size()));
        wrong_at.push_back(at.back() - 0.2);
        aborted_at.push_back(at.back() + 0.2);
        wrong.push_back(100 * bad / real(histories.size()));
        aborted.push_back(100 * aborts / txns);
        names.push_back(name);
    }
    ax.bar(wrong_at, wrong, 0.4, color("#e45756"), label("histories NOT serializable (%)"));
    ax.bar(aborted_at, aborted, 0.4, color("#72b7f2"), label("transactions aborted (%)"));
    for (std::size_t i = 0; i < at.size(); ++i) {
        ax.text(wrong_at[i], wrong[i], f("{:.0f}", wrong[i]), ha("center"), offset(0, 4));
        ax.text(aborted_at[i], aborted[i], f("{:.0f}", aborted[i]), ha("center"), offset(0, 4));
    }
    ax.set_xticks(at, names).set_ylim(0, 60).set_ylabel("percent");
    ax.set_title("250 random interleavings of 3-4 small transactions: correctness vs abort cost");
    ax.legend(loc("upper right"), fontsize(10.5));
    fig.save(path("random_histories"));
}

void contention() {
    const std::vector<int> hot = {1000, 500, 200, 100, 50, 20, 10, 5};
    struct Line {
        std::string name, engine, color;
        bool for_update = false;
    };
    const std::vector<Line> lines = {{"2PL", "2PL", RED},
                                     {"SI", "SI", BLUE},
                                     {"SSI", "SSI", GREEN},
                                     {"RC", "RC", ORANGE},
                                     {"RC + FOR UPDATE", "RC", PURPLE, true}};
    Figure fig(13, 4.6);
    const auto ax = fig.subplots(1, 3);
    for (const Line& line : lines) {
        Vec commits, aborts, lost;
        for (const int rows : hot) {
            const Metrics m = simulate(line.engine, rows, {.ticks = 2000, .seed = 1, .for_update = line.for_update});
            commits.push_back(m.throughput());
            aborts.push_back(100 * m.abort_rate());
            lost.push_back(100 * m.lost_share());
        }
        const std::string style = line.for_update ? "o--" : "o-";
        ax[0]->plot(hot, commits, style, color(line.color), label(line.name));
        ax[1]->plot(hot, aborts, style, color(line.color));
        ax[2]->plot(hot, lost, style, color(line.color));
    }
    std::vector<std::string> names;
    for (const int rows : hot) names.push_back(std::to_string(rows));
    for (Axes* a : ax) {
        a->set_xscale("log").set_xticks(to_vec(hot), names).invert_x();
        a->set_xlabel("hot rows (fewer = more contention)").grid();
    }
    ax[0]->set_title("committed transactions per 1,000 ticks").set_ylabel("commits / 1k ticks");
    ax[0]->set_ylim(0, 1450).legend(loc("lower left"));
    ax[1]->set_title("aborted attempts (%)").set_ylabel("% of attempts aborted");
    ax[2]->set_title("increments silently lost (%)").set_ylabel("% of committed increments lost");
    ax[2]->text(5, 1.5, "all the others: 0", ha("right"));
    fig.suptitle(
        "8 clients, 50% reports (6 reads) + 50% updates (2 read-modify-writes): "
        "who waits, who aborts, who lies",
        fontsize(13));
    fig.save(path("contention"));
}

void version_bloat() {
    const Metrics with_long = simulate("SI", 50, {.ticks = 1600, .seed = 4, .long_txn_from = 200, .long_txn_to = 1200});
    const Metrics without = simulate("SI", 50, {.ticks = 1600, .seed = 4});
    Vec ticks(with_long.versions.size());
    std::iota(ticks.begin(), ticks.end(), 0);
    Figure fig(11, 4.4);
    Axes& ax = fig.axes();
    ax.axvspan(200, 1200, color(RED), alpha(0.07));
    ax.plot(ticks, with_long.versions, color(RED), lw(1.8),
            label("one read-only transaction open from tick 200 to 1,200"));
    ax.plot(ticks, without.versions, color(GREEN), lw(1.2), label("no long transaction"));
    ax.axhline(50, color(GREY), ls(":"), label("50 rows = minimum possible versions"));
    ax.set_xlim(0, 1600).set_xlabel("time (ticks); vacuum runs every 25 ticks").set_ylabel("row versions stored");
    ax.set_title(f("MVCC bloat: vacuum cannot remove versions an open snapshot might still read (peak {:,} vs {:,})",
                   with_long.peak_versions(), without.peak_versions()));
    ax.legend(loc("upper left")).grid();
    fig.save(path("version_bloat"));
}

void index_vs_scan() {
    const Table t = make_orders();
    const Index by_amount(t, {amount}), by_day(t, {created_day}), covering(t, {amount}, {customer_id});
    Vec selectivity, day_selectivity, scan, index, bitmap, correlated, index_only, index_formula, bitmap_formula;
    for (const double share : logspace(-4.5, 0, 22)) {
        const i64 limit = std::max<i64>(1, static_cast<i64>(100'000 * share));
        const i64 days = std::max<i64>(1, static_cast<i64>(1000 * share));
        const Where below = {{amount, between(0, limit)}};
        const ScanResult all = seq_scan(t, [&](const Row& r) { return r[amount] < limit; });
        const auto rows = static_cast<i64>(all.rows.size());
        selectivity.push_back(real(rows) / real(t.size()));
        day_selectivity.push_back(real(days) / 1000);
        scan.push_back(all.io.cost());
        IO io = index_scan(t, by_amount, below).io;
        index.push_back(io.cost());
        index_formula.push_back(estimate(t, by_amount, Access::IndexScan, rows, {.entries = io.entries}));
        io = index_scan(t, by_amount, below, Access::BitmapScan).io;
        bitmap.push_back(io.cost());
        bitmap_formula.push_back(estimate(t, by_amount, Access::BitmapScan, rows, {.entries = io.entries}));
        correlated.push_back(index_scan(t, by_day, {{created_day, between(0, days)}}).io.cost());
        index_only.push_back(index_scan(t, covering, below, Access::IndexOnlyScan, {customer_id}).io.cost());
    }
    Figure fig(11, 5.6);
    Axes& ax = fig.axes();
    ax.plot(selectivity, scan, "k-", lw(2.2), label("sequential scan (1,000 pages, cost 1 each)"));
    ax.plot(selectivity, index, "o", color(RED), label("index scan, random column (measured)"));
    ax.plot(selectivity, index_formula, ":", color(RED), lw(1.8), label("  planner formula"));
    ax.plot(selectivity, bitmap, "s", color(ORANGE), label("bitmap heap scan (measured)"));
    ax.plot(selectivity, bitmap_formula, ":", color(ORANGE), lw(1.8), label("  formula (Cardenas)"));
    ax.plot(day_selectivity, correlated, "^-", color(GREEN), label("index scan, column correlated with disk order"));
    ax.plot(selectivity, index_only, "d-", color(PURPLE), label("index-only scan (covering index)"));
    const double crossover = real(t.pages()) * SEQ_COST / RANDOM_COST / real(t.size());
    i64 rows = 1;  // where the index on the correlated column becomes as expensive as the full scan
    while (estimate(t, by_day, Access::IndexScan, rows, {.correlated = true}) < real(t.pages())) ++rows;
    const double correlated_crossover = real(rows) / real(t.size());
    ax.axvline(crossover, color(GREY), ls("--"));
    ax.text(crossover, 6e4, f("crossover ≈ {:.2%}\n(seq pages / random_page_cost rows)", crossover), offset(6, 0));
    ax.annotate(f("correlated column: ≈ {:.0%}", correlated_crossover), {correlated_crossover, real(t.pages())},
                {0.12, 1700}, arrowstyle("->"));
    ax.set_xscale("log").set_yscale("log").set_ylim(8, 6e5);
    ax.set_xlabel("selectivity (fraction of the 100,000 rows returned)");
    ax.set_ylabel("cost (sequential page = 1, random page = 4)");
    ax.set_title("When an index stops paying: measured page I/O vs selectivity");
    ax.legend(loc("upper left")).grid();
    fig.save(path("index_vs_scan"));
}

void composite_order() {
    const int queries = 60;
    const Table t = make_orders();
    const Index cust_day(t, {customer_id, created_day}), day_cust(t, {created_day, customer_id});
    const std::vector<i64> widths = {1, 3, 10, 30, 100, 300, 1000};
    Random rng(8);
    Vec good_entries, bad_entries, returned, good_cost, bad_cost;
    for (const i64 width : widths) {
        double good = 0, bad = 0, rows = 0, cost_of_good = 0, cost_of_bad = 0;
        for (int q = 0; q < queries; ++q) {
            const i64 customer = rng.randrange(10'000), day = rng.randrange(0, 1001 - width);
            const Where where = {{customer_id, equal_to(customer)}, {created_day, between(day, day + width)}};
            const ScanResult a = index_scan(t, cust_day, where), b = index_scan(t, day_cust, where);
            good += real(a.io.entries);
            bad += real(b.io.entries);
            rows += real(a.rows.size());
            cost_of_good += a.io.cost();
            cost_of_bad += b.io.cost();
        }
        good_entries.push_back(good / queries);
        bad_entries.push_back(bad / queries);
        returned.push_back(rows / queries);
        good_cost.push_back(cost_of_good / queries);
        bad_cost.push_back(cost_of_bad / queries);
    }
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(widths, bad_entries, "o-", color(RED), label("index (created_day, customer_id)"));
    ax[0]->plot(widths, good_entries, "o-", color(GREEN), label("index (customer_id, created_day)"));
    ax[0]->plot(widths, returned, "k:", lw(1.8), label("rows actually returned"));
    ax[0]->set_title("WHERE customer_id = ? AND created_day in a window");
    ax[0]->set_ylabel(f("index entries examined (mean of {} queries)", queries));
    ax[0]->set_xscale("log").set_yscale("symlog", 1);
    ax[1]->axhline(real(t.pages()), color("black"), ls("--"), label("sequential scan"));
    ax[1]->plot(widths, bad_cost, "o-", color(RED), label("(created_day, customer_id)"));
    ax[1]->plot(widths, good_cost, "o-", color(GREEN), label("(customer_id, created_day)"));
    ax[1]->set_ylabel("page cost (seq 1, random 4)").set_title("Same query, page cost");
    ax[1]->set_xscale("log").set_yscale("log");
    for (Axes* a : ax) a->set_xlabel("date window width (days, of 1,000)").grid();
    ax[0]->legend(loc("upper left"));
    ax[1]->legend(loc("center left"));
    fig.suptitle("Composite index column order: equality column first, range column last", fontsize(13));
    fig.save(path("composite_order"));
}

void join_cost() {
    Random rng(9);
    const std::vector<i64> sizes = {100, 300, 1000, 3000, 10000};
    Vec nested, merge, hash, seek;
    for (const i64 n : sizes) {
        std::vector<Pair> left, right;
        for (i64 i = 0; i < n; ++i) left.push_back({i, rng.randrange(n)});
        for (i64 k = 0; k < n; ++k) right.push_back({k, k});
        nested.push_back(real(n * n));
        merge.push_back(real(sort_merge_join(left, right, 1, 0).work));
        hash.push_back(real(hash_join(left, right, 1, 0).work));
        seek.push_back(real(index_nested_loop_join(left, right, 1, 0).work));
    }
    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    ax.plot(sizes, nested, "o-", color(RED), label("nested loop (|L|·|R|)"));
    ax.plot(sizes, merge, "o-", color(ORANGE), label("sort-merge"));
    ax.plot(sizes, hash, "o-", color(GREEN), label("hash"));
    ax.plot(sizes, seek, "s--", color(BLUE), label("index nested loop"));
    ax.set_xscale("log").set_yscale("log").set_xlabel("rows in each input (|L| = |R| = n)");
    ax.set_ylabel("work (comparisons / hash ops / page reads)");
    ax.set_title("Join algorithms: O(n²) nested loop vs O(n log n) sort-merge vs O(n) hash");
    ax.legend(loc("upper left")).grid();
    fig.save(path("join_cost"));
}

void pool_sizing() {
    const int rate = 2000;
    const double tx_ms = 5, load = rate * tx_ms / 1000;
    Vec pools, p99, mean_wait, p_wait, theory;
    int first_zero = 0;
    for (int c = 11; c <= 30; ++c) {
        const PoolStats m = simulate_pool(rate, tx_ms, c, 40'000, c);
        const auto positive = [](double v) { return v > 0 ? v : std::nan(""); };  // zero has no place on a log axis
        pools.push_back(c);
        p99.push_back(positive(m.p99_wait_ms));
        mean_wait.push_back(positive(m.mean_wait_ms));
        p_wait.push_back(m.p_wait);
        theory.push_back(erlang_c(c, load));
        if (!first_zero && m.p99_wait_ms == 0) first_zero = c;
    }
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(pools, p99, "o-", color(RED), label(f("p99 wait for a connection (0 from pool {} on)", first_zero)));
    ax[0]->plot(pools, mean_wait, "o-", color(BLUE), label("mean wait"));
    ax[0]->axvline(load, color(GREY), ls("--"), label(f("Little's law: {:.0f} busy on average", load)));
    ax[0]->set_yscale("log").set_ylabel("ms").set_title(f("{:,} tx/s x {:.0f} ms per transaction", rate, tx_ms));
    ax[1]->plot(pools, theory, "k-", label("Erlang C formula"));
    ax[1]->plot(pools, p_wait, "o", color(RED), label("simulated"));
    ax[1]->set_ylabel("P(a transaction waits for a connection)");
    ax[1]->set_title("Probability of waiting: simulation vs M/M/c theory");
    ax[0]->set_xlim(9.4, 25.6).set_xticks({10, 12, 14, 16, 18, 20, 22, 24});  // from 26 on nobody waited at all
    ax[1]->set_xlim(10.4, 30.6).set_xticks({12, 14, 16, 18, 20, 22, 24, 26, 28, 30});
    for (Axes* a : ax) a->set_xlabel("pool size (server connections)").grid();
    ax[0]->legend(loc("lower left"), anchor(0.055, 0.015));
    ax[1]->legend();
    fig.suptitle("Pool sizing: a pool ~2x the average busy count removes almost all waiting", fontsize(13));
    fig.save(path("pool_sizing"));
}

}  // namespace

int main() {
    std::vector<std::string> labels;
    for (const EngineColumn& e : ENGINES) labels.push_back(e.label);
    print("engines in the matrix: {}", join(labels, ", "));
    anomaly_matrix();
    random_histories();
    contention();
    version_bloat();
    index_vs_scan();
    composite_order();
    join_cost();
    pool_sizing();
    print("cardenas(1,000 rows, 1,000 pages) = {:.0f} distinct pages", cardenas(1000, 1000));
}
