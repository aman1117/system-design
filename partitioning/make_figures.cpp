/// Draws every figure of partitioning/README.md from this folder's own code (no hand-entered
/// numbers). Deterministic.
///
///   keys_moved       fraction of keys moved when N -> N+1 (mod-N, ring, rendezvous, jump, Maglev)
///   vnode_balance    ring imbalance vs virtual nodes, measured vs sqrt((N-1)/(Nv+1))
///   lookup_cost      work per lookup and memory per scheme vs N
///   range_vs_hash    where monotonic-key writes land: range vs hash vs compound key
///   hotkey_salting   Zipf shard load before/after salting; max/mean vs skew
///   scatter_gather   fan-out tail latency vs number of shards
///   id_layouts       bit layouts of Snowflake, Instagram, UUIDv7
///   btree_ids        what random vs time-ordered IDs do to a B+-tree
///   resharding       rows lost or corrupted by each live-migration strategy
///
///     ./run partitioning/make_figures
#include <numbers>

#include "common/plot.hpp"
#include "common/text.hpp"
#include "partitioning/hashing.hpp"
#include "partitioning/hotkeys.hpp"
#include "partitioning/ids.hpp"
#include "partitioning/resharding.hpp"
#include "partitioning/secondary_index.hpp"

using namespace partitioning;
using namespace lab::plot;

namespace {

void save(Figure& fig, const std::string& name) { fig.save("partitioning/images/" + name + ".svg"); }

/// y(x) for every x of a curve.
template <class X, class F>
Vec curve(const std::vector<X>& xs, F y) {
    Vec out;
    for (const X& x : xs) out.push_back(static_cast<double>(y(x)));
    return out;
}
std::string percent(double v) { return f("{:g}%", 100 * std::abs(v)); }

void keys_moved() {
    const Names keys = numbered("user:", 4000);
    std::vector<int> ns;
    for (int n = 2; n <= 32; n += 2) ns.push_back(n);
    const Names labels = {"mod-N", "ring, 100 vnodes", "rendezvous (HRW)", "jump hash", "Maglev (M = 5,003)"};
    const Names styles = {"o-", "s-", "^-", "D-", "x-"}, line_colors = {"C4", "C0", "C1", "C2", "C3"};

    Figure fig(10, 5);
    Axes& ax = fig.axes();
    for (std::size_t i = 0; i < SCHEMES.size(); ++i)
        ax.plot(ns, curve(ns, [&](int n) { return fraction_moved(SCHEMES[i], n, keys); }), styles[i],
                color(line_colors[i]), ms(5), label(labels[i]));
    ax.plot(ns, curve(ns, [](int n) { return 1.0 / (n + 1); }), "k--", label("ideal 1/(N+1)"));
    ax.plot(ns, curve(ns, [](int n) { return n / (n + 1.0); }), ":", color("gray"), lw(3), zorder(1),
            label("mod-N theory N/(N+1)"));
    ax.set_yscale("log");
    ax.set_ylim(0.025, 1.15);
    ax.set_yticks({0.03, 0.05, 0.1, 0.2, 0.3, 0.5, 1.0}).yformat(percent);
    ax.set_xticks({2, 4, 8, 12, 16, 20, 24, 28, 32});
    ax.set_xlabel("nodes before the resize, N (the cluster grows to N+1)");
    ax.set_ylabel("share of keys that change owner (log scale)");
    ax.set_title("Keys moved when one node is added (4,000 keys)");
    ax.legend(ncol(2), loc("center right"));
    ax.grid();
    save(fig, "keys_moved");
}

void vnode_balance() {
    const int n = 10, rings = 30;
    const std::vector<int> vs = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024};
    Vec spread, worst;
    for (const int v : vs) {
        double squares = 0, hottest = 0;
        for (int s = 0; s < rings; ++s) {
            const Vec share = HashRing(numbered(f("s{}n", s), n), v).ownership().values();
            for (const double x : share) squares += (x - 1.0 / n) * (x - 1.0 / n);
            hottest += imbalance(share);
        }
        spread.push_back(std::sqrt(squares / (rings * n)) * n);
        worst.push_back(hottest / rings);
    }

    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(vs, spread, "o-", label("measured (30 rings)"));
    ax[0]->plot(vs, curve(vs, [](int v) { return ring_share_cv_theory(10, v); }), "k--",
                label("theory $\\sqrt{(N-1)/(Nv+1)}$"));
    ax[0]->set_yscale("log");
    ax[0]->set_yticks({0.03, 0.1, 0.3, 1.0}).set_ylim(0.025, 1.2);
    ax[0]->set_ylabel("std / mean of a node's share");
    ax[0]->set_title("Spread of node shares, N = 10");
    ax[1]->plot(vs, worst, "s-", color("C3"), label("average max/mean (30 rings)"));
    ax[1]->axhline(1.0, color("gray"), ls(":"), label("perfect balance"));
    for (std::size_t i = 0; i < vs.size(); i += 2)
        ax[1]->text(vs[i], worst[i], f("{:.2f}", worst[i]), offset(6, 5), ha("left"), va("bottom"), no_clip());
    ax[1]->set_ylim(0.9, 3.05);
    ax[1]->set_ylabel("hottest node's load / mean load");
    ax[1]->set_title("The number that sizes your cluster");
    for (Axes* a : ax) {
        a->set_xscale("log", 2);
        a->set_xlabel("virtual nodes per node, v");
        a->legend(loc("upper right"));
        a->grid();
    }
    save(fig, "vnode_balance");
}

void lookup_cost() {
    const std::vector<int> ns = {2, 4, 8, 16, 32, 64, 128, 256, 512, 1024};
    const int v = 100, m = 65537;
    Random rng(3);
    std::vector<u64> probes;
    for (int i = 0; i < 3000; ++i) probes.push_back(rng.getrandbits(64));
    const auto iterations = [&](int n) {
        return average(curve(probes, [&](u64 key) { return jump_iterations(key, n); }));
    };
    const auto harmonic = [](int n) {
        double h = 0;
        for (int i = 1; i <= n; ++i) h += 1.0 / i;
        return h;
    };

    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(ns, curve(ns, [](int n) { return n; }), "^-", color("C1"), label("rendezvous: N hash computations"));
    ax[0]->plot(ns, curve(ns, [&](int n) { return std::log2(n * v); }), "s-", color("C0"),
                label("ring: $\\log_2(100N)$ binary-search steps"));
    ax[0]->plot(ns, curve(ns, iterations), "D-", color("C2"), label("jump: loop iterations (measured)"));
    ax[0]->plot(ns, curve(ns, harmonic), "k:", lw(2), label("H(N) = 1 + 1/2 + ... + 1/N ≈ ln N + 0.58"));
    ax[0]->plot(ns, curve(ns, [](int) { return 1; }), "x-", color("C3"), label("Maglev: 1 table read"));
    ax[0]->set_ylim(0.7, 3000);
    ax[0]->set_ylabel("work per lookup (operations)");
    ax[0]->set_title("Lookup cost");
    ax[1]->plot(ns, curve(ns, [&](int n) { return n * v * 16; }), "s-", color("C0"),
                label("ring: 100N tokens × 16 bytes"));
    ax[1]->plot(ns, curve(ns, [&](int) { return m * 2; }), "x-", color("C3"), label("Maglev: 65,537 slots × 2 bytes"));
    ax[1]->plot(ns, curve(ns, [](int n) { return n * 8; }), "^-", color("C1"),
                label("rendezvous: N node seeds × 8 bytes"));
    ax[1]->plot(ns, curve(ns, [](int n) { return n * 8; }), "--", color("C2"), lw(3),
                label("jump: just the node list"));
    ax[1]->set_ylim(8, 5e7);
    ax[1]->set_yticks({10, 1e3, 1e5, 1e6}, {"10 B", "1 KB", "100 KB", "1 MB"});
    ax[1]->set_ylabel("routing state per client");
    ax[1]->set_title("Memory");
    for (Axes* a : ax) {
        a->set_xscale("log", 2).set_yscale("log");
        a->set_xlabel("nodes, N");
        a->legend(loc("upper left"));
        a->grid();
    }
    save(fig, "lookup_cost");
}

void range_vs_hash() {
    const int parts = 16, windows = 40, per_window = 1000, total_writes = windows * per_window, sensors = 500;
    const double one = 100.0 / per_window;  // a write, in percent of its window
    ArrD by_range({parts, windows}), by_hash({parts, windows}), compound({parts, windows});
    Random rng(4);
    for (int t = 0; t < total_writes; ++t) {
        const int w = t / per_window;
        by_range(t * parts / total_writes, w) += one;
        by_hash(static_cast<i64>(h64(f("ts:{}", t)) % parts), w) += one;
        // The compound key (sensor, ts), range-partitioned: 16 equal ranges of sensor ids.
        compound(rng.randrange(sensors) * parts / sensors, w) += one;
    }

    Figure fig(13, 4.6);
    const auto ax = fig.subplots(1, 3);
    const std::vector<std::pair<const ArrD*, std::string>> panels = {
        {&by_range, "range on the timestamp:\nall writes hit the newest range"},
        {&by_hash, "hash(timestamp):\neven, but a time-range scan asks all 16"},
        {&compound, "range on (sensor_id, timestamp):\neven, and per-sensor scans stay local"}};
    for (std::size_t i = 0; i < panels.size(); ++i) {
        ax[i]->imshow(*panels[i].first, cmap("Blues"), vmin(0), vmax(25), lower_origin(), auto_aspect());
        ax[i]->set_title(panels[i].second, fontsize(11.5));
        ax[i]->set_xlabel("time window (1,000 writes each)");
        ax[i]->set_ylabel("partition");
    }
    ax[0]->text(3, 12.5, "white = idle", fontsize(11));
    ax[2]->colorbar("% of the window's writes\n(darkest: 25% or more)");
    save(fig, "range_vs_hash");
}

void hotkey_salting() {
    const int shards = 16, n_keys = 100000, n_requests = 150000, fewer = 60000;
    const Names hot = numbered("key", 8);
    const auto relative = [](const std::vector<i64>& load) {
        return curve(load, [&](i64 x) { return static_cast<double>(x) / average(load); });
    };
    const Names requests = zipf_requests(n_keys, 1.1, n_requests, 1);
    const Vec before = relative(shard_loads(requests, shards)),
              after = relative(shard_loads(salted_requests(requests, hot, shards, 2), shards));
    const Vec alphas = {0.5, 0.7, 0.8, 0.9, 1.0, 1.1, 1.2, 1.3};
    Vec plain, bound, salted, cost;
    for (const double alpha : alphas) {
        const Names r = zipf_requests(n_keys, alpha, fewer, 5);
        plain.push_back(imbalance(shard_loads(r, shards)));
        bound.push_back(Zipf(n_keys, alpha).probs[0] * shards);
        salted.push_back(imbalance(shard_loads(salted_requests(r, hot, shards, 6), shards)));
        cost.push_back(read_cost(r, hot, shards));
    }

    Figure fig(12.5, 4.8);
    const auto ax = fig.subplots(1, 2);
    Vec x(shards);
    std::iota(x.begin(), x.end(), 0.0);
    ax[0]->bar(curve(x, [](double s) { return s - 0.2; }), before, 0.4, color("C0"),
               label(f("before: max/mean {:.2f}", imbalance(before))));
    ax[0]->bar(curve(x, [](double s) { return s + 0.2; }), after, 0.4, color("C1"),
               label(f("top-8 keys salted ×16: {:.2f}", imbalance(after))));
    ax[0]->axhline(1.0, color("k"), ls("--"), lw(1));
    ax[0]->set_xticks(x);
    ax[0]->set_xlabel("shard");
    ax[0]->set_ylabel("load / mean load");
    ax[0]->set_title("Zipf α = 1.1, 100,000 keys, 16 shards");
    ax[0]->legend(loc("upper right"));
    ax[1]->plot(alphas, cost, "^:", color("C3"), lw(2), label("shard reads per read, top-8 salted (average)"));
    ax[1]->plot(alphas, plain, "o-", color("C0"), label("max/mean, plain hashing"));
    ax[1]->plot(alphas, bound, "k--", label("its lower bound: S × p(top key)"));
    ax[1]->plot(alphas, salted, "s-", color("C1"), label("max/mean, top-8 salted"));
    ax[1]->set_xticks(alphas).xformat([](double alpha) { return f("{:.1f}", alpha); });
    ax[1]->set_ylim(0, 10);
    ax[1]->set_xlabel("Zipf skew α");
    ax[1]->set_ylabel("ratio");
    ax[1]->set_title("Skew vs balance, and what salting costs readers");
    ax[1]->legend(loc("upper left"));
    ax[1]->grid();
    save(fig, "hotkey_salting");
}

void scatter_gather_latency() {
    const std::vector<int> fans = {1, 2, 4, 8, 16, 32, 64, 100, 128, 256};
    Vec p50, p99, slow;
    for (const int n : fans) {  // the same queries as in ./run partitioning/secondary_index
        const Vec ms = scatter_gather(n, 4000, static_cast<u64>(n));
        p50.push_back(nearest_rank(ms, 50));
        p99.push_back(nearest_rank(ms, 99));
        slow.push_back(slow_share(ms));
    }

    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    ax[0]->plot(fans, p99, "s-", color("C1"), label("p99 of the query"));
    ax[0]->plot(fans, p50, "o-", color("C0"), label("p50 of the query"));
    ax[0]->axhline(2.0, color("gray"), ls(":"), label("one shard's median (2 ms)"));
    ax[0]->set_ylim(-4, 160);
    ax[0]->set_ylabel("query latency (ms)");
    ax[0]->set_title("Scatter-gather waits for the slowest shard");
    ax[0]->legend(loc("center"));
    const Vec xs = logspace(0, std::log10(256), 100).vec();
    const auto theory = [](double n) { return 1 - std::pow(0.99, n); };
    ax[1]->plot(xs, curve(xs, theory), "k--", label("$1 - 0.99^n$"));
    ax[1]->plot(fans, slow, "o", color("C0"), label("simulated"));
    ax[1]->annotate("n = 100: 63%", {100, theory(100)}, {14, 0.72}, fontsize(11.5));
    ax[1]->set_ylim(0, 1);
    ax[1]->yformat(percent);
    ax[1]->set_ylabel("P(query hits a 50-150 ms hiccup)");
    ax[1]->set_title("Each shard: 1% chance of a hiccup");
    ax[1]->legend(loc("upper left"));
    for (Axes* a : ax) {
        a->set_xscale("log", 2);
        a->set_xlabel("shards contacted per query (fan-out)");
        a->grid();
    }
    save(fig, "scatter_gather");
}

void id_layouts() {
    struct Field {
        std::string text;
        int bits;
        std::string color;
    };
    const std::string time = "#3b6fb6", shard = "#7a5fb0", worker = "#2e8b57", count = "#c0393f", random = "#c96a1b",
                      fixed = "#d0d0d0";
    const std::vector<std::pair<std::string, std::vector<Field>>> layouts = {
        {"Snowflake\n64 bits",
         {{"0", 1, fixed},
          {"timestamp: ms since a custom epoch", TIMESTAMP_BITS, time},
          {"worker id", WORKER_BITS, worker},
          {"sequence", SEQUENCE_BITS, count}}},
        {"Instagram\n64 bits",
         {{"timestamp: ms since a custom epoch", 41, time}, {"logical shard", 13, shard}, {"sequence", 10, count}}},
        {"UUIDv7\n128 bits",
         {{"Unix time in ms", 48, time},
          {"version", 4, fixed},
          {"counter", 12, count},
          {"variant", 2, fixed},
          {"random", 62, random}}}};

    Figure fig(12, 4);
    Axes& ax = fig.axes();
    for (std::size_t row = 0; row < layouts.size(); ++row) {
        const auto& [name, fields] = layouts[row];
        const double y = 2.0 - static_cast<double>(row);
        double x = 0, all = 0;
        for (const Field& field : fields) all += field.bits;
        for (const Field& field : fields) {
            const double w = field.bits / all;
            ax.rect(x, y + 0.15, w, 0.6, fc(field.color), ec("#222222"));
            if (w > 0.08)
                ax.text(x + w / 2, y + 0.45, f("{}\n{} bits", field.text, field.bits), ha("center"), va("center"),
                        fontsize(11), color("white"), bold());
            else {  // too narrow: the name goes below the bar
                ax.text(x + w / 2, y + 0.45, std::to_string(field.bits), ha("center"), va("center"), fontsize(11));
                ax.text(x + w / 2, y + 0.1, field.text == "0" ? "sign" : field.text, ha("center"), va("top"),
                        fontsize(10));
            }
            x += w;
        }
        ax.text(-0.015, y + 0.45, name, ha("right"), va("center"), fontsize(12), bold());
    }
    ax.set_xlim(-0.12, 1.01).set_ylim(-0.1, 2.9);
    ax.axis_off();
    ax.set_title(
        "ID bit layouts: most significant bit on the left, so the timestamp decides the order (widths scaled per row)");
    save(fig, "id_layouts");
}

void btree_ids() {
    const int n = 40000;
    const i64 start = 1'700'000'000'000;
    std::vector<U128> v4, v7, flakes;
    Random rng(7);
    UUIDv7 generator(SimClock(start, 20), Random(8));
    SimClock clock(start, 20);
    std::vector<Snowflake> workers;
    for (int w = 0; w < 16; ++w) workers.emplace_back(w, clock);
    Random pick(9);
    for (int i = 0; i < n; ++i) {
        v4.push_back(uuid4(rng).value);
        v7.push_back(generator.next().value);
        flakes.push_back({0, static_cast<u64>(workers[pick.randrange(16)].next_id())});
    }
    const std::vector<std::size_t> pools = {8, 16, 32, 64, 128, 256, 512, 1024};
    const std::vector<const std::vector<U128>*> series = {&v4, &v7, &flakes};
    const Names names = {"UUIDv4 (random)", "UUIDv7 (time-ordered)", "Snowflake, 16 workers"},
                styles = {"o-", "s-", "^-"};

    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    Vec fill;
    for (std::size_t i = 0; i < series.size(); ++i) {
        const auto misses = [&](std::size_t pool) {
            return insert_profile(*series[i], {.pool_pages = pool}).miss_rate;
        };
        const InsertProfile tree = insert_profile(*series[i]);
        ax[0]->plot(pools, curve(pools, misses), styles[i], label(f("{}: {:,} leaf pages", names[i], tree.pages)));
        fill.push_back(tree.fill);
    }
    ax[0]->set_xscale("log", 2);
    ax[0]->set_ylim(-0.03, 1.1);
    ax[0]->set_xlabel("buffer pool size (pages of 64 keys)");
    ax[0]->set_ylabel("page misses per insert");
    ax[0]->set_title("Inserting 40,000 keys: buffer-pool misses");
    ax[0]->legend(loc("center left"));
    ax[0]->grid();
    ax[1]->bar(names, fill, 0.7, colors({"C0", "C1", "C2"}));
    for (std::size_t i = 0; i < fill.size(); ++i)
        ax[1]->text(static_cast<double>(i), fill[i], f("{:.2f}", fill[i]), offset(0, 4), ha("center"), va("bottom"),
                    bold());
    ax[1]->axhline(std::numbers::ln2, color("k"), ls("--"));
    ax[1]->text(2.45, std::numbers::ln2, "ln 2 = 0.693", offset(0, 4), ha("right"), va("bottom"));
    ax[1]->set_ylim(0, 1.12);
    ax[1]->set_ylabel("leaf page fill factor");
    ax[1]->set_title("Space efficiency of the primary-key index");
    save(fig, "btree_ids");
}

void resharding() {
    const Names labels = {"copy, then\nswitch", "double write +\nblind backfill", "double write +\nput-if-newer",
                          "snapshot +\nlog replay"};
    const Names line_colors = {"C3", "C1", "C2", "C0"}, styles = {"o-", "s-", "^-", "x--"};
    const std::vector<int> rates = {5, 10, 20, 40, 80};
    const std::vector<u64> seeds = {1, 2, 3, 4, 5};
    Vec mean_wrong;
    for (const auto& [strategy, name] : STRATEGIES)
        mean_wrong.push_back(average(curve(seeds, [&](u64 seed) { return migrate(strategy, {.seed = seed}).wrong; })));

    Figure fig(12.5, 4.8);
    const auto ax = fig.subplots(1, 2);
    ax[0]->bar(labels, mean_wrong, 0.75, colors(line_colors));
    for (std::size_t i = 0; i < mean_wrong.size(); ++i)
        ax[0]->text(static_cast<double>(i), mean_wrong[i], f("{:.0f}", mean_wrong[i]), offset(0, 4), ha("center"),
                    va("bottom"), bold());
    ax[0]->set_ylim(0, 560);
    ax[0]->set_ylabel("rows wrong after cutover (of 5,000)");
    ax[0]->set_title("20 app writes per tick, 100-row copy batches\n(mean of 5 runs)");
    for (std::size_t i = 0; i < STRATEGIES.size(); ++i)
        ax[1]->plot(
            rates,
            curve(rates, [&](int rate) { return migrate(STRATEGIES[i].first, {.writes_per_tick = rate}).wrong; }),
            styles[i], color(line_colors[i]), label(replace_all(labels[i], "\n", " ")));
    ax[1]->set_xticks({5, 10, 20, 40, 80});
    ax[1]->set_ylim(-60, 1750);
    ax[1]->set_xlabel("application writes per tick during the migration");
    ax[1]->set_ylabel("rows wrong after cutover");
    ax[1]->set_title("Damage grows with the write rate\n(unless the method is correct)");
    ax[1]->legend(loc("upper left"));
    ax[1]->grid();
    save(fig, "resharding");
}

}  // namespace

int main() {
    keys_moved();
    vnode_balance();
    lookup_cost();
    range_vs_hash();
    hotkey_salting();
    scatter_gather_latency();
    id_layouts();
    btree_ids();
    resharding();
}
