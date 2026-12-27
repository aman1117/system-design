/// Draw every figure in probabilistic/README.md from the module's own code.
///
/// Each figure is a measurement (or the module's formula next to a measurement), with fixed seeds,
/// so re-running produces the same pictures:
///
///   bloom_fpr.svg        Bloom FPR vs bits per item and vs k, measured vs (1 - e^(-kn/m))^k
///   space_per_item.svg   bits per item vs target FPR: floor, Bloom, cuckoo (formula + measured)
///   cms_error.svg        Count-Min / conservative update / Count sketch error vs width; relative
///                        error by item frequency
///   hll_error.svg        HLL standard error vs number of registers, measured vs 1.04/sqrt(m)
///   hll_bias.svg         raw vs classic (linear counting switch) vs Ertl estimator across n
///   lsh_scurve.svg       LSH S-curves 1 - (1 - s^r)^b, with measured MinHash points
///   heavy_hitters.svg    top-20 recall vs counters; Space-Saving bounds vs true counts
///   similarity.svg       MinHash estimate vs exact Jaccard; SimHash distances near-dup vs not
///   memory.svg           memory for 10^9 items: exact structures vs sketches (log scale)
///
///     ./run probabilistic/make_figures
#include "common/check.hpp"
#include "common/plot.hpp"
#include "probabilistic/bloom.hpp"
#include "probabilistic/cms.hpp"
#include "probabilistic/cuckoo.hpp"
#include "probabilistic/heavy_hitters.hpp"
#include "probabilistic/hll.hpp"
#include "probabilistic/minhash.hpp"
#include "probabilistic/sizing.hpp"
#include "probabilistic/streams.hpp"

using namespace probabilistic;
using namespace lab::plot;

const std::string OUT = "probabilistic/images/";

/// Tick numbers as percentages: "10%", "0.01%", "−5%".
std::string percent(double v) {
    const double value = round_to(100 * v, 6);
    return value == 0 ? "0%" : replace_all(f("{:g}%", value), "-", "−");
}

template <class Filter>
double fpr_after_filling(Filter filter, i64 n, i64 queries) {
    for (i64 key = 0; key < n; ++key) filter.add(key);
    return measure_fpr(filter, queries);
}

struct Measured {
    double bits_per_item, fpr;
};

/// Returns the measured points of the left panel: the next figure shows them again.
std::vector<Measured> fig_bloom() {
    const i64 n = 5000, queries = 40'000;
    std::vector<Measured> points;
    Vec ratios, measured, theory, broken;
    std::vector<std::tuple<int, std::string, std::string, std::string>> shown;
    for (const int ratio : {2, 4, 6, 8, 10, 12, 14, 16, 20}) {
        const FilterSize size{static_cast<u64>(ratio * n),
                              std::max(1, static_cast<int>(round_even(ratio * std::numbers::ln2)))};
        const u64 seed = static_cast<u64>(ratio);
        ratios.push_back(ratio);
        measured.push_back(fpr_after_filling(BloomFilter(size, seed), n, queries));
        broken.push_back(fpr_after_filling(BrokenBloomFilter(size, seed), n, queries));
        theory.push_back(expected_fpr(n, size));
        points.push_back({static_cast<double>(ratio), measured.back()});
        shown.push_back({ratio, f("{:.4%}", measured.back()), f("{:.4%}", theory.back()), f("{:.2%}", broken.back())});
    }
    Vec ks, measured_k, theory_k;
    std::vector<std::tuple<int, std::string, std::string>> shown_k;
    for (int k = 1; k <= 15; ++k) {
        const FilterSize size{10 * n, k};
        ks.push_back(k);
        measured_k.push_back(fpr_after_filling(BloomFilter(size, static_cast<u64>(100 + k)), n, queries));
        theory_k.push_back(expected_fpr(n, size));
        shown_k.push_back({k, f("{:.3%}", measured_k.back()), f("{:.3%}", theory_k.back())});
    }
    print("    bloom m/n -> measured/formula/broken: {}", shown);
    print("    bloom k -> measured/formula at m/n=10: {}", shown_k);

    Figure fig(11, 4.5);
    const auto ax = fig.subplots(1, 2);
    ax[0]->set_yscale("log").grid(true, "both", true);
    ax[0]->plot(ratios, theory, "-", color("C0"), label("formula $(1 - e^{-kn/m})^k$, k = (m/n) ln 2"));
    ax[0]->plot(ratios, measured, "o", color("C0"), label(f("measured (n = {:,}, {:,} queries)", n, queries)));
    ax[0]->plot(ratios, broken, "s--", color("C3"), label("broken: same hash for all k"), zorder(1.9));
    ax[0]->set_xticks({2, 4, 6, 8, 10, 12, 14, 16, 18, 20}).yformat(percent);
    ax[0]->set_xlabel("bits per item (m / n)").set_ylabel("false-positive rate");
    ax[0]->set_title("Bloom FPR falls exponentially with bits per item").legend(loc("lower left"));

    ax[1]->set_yscale("log").grid(true, "both", true);
    ax[1]->plot(ks, theory_k, "-", color("C1"), label("formula"));
    ax[1]->plot(ks, measured_k, "o", color("C1"), label("measured"));
    ax[1]->axvline(10 * std::numbers::ln2, color("gray"), ls(":"), label("optimum k = (m/n) ln 2 = 6.9"), zorder(1.9));
    ax[1]->set_xticks({1, 3, 5, 7, 9, 11, 13, 15}).set_yticks({0.01, 0.02, 0.03, 0.05, 0.1}).yformat(percent);
    ax[1]->set_xlabel("number of hash functions k").set_ylabel("false-positive rate");
    ax[1]->set_title("m/n = 10: too few or too many hashes both hurt").legend(loc("upper right"));
    fig.save(OUT + "bloom_fpr.svg");
    return points;
}

void fig_space(const std::vector<Measured>& bloom) {
    // Fine steps, because the cuckoo curve jumps by one whole bit of fingerprint at a time.
    const ArrD ps = logspace(-6, -0.7, 2000);
    double first_win = 0, always_wins = 1;  // where the cuckoo curve first dips under Bloom's, and where it stays under
    for (const double p : ps) {
        if (cuckoo_bits_per_item(p) < bloom_bits_per_item(p)) first_win = std::max(first_win, p);
        else always_wins = std::min(always_wins, p);
    }
    std::vector<std::pair<std::string, double>> shown;
    Vec cuckoo_fpr, cuckoo_bits;
    for (const int bits : {6, 8, 10, 12, 14}) {
        CuckooFilter filter(
            {.capacity = 1 << 13, .bucket_size = 4, .fingerprint_bits = bits, .seed = static_cast<u64>(bits)});
        for (i64 key = 0; filter.load_factor() < 0.95 && filter.insert(key);) ++key;
        const double fpr = measure_fpr(filter, 60'000);
        if (fpr == 0) continue;
        cuckoo_fpr.push_back(fpr), cuckoo_bits.push_back(filter.bits_per_item());
        shown.push_back({f("{:.4%}", fpr), round_to(filter.bits_per_item(), 2)});
    }
    print("    cuckoo (fpr, bits/item): {}", shown);
    print("    cuckoo smaller than Bloom: first at p = {:.3%}, always below p = {:.3%}", first_win, always_wins);

    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    ax.set_xscale("log").invert_x().grid(true, "both", true);
    ax.axvspan(always_wins, first_win, color("#f2e6c9"),
               label(f("Bloom and cuckoo take turns ({:.1%} to {:.2%})", first_win, always_wins)));
    ax.plot(ps, ps.map(lower_bound_bits_per_item), "k-", label("lower bound $\\log_2(1/p)$"));
    ax.plot(ps, ps.map(bloom_bits_per_item), "C0-", label("Bloom $1.44\\,\\log_2(1/p)$"));
    ax.plot(ps, ps.map([](double p) { return cuckoo_bits_per_item(p); }), "C2-",
            label("cuckoo (b = 4, 95.5% load) $\\lceil\\log_2(8/p)\\rceil / 0.955$"));
    Vec bloom_fpr, bloom_bits;
    for (const Measured& m : bloom)
        if (m.fpr > 0) bloom_fpr.push_back(m.fpr), bloom_bits.push_back(m.bits_per_item);
    ax.plot(bloom_fpr, bloom_bits, "C0o", label("Bloom measured"));
    ax.plot(cuckoo_fpr, cuckoo_bits, "C2s", label("cuckoo measured (f = 6, 8, 10, 12, 14)"));
    ax.xformat(percent)
        .set_xlabel("target false-positive rate p (log scale, stricter to the right)")
        .set_ylabel("bits per item");
    ax.set_title("Space per item: Bloom wastes 44% over the floor; cuckoo wins below about 0.1%")
        .legend(loc("upper left"));
    fig.save(OUT + "space_per_item.svg");
}

/// Points that would land on the same spot of a log-log plot, drawn once.
std::pair<Vec, Vec> without_overlaps(const std::vector<Point>& points) {
    std::set<std::pair<i64, i64>> seen;
    std::pair<Vec, Vec> out;
    for (const auto& [x, y] : points)
        if (seen.insert({round_even(90 * std::log10(x)), round_even(90 * std::log10(y))}).second)
            out.first.push_back(x), out.second.push_back(y);
    return out;
}

void fig_cms() {
    const std::vector<Item> stream = zipf_stream(50'000, 30'000, 1.0, Random(3));
    const Counts counts = exact_counts(stream);
    const auto n = static_cast<i64>(stream.size());
    const std::vector<int> widths = {50, 100, 200, 400, 800, 1600, 3200};
    struct Series {
        std::string name, color;
        Vec mean, max;
        std::vector<std::pair<double, double>> shown;
        void add(const ErrorSummary& s) {
            mean.push_back(s.mean_abs), max.push_back(s.max_abs);
            shown.push_back({round_to(s.mean_abs, 1), s.max_abs});
        }
    };
    std::vector<Series> all = {{"CMS", "C0", {}, {}, {}}, {"CU", "C1", {}, {}, {}}, {"Count sketch", "C2", {}, {}, {}}};
    for (const int w : widths) {
        all[0].add(error_summary(build(stream, CountMinSketch(w, 4, 1)), counts, n));
        all[1].add(error_summary(build(stream, CountMinSketch(w, 4, 1, /*conservative=*/true)), counts, n));
        all[2].add(error_summary(build(stream, CountSketch(w, 4, 1)), counts, n));
    }
    for (const Series& s : all) print("    {} (mean, max) by width {}: {}", s.name, widths, s.shown);

    Figure fig(11, 4.7);
    const auto ax = fig.subplots(1, 2);
    ax[0]->set_xscale("log").set_yscale("log").grid(true, "both", true);
    std::vector<Handle> key;
    for (const Series& s : all) {
        ax[0]->plot(widths, s.mean, "o-", color(s.color));
        ax[0]->plot(widths, s.max, "^:", color(s.color));
        key.push_back(line_handle(s.name, color(s.color), lw(3)));
    }
    Vec bound;
    for (const int w : widths) bound.push_back(std::numbers::e / w * static_cast<double>(n));
    ax[0]->plot(widths, bound, "k--");
    key.push_back(line_handle("mean absolute error", "o-", color("#444444")));
    key.push_back(line_handle("largest absolute error", "^:", color("#444444")));
    key.push_back(line_handle("CMS bound $\\varepsilon N = (e / w) N$", "k--"));
    ax[0]
        ->set_ylim(0.35, 6000)
        .set_xlabel("width w (counters per row, depth d = 4)")
        .set_ylabel("absolute error (events)");
    ax[0]->set_title(f("Error vs width, Zipf stream N = {:,}", n)).legend(key, loc("lower left"), ncol(2));

    const int w = 272;
    const CountMinSketch cms = build(stream, CountMinSketch(w, 4, 2)),
                         cu = build(stream, CountMinSketch(w, 4, 2, /*conservative=*/true));
    std::vector<Point> cms_ratio, cu_ratio;
    for (const auto& [x, c] : counts) {
        const double truth = static_cast<double>(c);
        cms_ratio.push_back({truth, static_cast<double>(cms.estimate(x)) / truth});
        cu_ratio.push_back({truth, static_cast<double>(cu.estimate(x)) / truth});
    }
    const auto worst_above = [](const std::vector<Point>& points, double events) {
        double worst = 1;
        for (const auto& [truth, ratio] : points)
            if (truth > events) worst = std::max(worst, ratio);
        return worst - 1;
    };
    print("    w = {}: worst error {:.1%} above 1,000 events (CMS), {:.1%} above 100 events (CU)", w,
          worst_above(cms_ratio, 1000), worst_above(cu_ratio, 100));
    const auto [cms_x, cms_y] = without_overlaps(cms_ratio);
    const auto [cu_x, cu_y] = without_overlaps(cu_ratio);
    ax[1]->set_xscale("log").set_yscale("log").grid(true, "both", true);
    ax[1]->axhline(1, color("k"), lw(0.8));
    ax[1]->plot(cms_x, cms_y, ".", color("C0"), ms(4), alpha(0.6), label("CMS"));
    ax[1]->plot(cu_x, cu_y, ".", color("C1"), ms(4), alpha(0.6), label("CU"));
    ax[1]->set_xlabel("true frequency of the item (events)").set_ylabel("estimate / truth");
    ax[1]->set_title(f("w = {}, d = 4: heavy items are precise, rare ones are noise", w));
    ax[1]->legend({line_handle("CMS (one dot per item)", "o", color("C0")),
                   line_handle("CU (conservative update)", "o", color("C1"))},
                  loc("upper right"));
    fig.save(OUT + "cms_error.svg");
}

void fig_hll_error() {
    Vec ms_, theory, measured;
    std::vector<std::tuple<int, std::string, std::string>> shown;
    for (int p = 4; p <= 14; ++p) {
        const u64 n = 20ULL << p;  // 20 m
        Vec errors;
        for (u64 t = 0; t < (p <= 10 ? 40 : 24); ++t) {
            HyperLogLog h(p, t * 31 + static_cast<u64>(p));
            h.add_ints(t * 100'000'000, t * 100'000'000 + n);
            errors.push_back(h.estimate() / static_cast<double>(n) - 1);
        }
        ms_.push_back(1 << p), theory.push_back(standard_error(p)), measured.push_back(std_dev(errors));
        shown.push_back({p, f("{:.2%}", measured.back()), f("{:.2%}", theory.back())});
    }
    print("    hll p -> measured / theory: {}", shown);

    Figure fig(10, 4.6);
    Axes& ax = fig.axes();
    ax.set_xscale("log").set_yscale("log").grid(true, "both", true);
    ax.plot(ms_, theory, "k-", label("$1.04 / \\sqrt{m}$"));
    ax.plot(ms_, measured, "o", color("C3"), label("measured std of relative error (n = 20 m)"));
    for (const int p : {4, 10, 14}) {
        const auto i = static_cast<std::size_t>(p - 4);
        const std::string note = f("p = {}: {}, {:.1%}", p, human(static_cast<double>(hll_bytes(p))), measured[i]);
        if (p == 4) ax.text(ms_[i], measured[i], note, va("bottom"), offset(7, 4), fontsize(10));
        else ax.text(ms_[i], measured[i], note, ha("right"), va("top"), offset(-7, -3), fontsize(10));
    }
    ax.set_xticks({16, 64, 256, 1024, 4096, 16384}).xformat([](double m) { return f("{:,.0f}", m); });
    ax.set_yticks({0.01, 0.02, 0.05, 0.1, 0.2, 0.3}).yformat(percent);
    ax.set_xlabel("registers $m = 2^p$ (log scale)").set_ylabel("relative standard error");
    ax.set_title("HyperLogLog: 4x the memory halves the error").legend(loc("upper right"));
    fig.save(OUT + "hll_error.svg");
}

void fig_hll_bias() {
    const int p = 10, m = 1 << p, trials = 20;
    std::vector<u64> checkpoints;
    for (const double x : logspace(1, std::log10(60.0 * m), 45))
        if (const auto n = static_cast<u64>(x); checkpoints.empty() || n > checkpoints.back()) checkpoints.push_back(n);
    struct Series {
        std::string name;
        std::vector<Vec> errors;  ///< errors[j] = relative error of every sketch at checkpoint j
    };
    std::vector<Series> all = {{"raw", {}}, {"classic", {}}, {"Ertl", {}}};
    for (Series& s : all) s.errors.resize(checkpoints.size());
    for (u64 t = 0; t < trials; ++t) {
        HyperLogLog h(p, 700 + t);
        const u64 base = t * 100'000'000;
        u64 done = 0;
        for (std::size_t j = 0; j < checkpoints.size(); ++j) {
            h.add_ints(base + done, base + checkpoints[j]);
            done = checkpoints[j];
            const auto n = static_cast<double>(done);
            all[0].errors[j].push_back(h.raw_estimate() / n - 1);
            all[1].errors[j].push_back(h.classic_estimate() / n - 1);
            all[2].errors[j].push_back(h.estimate() / n - 1);
        }
    }

    Figure fig(10.5, 4.8);
    Axes& ax = fig.axes();
    ax.set_xscale("log").grid(true, "both", true);
    ax.axhline(0, color("k"), lw(0.8));
    ax.axvline(2.5 * m, color("gray"), ls(":"), label("2.5 m: classic switches from linear counting"));
    const std::vector<std::string> colour = {"C0", "C1", "C2"};
    for (std::size_t i = 0; i < all.size(); ++i) {
        Vec mean, sd, lo, hi;
        std::size_t worst = 0;
        for (std::size_t j = 0; j < checkpoints.size(); ++j) {
            mean.push_back(average(all[i].errors[j])), sd.push_back(std_dev(all[i].errors[j]));
            lo.push_back(mean[j] - sd[j]), hi.push_back(mean[j] + sd[j]);
            if (checkpoints[j] > 50 && (checkpoints[worst] <= 50 || std::abs(mean[j]) > std::abs(mean[worst])))
                worst = j;
        }
        print("    {}: worst mean error {:+.2%} at n = {:,}; mean sd {:.2%}", all[i].name, mean[worst],
              checkpoints[worst], average(sd));
        ax.fill_between(checkpoints, lo, hi, color(colour[i]), alpha(0.15));
        ax.plot(checkpoints, mean, "-", color(colour[i]), label(f("{}: mean of {} sketches", all[i].name, trials)));
    }
    ax.set_ylim(-0.15, 0.3).yformat(percent);
    ax.set_xlabel(f("true distinct count n (log scale), m = {:,} registers", m))
        .set_ylabel("relative error (mean ± 1 sd)");
    ax.set_title("Estimators across the range: raw HLL is useless for small n; Ertl is flat").legend(loc("upper left"));
    fig.save(OUT + "hll_bias.svg");
}

void fig_lsh() {
    Figure fig(10, 4.8);
    Axes& ax = fig.axes();
    ax.grid(true);
    const double at_threshold = 1 - 1 / std::numbers::e;  // 1 - (1 - 1/b)^b for a large b
    ax.axhline(at_threshold, color("gray"), ls(":"), lw(1.2));
    ax.text(0.19, at_threshold, "about 64%: one band is expected to match", color("#555555"), va("bottom"),
            offset(0, 3), fontsize(9.5));
    struct Config {
        int b, r;
        std::string color;
        double x, y;  // where its label goes
    };
    const ArrD s = linspace(0, 1, 101);
    for (const Config& c : {Config{50, 2, "C0", 0.145, 0.42},
                            {20, 5, "C1", 0.5, 0.3},
                            {10, 10, "C2", 0.755, 0.3},
                            {5, 20, "C3", 0.925, 0.3}}) {
        ax.plot(s, s.map([&](double x) { return candidate_probability(x, c.b, c.r); }), "-", color(c.color));
        const double threshold = lsh_threshold(c.b, c.r);
        ax.plot(Vec{threshold}, Vec{candidate_probability(threshold, c.b, c.r)}, "o", color(c.color), mfc("white"),
                mew(1.6), ms(7), zorder(2.4));
        ax.text(c.x, c.y, f("b = {}, r = {}\nthreshold\n≈ {:.2f}", c.b, c.r, threshold), color(c.color), va("top"),
                fontsize(10));
    }
    Random rng(9);
    const MinHash minhash(100, 5);
    const int tries = 120;
    Vec xs, ys;
    std::vector<std::tuple<double, double, double>> shown;
    for (const double target : linspace(0.1, 0.95, 12)) {
        int hits = 0;
        for (int t = 0; t < tries; ++t) {
            const auto [a, b] = set_pair_with_jaccard(target, 20, rng);
            hits += any_band_equal(minhash.signature(a), minhash.signature(b), 20, 5);
        }
        xs.push_back(static_cast<double>(round_even(target * 20)) / 20),
            ys.push_back(static_cast<double>(hits) / tries);
        shown.push_back({xs.back(), round_to(ys.back(), 3), round_to(candidate_probability(xs.back(), 20, 5), 3)});
    }
    print("    lsh measured (s, rate, theory): {}", shown);
    ax.plot(xs, ys, "ko");
    ax.set_xlim(-0.03, 1.09).set_xticks({0, 0.2, 0.4, 0.6, 0.8, 1.0}).yformat(percent);
    ax.set_xlabel("Jaccard similarity s of a pair").set_ylabel("P(pair becomes a candidate)");
    ax.set_title("LSH banding turns similarity into a step function: $1 - (1 - s^r)^b$, k = 100");
    ax.legend({line_handle("measured, b = 20, r = 5 (120 MinHash pairs per point)", "ko"),
               line_handle("threshold $(1/b)^{1/r}$", "o", color("#666666"), mfc("white"), mew(1.6))},
              loc("upper center"), anchor(0.5, -0.17), ncol(2), no_frame());
    fig.save(OUT + "lsh_scurve.svg");
}

void fig_heavy() {
    const std::vector<Item> stream = zipf_stream(50'000, 30'000, 1.0, Random(4));
    const Counts counts = exact_counts(stream);
    const std::set<Item> truth = items_of(most_common(counts, 20));
    const std::vector<int> ks = {20, 40, 80, 160, 320, 640, 1280};
    Dict<std::string, Vec> found;
    const std::string cms_name = "CMS (k/4 x 4) + top-20 heap";
    for (const int k : ks) {
        found["Space-Saving"].push_back(recall(items_of(build(stream, SpaceSaving(k)).top(20)), truth));
        found["Misra-Gries"].push_back(recall(items_of(most_common(build(stream, MisraGries(k)).counters, 20)), truth));
        found[cms_name].push_back(
            recall(items_of(build(stream, CountMinTopK(20, std::max(1, k / 4), 4)).items()), truth));
    }
    print("    recall by k {} {}", ks, found);

    Figure fig(11, 4.6);
    const auto ax = fig.subplots(1, 2);
    ax[0]->set_xscale("log").grid(true, "both", true);
    ax[0]->plot(ks, found["Space-Saving"], "s--", color("C0"), ms(9), label("Space-Saving"));
    ax[0]->plot(ks, found["Misra-Gries"], "o-", color("C1"), ms(5), label("Misra-Gries"));
    ax[0]->plot(ks, found[cms_name], "o-", color("C2"), ms(5), label(cms_name));
    ax[0]
        ->set_ylim(0, 1.05)
        .yformat(percent)
        .set_xlabel("counters k (log scale)")
        .set_ylabel("recall of the true top 20");
    Vec at(ks.begin(), ks.end());
    ax[0]->set_xticks(at).set_title(f("Top-20 on a Zipf stream (N = {:,})", stream.size())).legend(loc("lower right"));

    const int k = 200;
    const SpaceSaving ss = build(stream, SpaceSaving(k));
    std::vector<Item> shown;  // the 60 largest counters, by true count
    for (const auto& [x, c] : ss.top(60)) shown.push_back(x);
    std::stable_sort(shown.begin(), shown.end(), [&](Item a, Item b) { return counts.at(a) > counts.at(b); });
    ax[1]->set_yscale("log").grid(true, "both", true);
    Vec rank, true_count;
    for (std::size_t i = 0; i < shown.size(); ++i) {
        rank.push_back(static_cast<double>(i)), true_count.push_back(static_cast<double>(counts.at(shown[i])));
        ax[1]->vline(rank[i], static_cast<double>(ss.guaranteed(shown[i])), static_cast<double>(ss.estimate(shown[i])),
                     color("C0"), lw(2.2), alpha(0.55));
    }
    ax[1]->axhline(static_cast<double>(stream.size()) / k, color("C3"), ls(":"));
    ax[1]->plot(rank, true_count, ".", color("k"), ms(8));
    ax[1]->set_xlabel("monitored items, sorted by true count").set_ylabel("count (log scale)");
    ax[1]->set_title("The truth always lies inside the reported interval");
    ax[1]->legend({line_handle("Space-Saving interval [count − err, count]", color("C0"), lw(2.2), alpha(0.55)),
                   line_handle("true count", ".", color("k"), ms(8)),
                   line_handle(f("N/k = {} (k = {})", stream.size() / k, k), color("C3"), ls(":"))},
                  loc("upper right"));
    fig.save(OUT + "heavy_hitters.svg");
}

void fig_similarity() {
    Random rng(12);
    const MinHash minhash(128, 6);
    const auto two_sigma = [&](double j) { return 2 * std::sqrt(j * (1 - j) / minhash.k); };
    Vec exact, estimate;
    int in_band = 0;
    for (int i = 0; i < 250; ++i) {
        const double s = rng.random();
        const auto [a, b] = set_pair_with_jaccard(s, 80, rng);
        exact.push_back(jaccard(a, b));
        estimate.push_back(MinHash::estimate(minhash.signature(a), minhash.signature(b)));
        in_band += std::abs(estimate.back() - exact.back()) <= two_sigma(exact.back());
    }
    print("    minhash: {} of {} estimates within 2 standard errors", in_band, exact.size());
    Vec copies, strangers, cosines;
    for (int i = 0; i < 150; ++i) {
        const std::string doc = random_document(rng, 300);
        const Features words = features(doc);
        const u64 fingerprint = simhash(words);
        const auto edits = static_cast<int>(rng.randrange(1, 6));
        copies.push_back(hamming(fingerprint, simhash(features(mutate(doc, edits, rng)))));
        const Features other = features(random_document(rng, 300));
        strangers.push_back(hamming(fingerprint, simhash(other)));
        cosines.push_back(cosine(words, other));
    }
    const auto within = std::count_if(copies.begin(), copies.end(), [](double d) { return d <= 3; });
    print("    simhash near: max {:.0f}, share <= 3: {:.0%}; far: min {:.0f}, mean {:.1f}",
          *std::max_element(copies.begin(), copies.end()),
          static_cast<double>(within) / static_cast<double>(copies.size()),
          *std::min_element(strangers.begin(), strangers.end()), average(strangers));
    print("    simhash far: mean cosine {:.2f}, so the angle rule expects {:.1f} bits", average(cosines),
          64 * std::acos(average(cosines)) / std::numbers::pi);

    Figure fig(11, 4.6);
    const auto ax = fig.subplots(1, 2);
    const ArrD grid = linspace(0, 1, 101), band = grid.map(two_sigma);
    ax[0]->grid(true);
    ax[0]->fill_between(grid, grid - band, grid + band, color("C0"), alpha(0.18),
                        label("$\\pm 2 \\sqrt{J (1 - J) / k}$"));
    ax[0]->plot(grid, grid, "k-", lw(0.8), label("estimate = truth"));
    ax[0]->plot(exact, estimate, ".", color("C0"), ms(6), label("250 random pairs"));
    ax[0]->set_xlabel("exact Jaccard similarity").set_ylabel("MinHash estimate (k = 128)");
    ax[0]->set_title("MinHash: unbiased, error largest at J = 0.5").legend(loc("upper left"));

    const Vec edges = to_vec(arange(-0.5, 26, 1));
    ax[1]->grid(true, "y");
    ax[1]->hist(copies, edges, color("C0"), alpha(0.7), label("near-duplicates (1–5 of 300 words changed)"));
    ax[1]->hist(strangers, edges, color("C1"), alpha(0.7), label("unrelated documents (same vocabulary)"));
    ax[1]->axvline(3.5, color("k"), ls(":"), label("threshold: Hamming ≤ 3"));
    ax[1]->set_xlabel("Hamming distance between 64-bit SimHashes").set_ylabel("pairs");
    ax[1]->set_title("SimHash: near-duplicates differ in a few bits").legend(loc("upper right"));
    fig.save(OUT + "similarity.svg");
}

void fig_memory() {
    const std::map<std::string, std::pair<std::string, std::string>> style = {
        {"membership", {"Is x in the set? (membership)", "C0"}},
        {"count distinct", {"How many distinct items?", "C1"}},
        {"frequency", {"How often does x occur? (frequency)", "C2"}},
        {"top-k", {"Which items occur most? (top-k)", "C4"}},
        {"similarity", {"Which items are similar?", "C3"}}};
    Figure fig(10.5, 6.4);
    Axes& ax = fig.axes();
    ax.set_xscale("log").grid(true, "x");
    Vec at;
    std::vector<std::string> names;
    std::string question;
    double y = 0;
    for (const MemoryRow& row : memory_table(1e9)) {
        const auto& [heading, colour] = style.at(row.question);
        if (row.question != question) {  // a new group starts with its question
            question = row.question;
            y -= 0.25;
            ax.text(1.15e3, y, heading, color(colour), bold(), va("center"), fontsize(10.5));
            y -= 1;
        }
        ax.barh(Vec{y}, Vec{row.bytes}, 0.78, color(colour));
        ax.text(row.bytes, y, human(row.bytes), va("center"), offset(5, 0), fontsize(10));
        at.push_back(y), names.push_back(row.structure);
        y -= 1;
    }
    ax.set_yticks(at, names).set_xlim(1e3, 1e14).set_ylim(y + 0.3, 0.5).set_xlabel("bytes (log scale)");
    ax.set_title("Memory to answer each question about $10^9$ items: exact vs sketch");
    fig.save(OUT + "memory.svg");
}

int main() {
    fig_space(fig_bloom());
    fig_cms();
    fig_hll_error();
    fig_hll_bias();
    fig_lsh();
    fig_heavy();
    fig_similarity();
    fig_memory();
    print("done in {:.0f} s", now());
}
