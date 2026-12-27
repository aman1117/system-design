/// Draws every figure of caching/README.md from this folder's own simulations: every number in them is
/// computed here.
///
///     ./run caching/make_figures                  writes caching/images/*.svg
///     ./run caching/make_figures stampede cost    only the figures whose names contain one of the words
#include <map>
#include <set>

#include "caching/cache_sim.hpp"
#include "caching/expiry.hpp"
#include "caching/hot_keys.hpp"
#include "caching/stampede.hpp"
#include "common/args.hpp"
#include "common/plot.hpp"
#include "common/text.hpp"

using namespace caching;
using namespace lab::plot;

const std::map<std::string, std::string> POLICY_COLOR = {
    {"FIFO", "#9e9e9e"}, {"LRU", "#1f77b4"},       {"CLOCK", "#17becf"},   {"LFU", "#8c564b"},
    {"ARC", "#ff7f0e"},  {"W-TinyLFU", "#2ca02c"}, {"S3-FIFO", "#d62728"}, {"Belady", "#000000"}};
const std::string BLUE = "#1f77b4", RED = "#d62728", GREEN = "#2ca02c", ORANGE = "#ff7f0e", GREY = "#7f7f7f";

void save(Figure& fig, const std::string& name) { fig.save("caching/images/" + name + ".svg"); }

Vec times(Vec v, double factor) {
    for (double& x : v) x *= factor;
    return v;
}
/// Different whole numbers from 1 to n, evenly spread on a log axis.
std::set<i64> log_sizes(i64 n, int points) {
    std::set<i64> out;
    for (const double x : geomspace(1, static_cast<double>(n), points)) out.insert(round_even(x));
    return out;
}
// The first tick of an axis can be -0.0; adding 0 makes it a plain 0.
std::string percent_tick(double v) { return f("{:g}%", v + 0.0); }
std::string dollar_tick(double v) { return f("${:,.0f}", v + 0.0); }

// ---------------------------------------------------------------- section 1

void fig_zipf() {
    const i64 n = 100'000;
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    ax[1]->axvline(1, color(GREY), ls(":"));
    int color_index = 0;
    for (const double alpha : {0.6, 0.8, 1.0, 1.2}) {
        Vec rank, probability, cached, received;
        for (const i64 k : log_sizes(n, 60)) {
            rank.push_back(static_cast<double>(k));
            probability.push_back(std::pow(k, -alpha) / harmonic(n, alpha));
            cached.push_back(100.0 * static_cast<double>(k) / static_cast<double>(n));
            received.push_back(100 * top_k_share(n, alpha, k));
        }
        const std::string c = f("C{}", color_index++);
        ax[0]->plot(rank, probability, color(c), label(f("α = {}", alpha)));
        ax[1]->plot(cached, received, color(c), label(f("α = {}", alpha)));
        const double at_1 = 100 * top_k_share(n, alpha, n / 100);
        ax[1]->plot({1}, {at_1}, "o", color(c), ms(5));
        ax[1]->text(1, at_1, f("{:.0f}%", at_1), offset(7, -11), color(c), bold(), fontsize(10));
    }
    ax[0]->set_xscale("log").set_yscale("log").grid().legend(loc("upper right"));
    ax[0]->set_title("Zipf: p(r) = $r^{-α}$ / H(N, α), N = 100,000");
    ax[0]->set_xlabel("popularity rank r (log scale)");
    ax[0]->set_ylabel("P(request is for key r)");
    ax[1]->set_xscale("log").set_ylim(0, 103).grid().legend(loc("upper left"));
    ax[1]->xformat(percent_tick).yformat(percent_tick);
    ax[1]->set_title("Best-case hit ratio of a cache holding the top k keys");
    ax[1]->set_xlabel("top keys cached (share of the catalogue, log scale)");
    ax[1]->set_ylabel("share of requests they receive");
    save(fig, "zipf_popularity");
}

// ---------------------------------------------------------------- section 4

void fig_latency() {
    const Vec hit = {0.5, 0.7, 0.8, 0.9, 0.95, 0.97, 0.98, 0.99, 0.995, 0.999};
    const double qps = 100'000;
    Vec miss, mean, p50, p99, load;
    for (const double h : hit) {
        const Vec ms = sample_latencies(h, 40'000, 5);
        miss.push_back(100 * (1 - h));
        mean.push_back(average(ms));
        p50.push_back(percentile(ms, 50));
        p99.push_back(percentile(ms, 99));
        load.push_back(qps * (1 - h));
    }
    Figure fig(12.5, 4.8);
    const auto ax = fig.subplots(1, 2);
    ax[0]->axvline(1, color(GREY), ls(":"));
    ax[0]->plot(miss, p99, "^-", color(GREEN), label("p99"));
    ax[0]->plot(miss, mean, "o-", color(BLUE), label("mean"));
    ax[0]->plot(miss, p50, "s-", color(ORANGE), label("p50"));
    ax[0]->set_xscale("log").invert_x().set_ylim(0, 27).grid().legend(loc("upper right"));
    ax[0]->set_xticks({50, 20, 10, 5, 2, 1, 0.5, 0.2, 0.1}).xformat(percent_tick);
    ax[0]->set_title("Hit 0.5 ms, miss +10 ms: p99 is a miss until misses < 1%");
    ax[0]->set_xlabel("miss ratio (log scale, better to the right)");
    ax[0]->set_ylabel("latency (ms)");

    ax[1]->plot(times(hit, 100), load, "o-", color(RED));
    for (const double h : {0.9, 0.99, 0.999})
        ax[1]->text(100 * h, qps * (1 - h), f("{:,.0f}/s at {:g}%", qps * (1 - h), 100 * h), offset(-7, -13),
                    ha("right"));
    ax[1]->set_yscale("log").set_ylim(50, 1e5).set_xlim(48, 102).xformat(percent_tick).grid();
    ax[1]->set_title("Backend load = QPS × miss ratio (100,000 req/s)");
    ax[1]->set_xlabel("hit ratio");
    ax[1]->set_ylabel("database QPS (log scale)");
    save(fig, "latency_vs_hit_ratio");
}

// ---------------------------------------------------------------- section 6

void fig_hit_curves() {
    const i64 n_keys = 10'000;
    Figure fig(13, 4.8);
    const auto ax = fig.subplots(1, 3);
    for (std::size_t panel = 0; const double alpha : {0.8, 1.0, 1.2}) {
        Axes& a = *ax[panel++];
        const Trace trace = zipf_trace(n_keys, alpha, 60'000, 1);
        for (const std::string& policy : POLICY_NAMES) {
            Vec size, hits;
            for (const int c : {10, 25, 50, 100, 250, 500, 1000, 2000}) {
                size.push_back(100.0 * c / n_keys);
                hits.push_back(100 * hit_ratio(policy, c, trace));
            }
            a.plot(size, hits, "o-", ms(3.5), color(POLICY_COLOR.at(policy)), ls(policy == "Belady" ? "--" : "-"),
                   label(policy));
        }
        a.set_xscale("log").set_ylim(0, 100).xformat(percent_tick).yformat(percent_tick).grid();
        a.set_title(f("Zipf α = {} (10,000 keys)", alpha));
        a.set_xlabel("cache size (share of the keys, log scale)");
    }
    ax[0]->set_ylabel("hit ratio, warm cache");
    ax[0]->legend(loc("upper left"));
    save(fig, "hit_ratio_curves");
}

void fig_scan_shift() {
    const i64 n_keys = 10'000;
    const std::size_t length = 60'000;
    struct Pattern {
        std::string name;
        Trace trace;
        std::size_t capacity;
        double warmup;
    };
    const std::vector<Pattern> patterns = {
        {"scan-polluted", scan_polluted(n_keys, 1.0, length, 2000, 1000, 2), 500, 0.5},
        {"loop (1,100 keys, C = 1,000)", loop_trace(1100, 22'000), 1000, 0.5},
        {"shifting hot set", shifting_hot_set(n_keys, 1.0, length, 4, 3), 500, 0.0}};
    Figure fig(13.5, 5);
    const auto ax = fig.subplots(1, 2, {.width_ratios = {1.25, 1}, .height_ratios = {}});
    const double width = 0.8 / static_cast<double>(POLICY_NAMES.size());
    std::vector<std::string> names;
    for (const Pattern& p : patterns) names.push_back(p.name);
    for (std::size_t j = 0; j < POLICY_NAMES.size(); ++j) {
        const std::string& policy = POLICY_NAMES[j];
        Vec x, hits;
        for (std::size_t i = 0; i < patterns.size(); ++i) {
            const Pattern& p = patterns[i];
            x.push_back(static_cast<double>(i) + (static_cast<double>(j) - 3.5) * width);
            hits.push_back(100 * hit_ratio(policy, p.capacity, p.trace, p.warmup));
            ax[0]->text(x.back(), hits.back() + 1.2, f("{:.0f}", hits.back()), ha("center"), fontsize(8.5));
        }
        ax[0]->bar(x, hits, width, color(POLICY_COLOR.at(policy)), label(policy));
    }
    ax[0]->set_ylim(0, 116).grid(true, "y").legend(loc("upper center"), ncol(4));
    ax[0]->set_xticks({0, 1, 2}, names).set_yticks({0, 20, 40, 60, 80, 100}).yformat(percent_tick);
    ax[0]->set_title("Patterns that break naive policies (cache = 500 unless noted)");
    ax[0]->set_ylabel("hit ratio");

    const int window = 1500;
    for (const double change : {15, 30, 45}) ax[1]->axvline(change, color(GREY), ls(":"));
    for (const char* policy : {"LRU", "LFU", "ARC", "W-TinyLFU", "S3-FIFO"}) {
        const Vec hits = windowed_hit_ratio(policy, 500, patterns[2].trace, window);
        Vec thousands;
        for (std::size_t i = 1; i <= hits.size(); ++i) thousands.push_back(static_cast<double>(i) * window / 1000);
        ax[1]->plot(thousands, times(hits, 100), color(POLICY_COLOR.at(policy)), label(policy));
    }
    ax[1]->yformat(percent_tick).grid().legend(loc("lower left"));
    ax[1]->set_title("Shifting hot set: LFU's stale counts never recover");
    ax[1]->set_xlabel("requests (thousands); dotted = the hot set changes");
    ax[1]->set_ylabel(f("hit ratio per {:,} requests", window));
    save(fig, "scan_and_shift");
}

// ---------------------------------------------------------------- section 7

void fig_che() {
    const i64 n_keys = 10'000;
    const std::vector<i64> sizes = {5, 10, 25, 50, 100, 250, 500, 1000, 2500, 5000};
    const auto share = [&](i64 size) { return 100.0 * static_cast<double>(size) / static_cast<double>(n_keys); };
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    for (std::size_t panel = 0; const double alpha : {0.8, 1.0}) {
        Axes& a = *ax[panel++];
        const std::vector<double> probs = zipf_probs(n_keys, alpha);
        Vec x, che, ideal, dots;
        for (const i64 size : log_sizes(n_keys - 1, 40)) {
            x.push_back(share(size));
            che.push_back(100 * che_lru_hit_ratio(probs, size));
            ideal.push_back(100 * top_k_share(n_keys, alpha, size));
        }
        for (const i64 size : sizes) dots.push_back(share(size));
        a.plot(x, ideal, "--", color(GREEN), label("ideal: top-C keys pinned"));
        a.plot(x, che, color(BLUE), label("Che's approximation (LRU)"));
        a.plot(dots, times(lru_curve(zipf_trace(n_keys, alpha, 200'000, 4), sizes), 100), "o", color(BLUE),
               label("simulated LRU (Mattson, one pass)"));
        a.set_xscale("log").set_ylim(0, 103).grid().legend(loc("upper left"));
        a.xformat(percent_tick).yformat(percent_tick);
        a.set_title(f("Zipf α = {}: LRU vs the frequency ideal", alpha));
        a.set_xlabel("cache size (share of the keys, log scale)");
        a.set_ylabel("hit ratio");
    }
    save(fig, "lru_che");
}

// ---------------------------------------------------------------- section 8

void fig_expiry() {
    Figure fig(13, 4.8);
    const auto ax = fig.subplots(1, 2);
    const auto resident = [&](const std::string& text, bool active, bool fast, const std::string& c) {
        ExpiryScenario s{.duration = 300, .write_rate = 2000, .ttl = {30, 90}, .measure_every = 2};
        s.config.active = active;
        s.config.fast_cycles = fast;
        const ExpiryStats r = simulate_expiry(s);
        ax[0]->plot(r.time, times(r.stale_share, 100), color(c), label(text));
    };
    resident("lazy expiry only", false, false, RED);
    resident("+ active slow cycle (10/s)", true, false, ORANGE);
    resident("+ fast cycles (Redis default)", true, true, GREEN);
    ax[0]->axhline(10, color(GREY), ls(":"), label("10% repeat threshold"));
    ax[0]->set_ylim(0, 85).yformat(percent_tick).grid().legend(loc("upper left"));
    ax[0]->set_title("2,000 keys/s expire; reads touch only the newest 1,000 keys");
    ax[0]->set_xlabel("time (s)");
    ax[0]->set_ylabel("expired but resident (share of keys with a TTL)");

    const auto storm_work = [&](const std::string& text, Ttl ttl, const std::string& c) {
        ExpiryScenario s{.duration = 90, .write_rate = 200, .ttl = {30, 90}, .preload = 500'000, .preload_ttl = ttl};
        s.measure_every = 10;
        const ExpiryStats r = simulate_expiry(s);
        ax[1]->plot(r.cycle_time, r.all_ms, color(c), label(text));
    };
    storm_work("one 60 s TTL", 60.0, RED);
    storm_work("TTL × U(0.8, 1.2)", {48, 72}, GREEN);
    ax[1]->axhline(25, color(GREY), ls(":"), label("slow-cycle budget: 25 ms"));
    ax[1]->set_xlim(40, 80).set_ylim(0, 70).grid().legend(loc("upper right"));
    ax[1]->set_title("Expiry storm: 500,000 keys written at t = 0");
    ax[1]->set_xlabel("time (s)");
    ax[1]->set_ylabel("ms spent expiring per 100 ms window");
    save(fig, "expiry");
}

// ---------------------------------------------------------------- sections 9 and 10

/// The start of each interval of `width` seconds.
Vec interval_starts(double width, std::size_t n) {
    Vec t;
    for (std::size_t i = 0; i < n; ++i) t.push_back(static_cast<double>(i) * width);
    return t;
}

void fig_stampede() {
    const Scenario s{.duration = 21, .seed = 7};  // one key, 2,000 req/s, TTL 5 s, recompute 200 ms
    const double width = 0.05;
    const std::vector<std::string> names = {"none", "singleflight", "XFetch", "stale-while-revalidate"};
    Figure fig(12.5, 6.6);
    const auto ax = fig.subplots(2, 2);
    for (std::size_t i = 0; i < STRATEGIES.size(); ++i) {
        const StampedeResult r = simulate(STRATEGIES[i], s);
        const std::vector<i64> calls = r.calls_per_bucket(width, s.duration);
        const i64 peak = *std::max_element(calls.begin(), calls.end());
        Axes& a = *ax[i];
        a.axvline(s.ttl, color(GREY), ls(":"));
        a.step(interval_starts(width, calls.size()), calls, where("post"), color(RED), lw(1.4));
        if (peak < 5) a.set_yticks(to_vec(arange(peak + 1)));  // counts: no ticks at 0.2 calls
        a.set_ylim(0, static_cast<double>(peak) * 1.12).set_xlim(0, s.duration).grid();
        const std::string counts = f("{:,} backend calls, {:,} clients waited, {:,} stale", r.calls.size(),
                                     r.clients_blocked(), r.stale_served);
        a.set_title(names[i] + ": " + counts, fontsize(11.5));
        if (i % 2 == 0) a.set_ylabel("backend queries per 50 ms");
        if (i >= 2) a.set_xlabel("time (s); dotted: the first TTL ends");
    }
    fig.suptitle("One hot key: 2,000 req/s, TTL 5 s, recompute 200 ms", fontsize(13));
    save(fig, "stampede");
}

void fig_avalanche() {
    Scenario s{.rate = 20'000, .ttl = 20, .compute = 0.05, .duration = 60, .n_keys = 2000, .alpha = 0.8, .seed = 11};
    const double width = 0.1;
    Figure fig(12, 4.8);
    Axes& ax = fig.axes();
    const auto draw = [&](const std::string& text, const std::string& c) {
        Vec per_second = to_vec(simulate(Strategy::Singleflight, s).calls_per_bucket(width, s.duration));
        per_second = times(per_second, 1 / width);
        const double peak = *std::max_element(per_second.begin(), per_second.end());
        ax.step(interval_starts(width, per_second.size()), per_second, where("post"), color(c), lw(1.3),
                label(f("{}: peak {:,.0f}/s", text, peak)));
    };
    s.preload = false;
    draw("cold start (empty cache)", GREY);
    s.preload = true;
    draw("all written at t = 0, same TTL", RED);
    s.jitter = 0.2;
    draw("all written at t = 0, TTL ±20% jitter", GREEN);
    ax.set_yscale("symlog", 100).set_ylim(-4, 40'000).set_xlim(-1, 61).grid().legend(loc("upper right"));
    ax.set_title("Cache avalanche: synchronized expiry vs TTL jitter");
    ax.set_xlabel("time (s); 2,000 keys (Zipf 0.8), 20,000 req/s, TTL 20 s, singleflight per key");
    ax.set_ylabel("backend queries/s (log scale above 100)");
    save(fig, "avalanche");
}

// ---------------------------------------------------------------- section 11

void fig_hot_keys() {
    const std::vector<std::string> titles = {"baseline: consistent hashing", "+ L1 cache (100 keys, 1 s TTL)",
                                             "+ top-10 keys × 8 copies"};
    Figure fig(13, 4.6);
    const auto ax = fig.subplots(1, 3);
    for (std::size_t i = 0; i < SCHEMES.size(); ++i) {
        const ShardLoads r = shard_loads(SCHEMES[i]);
        Axes& a = *ax[i];
        std::vector<std::string> bar_colors;
        for (const double qps : r.qps) bar_colors.push_back(qps == r.max_qps ? RED : BLUE);
        a.bar(arange(static_cast<i64>(r.qps.size())), r.qps, 0.8, colors(bar_colors));
        a.axhline(r.mean_qps, color("#333333"), ls("--"), label(f("mean {:,.0f}/s", r.mean_qps)));
        a.set_ylim(0, 21'000).grid(true, "y").legend(loc("upper left"));
        const std::string result = f("max/mean {:.2f}: {:,.0f}/s on the hottest shard", r.max_over_mean, r.max_qps);
        a.set_title(titles[i] + "\n" + result, fontsize(11));
        a.set_xlabel("shard (red = hottest)");
    }
    ax[0]->set_ylabel("requests/s reaching the shard");
    save(fig, "hot_keys");
}

// ---------------------------------------------------------------- section 12

void fig_cost() {
    const CostModel m;
    const std::vector<Bucket> keys = zipf_buckets(m.n_objects, m.alpha);
    const Cost best = cost_optimum(m, keys);
    const auto n = static_cast<double>(m.n_objects);

    std::set<i64> sizes = {best.objects};
    for (const double share : logspace(-4, 0, 401)) sizes.insert(static_cast<i64>(share * n));
    for (const double share : linspace(0.1, 0.6, 201)) sizes.insert(static_cast<i64>(share * n));
    Vec x, ram, db, total;
    for (const i64 objects : sizes) {
        const Cost c = lru_cost(objects, m, keys);
        x.push_back(100 * static_cast<double>(objects) / n);
        ram.push_back(c.ram);
        db.push_back(c.db);
        total.push_back(c.total);
    }
    Vec row_x, row_total;
    for (const double share : {0.001, 0.01, 0.1, 0.2, 0.3, 0.5, 1.0}) {
        row_x.push_back(100 * share);
        row_total.push_back(lru_cost(static_cast<i64>(share * n), m, keys).total);
    }

    Figure fig(12, 5.2);
    Axes& ax = fig.axes();
    ax.plot(x, total, color("black"), lw(2.2), label("total"));
    ax.step(x, db, where("mid"), color(RED), label("database nodes for the misses"));
    ax.plot(x, ram, color(BLUE), label("cache RAM"));
    ax.plot(row_x, row_total, "s", color(GREY), ms(6), label("rows of the README table"));
    const double best_x = 100 * static_cast<double>(best.objects) / n;
    ax.plot({best_x}, {best.total}, "o", color("black"), ms(7));
    const std::string note =
        f("minimum \\${:,.0f}/month at {:.1f}% of the catalogue\n"
          "({:,.0f} GB, LRU hit ratio {:.1%}, {} DB nodes)",
          best.total, best_x, best.gb, best.hit, best.db_nodes);
    ax.annotate(note, {best_x, best.total}, {19, 50'500}, ha("center"), shrink(6));
    ax.set_xscale("log").set_ylim(0, 75'000).grid().legend(loc("upper right"));
    ax.xformat(percent_tick).yformat(dollar_tick);
    ax.set_title("Cost model: 300k reads/s, Zipf 0.9; \\$10/GB-month RAM, \\$1,500/month per 5,000-QPS DB node");
    ax.set_xlabel("cache size (share of $10^9$ objects of 4 KB, log scale)");
    ax.set_ylabel("cost per month");
    save(fig, "cost_curve");
}

int main(int argc, char** argv) {
    Args args(argc, argv, "Draw the figures of caching/README.md.");
    const std::vector<std::string> wanted =
        args.positional("name ...", "only figures whose names contain one of these words");
    args.done();
    const std::vector<std::pair<std::string, void (*)()>> figures = {{"zipf", fig_zipf},
                                                                     {"latency", fig_latency},
                                                                     {"hit_curves", fig_hit_curves},
                                                                     {"scan_shift", fig_scan_shift},
                                                                     {"che", fig_che},
                                                                     {"expiry", fig_expiry},
                                                                     {"stampede", fig_stampede},
                                                                     {"avalanche", fig_avalanche},
                                                                     {"hot_keys", fig_hot_keys},
                                                                     {"cost", fig_cost}};
    for (const auto& figure : figures) {
        const auto matches = [&](const std::string& word) { return contains(figure.first, word); };
        if (wanted.empty() || std::any_of(wanted.begin(), wanted.end(), matches)) figure.second();
    }
}
