/// Draws every figure in storage_engines/README.md from real runs of the code in this folder (nothing
/// is hand-typed): write/space amplification of leveled vs tiered compaction, read cost vs bloom bits
/// and data size, B+tree height and buffer-pool hit rates, bloom FPR vs the formula, row vs column
/// scans, Bitcask merge thresholds, durability vs fsync policy, and the measured RUM trade-off across
/// all engines. Also prints the numbers behind each picture. Deterministic; a few seconds.
///
///     ./run storage_engines/make_figures                 all figures
///     ./run storage_engines/make_figures recovery        only one (see FIGURES at the end)
#include <functional>
#include <numbers>

#include "common/args.hpp"
#include "common/check.hpp"
#include "common/plot.hpp"
#include "storage_engines/aries.hpp"
#include "storage_engines/bloom.hpp"
#include "storage_engines/btree.hpp"
#include "storage_engines/columnar.hpp"
#include "storage_engines/compare.hpp"
#include "storage_engines/log_kv.hpp"
#include "storage_engines/lsm.hpp"

using namespace storage_engines;
using namespace lab::plot;

const std::string GRAY = "#777777", GREEN = "#2ca02c", RED = "#d62728";

using KeyValues = std::vector<std::pair<std::string, std::string>>;

/// n writes of 40-byte values to random keys.
KeyValues growth_workload(int n, int key_space, i64 seed = 0) {
    Random rng(seed);
    KeyValues out;
    for (int i = 0; i < n; ++i)
        out.emplace_back(f("user{:07d}", rng.randrange(key_space)), ljust(f("v{}-", i), 40, 'x'));
    return out;
}
double ratio(i64 a, i64 b) { return static_cast<double>(a) / static_cast<double>(b); }
double megabytes(i64 bytes) { return ratio(bytes, 1'000'000); }

std::pair<Axes&, Axes&> two_panels(Figure& fig) {
    const std::vector<Axes*> panels = fig.subplots(1, 2);
    return {*panels[0], *panels[1]};
}

// ---------------------------------------------------------------- 1. write amplification
void fig_write_amp() {
    const std::vector<std::pair<std::string, LSMOptions>> configs = {
        {"leveled, fan-out 10", {.compaction = "leveled", .fanout = 10}},
        {"leveled, fan-out 4", {.compaction = "leveled", .fanout = 4}},
        {"tiered (STCS), T = 4", {.compaction = "tiered", .tier_size = 4}}};
    Figure fig(12, 4.6);
    const auto [left, right] = two_panels(fig);
    Dict<std::string, std::pair<double, double>> finals;
    const KeyValues writes = growth_workload(40000, 20000);
    for (const auto& [name, options] : configs) {
        SimDisk disk;
        LSMTree db(disk, options);
        std::map<std::string, std::string> model;
        Vec written, wa, sa;
        for (std::size_t i = 0; i < writes.size(); ++i) {
            db.put(writes[i].first, writes[i].second);
            model[writes[i].first] = writes[i].second;
            if ((i + 1) % 2000) continue;
            written.push_back(megabytes(db.stats.user_bytes));
            wa.push_back(db.stats.write_amp());
            sa.push_back(ratio(db.disk_bytes(), Workload::bytes(model)));
        }
        finals[name] = {wa.back(), sa.back()};
        left.plot(written, wa, "o-", ms(4), label(f("{} (end: {:.1f}x)", name, wa.back())));
        right.plot(written, sa, "o-", ms(4), label(f("{} (end: {:.2f}x)", name, sa.back())));
    }
    left.set_title("Write amplification\n(device bytes / user bytes, incl. WAL)").set_ylabel("write amplification (x)");
    right.set_title("Space amplification\n(SSTable bytes / live key+value bytes)")
        .set_ylabel("space amplification (x)");
    for (Axes* a : {&left, &right})
        a->set_xlabel("data written by the application (MB)").grid().legend(loc("upper left"));
    left.set_ylim(3, 18);
    right.set_ylim(1.15, 2.15);
    fig.save("storage_engines/images/write_amplification.svg");
    print("write amplification: {}", finals);
}

// ---------------------------------------------------------------- 2. read cost
/// Give every SSTable a new bloom filter (none for 0 bits).
void set_blooms(LSMTree& db, double bits) {
    for (Run& level : db.levels)
        for (SSTable& t : level) {
            t.bloom.reset();
            if (bits <= 0) continue;
            BloomFilter bloom = BloomFilter::for_capacity(t.count, bits);
            const Stream entries = t.items(db.disk);
            while (const std::optional<Entry> e = entries()) bloom.add(e->key);
            t.bloom = bloom;
        }
}
/// Data blocks read per get of an absent key that lies inside the key range.
double absent_io(LSMTree& db, int n) {
    const i64 before = db.stats.blocks_read;
    for (int i = 0; i < n; ++i) db.get(f("user{:07d}a", 100'000 + i * 37));
    return ratio(db.stats.blocks_read - before, n);
}

void fig_read_cost() {
    Figure fig(12, 4.6);
    const auto [left, right] = two_panels(fig);
    const std::vector<int> bits = {0, 1, 2, 4, 6, 8, 10, 12, 16};
    Dict<std::string, std::map<int, double>> out;
    for (const std::string policy : {"leveled", "tiered"}) {
        SimDisk disk;
        LSMTree db(disk, {.compaction = policy});
        for (const auto& [key, value] : growth_workload(30000, 200'000, 1)) db.put(key, value);
        Vec reads;
        for (const int b : bits) {
            set_blooms(db, b);
            reads.push_back(out[policy][b] = absent_io(db, 2000));
        }
        left.plot(
            bits, reads, "o-",
            label(f("{}: {:.2f} reads with no filter, {:.3f} at 10 bits", policy, out[policy][0], out[policy][10])));
    }
    left.set_yscale("log")
        .set_title("Get of an absent key:\ndata-block reads vs bloom bits per key")
        .set_xlabel("bloom filter bits per key");
    left.set_ylabel("disk reads per get (log)")
        .set_ylim(0.002, 60)
        .set_xticks({0, 2, 4, 6, 8, 10, 12, 14, 16})
        .grid()
        .legend(loc("upper right"));

    struct Line {
        std::string policy, color;
        double bits;
    };
    double worst = 0;  // with filters
    for (const auto& [policy, line_color, bloom_bits] :
         {Line{"leveled", "C0", 0}, Line{"tiered", "C1", 0}, Line{"leveled", "C0", 10}, Line{"tiered", "C1", 10}}) {
        SimDisk disk;
        LSMTree db(disk, {.bloom_bits = bloom_bits, .compaction = policy});
        Vec written, reads;
        const KeyValues writes = growth_workload(20000, 200'000, 1);
        for (std::size_t i = 0; i < writes.size(); ++i) {
            db.put(writes[i].first, writes[i].second);
            if ((i + 1) % 2000) continue;
            written.push_back(megabytes(db.stats.user_bytes));
            reads.push_back(absent_io(db, 500));
            if (bloom_bits > 0) worst = std::max(worst, reads.back());
        }
        right.plot(written, reads, policy == "leveled" ? "o" : "s", ls(bloom_bits > 0 ? "-" : "--"), ms(5),
                   color(line_color), label(policy + (bloom_bits > 0 ? ", 10 bits/key" : ", no filter")));
    }
    right.set_title("Absent-key get cost as the tree grows\n(sawtooth = L0 files / runs)")
        .set_xlabel("data written (MB)")
        .set_ylabel("disk reads per get");
    right.text(0.56, 0.35, f("with filters: at most {:.2f} reads per get", worst), ha("center"), color(GRAY),
               fontsize(9.5));
    right.set_ylim(-0.4, 12.5).grid().legend(loc("upper right"), ncol(2));
    fig.save("storage_engines/images/read_cost.svg");
    print("read cost (absent-key I/O by bloom bits): {}", out);
}

// ---------------------------------------------------------------- 3. B+tree
using Tree = BPlusTree<i64, i64>;

/// Page reads per get when a copy of `base` gets a buffer pool that has been warmed up.
double pool_reads(const Tree& base, const std::vector<i64>& keys, int cache_pages, bool pin) {
    Tree t = base;
    t.opt.cache_pages = cache_pages, t.opt.pin_internal = pin;
    Random probe(2);
    for (const i64 k : probe.sample(keys, 3000)) t.get(k);
    t.page_reads = 0;
    for (const i64 k : probe.sample(keys, 5000)) t.get(k);
    return ratio(t.page_reads, 5000);
}

void fig_btree() {
    Figure fig(12, 4.8);
    const auto [left, right] = two_panels(fig);
    // Random inserts leave leaves AND internal pages about ln 2 full, so the real fan-out is 0.69 * order.
    const double fill = 0.69;
    const auto formula = [&](double n, int order) {
        return height_formula(n, fill * order, static_cast<int>(fill * (order - 1)));
    };
    const std::vector<int> orders = {16, 64, 256, 1024};
    for (std::size_t i = 0; i < orders.size(); ++i) {
        Vec n, height;
        for (double e = 2; e <= 12; e += 0.005)
            n.push_back(std::pow(10, e)), height.push_back(formula(n.back(), orders[i]));
        left.plot(n, height, color(f("C{}", i)),
                  label(f("formula, order {} (real fan-out {:.0f})", orders[i], fill * orders[i])));
    }
    std::map<int, std::vector<std::pair<int, int>>> measured;
    for (const auto& [order, look] : std::vector<std::pair<int, std::string>>{{16, "o"}, {64, "s"}}) {
        Random rng(order);
        Tree t({.order = order});
        Vec n, height;
        int i = 0;
        for (const i64 k : rng.sample_indices(1'000'000'000, 300'000)) {
            t.put(k, k);
            if (++i != 300 && i != 3000 && i != 30'000 && i != 300'000) continue;
            measured[order].emplace_back(i, t.height());
            n.push_back(i), height.push_back(t.height());
        }
        const std::string line_color = order == 16 ? "C0" : "C1";
        left.plot(n, height, look, ls("none"), ms(9), mfc("white"), mec(line_color), mew(2), color(line_color),
                  zorder(3), label(f("measured, btree.hpp order {}", order)));
    }
    left.axvline(1e9, color(GRAY), ls(":"));
    left.text(1.4e9, 1.3, "1 billion keys", color(GRAY), fontsize(9.5));
    left.set_xscale("log")
        .set_title("B+tree height vs number of keys\n(pages 69% full)")
        .set_xlabel("keys (log)")
        .set_ylabel("height (page reads per uncached lookup)");
    left.set_ylim(0.8, 15.5).grid().legend(loc("upper left"));

    Random rng(1);
    const std::vector<i64> keys = rng.sample_indices(1'000'000'000, 100'000);
    Tree base({.order = 64});
    for (const i64 k : keys) base.put(k, k);
    const TreeStats s = base.stats();
    std::map<double, double> reads, pinned;
    for (const double share : {0.0, 0.005, 0.01, 0.02, 0.03, 0.05, 0.1, 0.2, 0.4, 0.7, 1.0}) {
        const double pages = share * static_cast<double>(s.pages);
        reads[share] = pool_reads(base, keys, static_cast<int>(pages), false);
        if (pages >= static_cast<double>(s.internal))
            pinned[100 * share] =
                pool_reads(base, keys, static_cast<int>(pages - static_cast<double>(s.internal)), true);
    }
    Vec x, y, xp, yp;
    for (const auto& [share, r] : reads) x.push_back(100 * share), y.push_back(r);
    for (const auto& [percent, r] : pinned) xp.push_back(percent), yp.push_back(r);
    const double internal = ratio(s.internal, s.pages);
    right.plot(x, y, "o-", label("plain LRU buffer pool, uniform gets"));
    right.plot(xp, yp, "s-", label("internal pages pinned + LRU for leaves"));
    right.axvline(100 * internal, color(GRAY), ls(":"),
                  label(f("internal pages = {:.1f}% of the tree", 100 * internal)));
    right.set_title(f("Page reads per get vs buffer pool\n(100k keys, height {})", s.height))
        .set_xlabel("buffer pool size (% of all pages)");
    right.set_ylabel("disk page reads per get").set_ylim(0, 3.2).grid().legend(loc("upper right"));
    fig.save("storage_engines/images/btree_height.svg");
    print("btree (measured heights, reads by pool fraction, internal fraction): {}",
          std::tuple(measured, reads, pinned, internal));
}

// ---------------------------------------------------------------- 4. bloom FPR
void fig_bloom() {
    Figure fig(12, 4.6);
    const auto [left, right] = two_panels(fig);
    std::map<int, double> measured;
    Vec bits, points, formula, rule;
    for (const int b : {1, 2, 3, 4, 5, 6, 8, 10, 12, 14, 16}) {
        const FprTest t = measure_fpr(b, 5000, 100'000, b);
        measured[b] = t.measured;
        bits.push_back(b), points.push_back(t.measured);
        formula.push_back(t.formula), rule.push_back(std::pow(0.6185, b));
    }
    left.plot(bits, formula, "-", lw(2), label("formula $(1 - e^{-kn/m})^k$ with $k$ = round($m/n$ ln 2)"));
    left.plot(bits, rule, ":", lw(2), color("black"), label("$0.6185^{m/n}$ (best $k$, not rounded)"));
    left.plot(bits, points, "o", ls("none"), ms(7), color("C1"),
              label("measured, bloom.hpp (5,000 keys, 100k probes)"));
    left.set_yscale("log")
        .set_title("Bloom filter false-positive rate vs memory")
        .set_xlabel("bits per key ($m/n$)")
        .set_ylabel("false-positive rate (log)");
    left.set_ylim(5e-5, 1.3).set_xticks({2, 4, 6, 8, 10, 12, 14, 16}).grid().legend(loc("lower left"));

    Vec ks, at_k, formula_k;
    for (int k = 1; k <= 15; ++k) {
        ks.push_back(k);
        at_k.push_back(measure_fpr(10, 5000, 40'000, 50 + k, k).measured);
        formula_k.push_back(expected_fpr(5000, 50000, k));
    }
    right.plot(ks, formula_k, "-", lw(2), label("formula"));
    right.plot(ks, at_k, "o", ls("none"), ms(7), color("C1"), label("measured"));
    right.axvline(10 * std::numbers::ln2, color(GRAY), ls(":"), label("best $k$ = 10 ln 2 = 6.9"));
    right.set_title("At 10 bits per key: FPR vs number of hash functions $k$")
        .set_xlabel("$k$")
        .set_ylabel("false-positive rate");
    right.set_ylim(0, 0.105).grid().legend(loc("upper right"));
    fig.save("storage_engines/images/bloom_fpr.svg");
    print("bloom measured FPR: {}", measured);
}

// ---------------------------------------------------------------- 5. row vs column
void fig_columnar() {
    const std::vector<Event> rows = make_events(200'000);
    const ColumnStore encoded(rows);
    const std::vector<i64> bytes = {RowStore(rows).sum_where_country("IN").bytes,
                                    ColumnStore(rows, false).sum_where_country("IN").bytes,
                                    encoded.sum_where_country("IN").bytes};
    Figure fig(12, 4.6);
    const auto [left, right] = two_panels(fig);
    Vec mb;
    for (const i64 b : bytes) mb.push_back(megabytes(b));
    left.bar({"row store", "column store\n(raw)", "column store\n(encoded)"}, mb, 0.75,
             colors({"#cc4444", "#ee99aa", "#44aa44"}));
    for (std::size_t i = 0; i < mb.size(); ++i)
        left.text(static_cast<double>(i), mb[i], f("{:.2f} MB", mb[i]), ha("center"), offset(0, 5),
                  bbox("white", "none", 0.1));
    left.set_title("SELECT SUM(amount) WHERE country = 'IN'\n200k rows: bytes that must be read")
        .set_ylabel("MB scanned")
        .set_ylim(0, 10.8);

    Vec raw_at, encoded_at, raw, enc, x;
    for (const auto& [column, size] : encoded.sizes) {
        const double at = static_cast<double>(x.size());
        x.push_back(at), raw_at.push_back(at - 0.2), encoded_at.push_back(at + 0.2);
        raw.push_back(ratio(encoded.raw_sizes.at(column), 1000)), enc.push_back(ratio(size, 1000));
    }
    right.bar(raw_at, raw, 0.4, label("raw (fixed width)")).bar(encoded_at, enc, 0.4, label("encoded"));
    for (std::size_t i = 0; i < x.size(); ++i)
        right.text(encoded_at[i], enc[i], f("{:.0f}x", raw[i] / enc[i]), ha("center"), offset(0, 4), fontsize(9.5));
    i64 raw_total = 0;
    for (const auto& [column, size] : encoded.raw_sizes) raw_total += size;
    right.set_xticks(x, encoded.sizes.keys()).set_yscale("log").set_ylim(30, 9000).set_ylabel("KB (log)");
    right.set_title(f("Column sizes: {:.1f} MB raw, {:.2f} MB encoded\n(above the bars: how many times smaller)",
                      megabytes(raw_total), megabytes(encoded.total_bytes())));
    right.legend(loc("upper right"));
    for (Axes* a : {&left, &right}) a->grid(true, "y");
    fig.save("storage_engines/images/row_vs_column.svg");
    print("row/column bytes: {}", std::tuple(bytes[0], bytes[1], bytes[2]));
}

// ---------------------------------------------------------------- 6. RUM
void fig_rum() {
    const std::vector<Costs> all = run_all(20000);
    struct Look {
        std::string color;
        double dx, dy;  // where the label goes, in points from the marker
        std::string ha;
    };
    const std::vector<Look> looks = {{"#888888", -12, 27, "left"}, {"#22aa77", 13, 0, "left"},
                                     {"#77bb22", 13, 0, "left"},   {"#2277aa", -8, 14, "right"},
                                     {"#aa2277", 0, 20, "center"}, {"#cc9922", 0, -20, "center"}};
    Figure fig(12.5, 4.8);
    const auto [left, right] = two_panels(fig);
    Vec x, get, miss, scan;
    std::vector<std::string> names;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const Costs& c = all[i];
        const Look& l = looks[i];
        left.scatter({c.write_amp}, {c.space_amp}, ms(std::sqrt(40 + 12 * c.scan_io)), color(l.color), alpha(0.85));
        left.text(c.write_amp, c.space_amp, f("{}\n{:.1f} reads per scan", c.engine, c.scan_io), offset(l.dx, l.dy),
                  ha(l.ha), va("center"), fontsize(9));
        x.push_back(static_cast<double>(i));
        get.push_back(c.get_io), miss.push_back(c.miss_io), scan.push_back(c.scan_io);
        std::string name = c.engine;
        names.push_back(name.replace(name.find(' '), 1, "\n"));
    }
    left.set_xscale("log").set_xlim(1.5, 1000).set_ylim(1.2, 2.85).grid();
    left.set_title("Update cost vs space cost\n(marker area grows with range-scan cost)")
        .set_xlabel("write amplification (log)")
        .set_ylabel("space amplification");
    const auto shifted = [&](double by) {
        Vec v = x;
        for (double& a : v) a += by;
        return v;
    };
    right.bar(shifted(-0.27), get, 0.27, label("point get (present key)"));
    right.bar(x, miss, 0.27, label("point get (absent key)"));
    right.bar(shifted(0.27), scan, 0.27, label("20-key range scan"));
    right.text(0, 0.0235, "0", ha("center"), va("bottom"), fontsize(9.5));  // a log axis cannot show Bitcask's zero
    right.set_xticks(x, names).set_yscale("log").set_ylim(0.02, 300).grid(true, "y").legend(loc("upper right"));
    right.set_title("Read cost: disk reads per operation").set_ylabel("reads (log)");
    fig.save("storage_engines/images/rum.svg");

    std::vector<std::string> lines;
    for (const Costs& c : all) {
        const auto r = [](double v) { return round_to(v, 2); };
        std::string line =
            f("{!r}: {{'write_amp': {}, 'get_io': {}, 'miss_io': {}, 'scan_io': {}, 'space_amp': {}, "
              "'ram_bytes_per_key': {:g}, 'files': {}",
              c.engine, r(c.write_amp), r(c.get_io), r(c.miss_io), r(c.scan_io), r(c.space_amp), r(c.ram_bytes_per_key),
              c.files);
        for (const auto& [name, value] : c.details) line += f(", {!r}: {:g}", name, r(value));
        lines.push_back(line + "}");
    }
    print("RUM: {{{}}}", join(lines, ", "));
}

// ---------------------------------------------------------------- 7. Bitcask merge
void fig_bitcask() {
    Random rng(4);
    KeyValues writes;
    for (int i = 0; i < 40000; ++i) {
        const std::string key = f("k{:05d}", rng.randrange(5000));
        writes.emplace_back(key, f("v{}-", i) + repeat("x", 40));
    }
    Figure fig(12, 4.6);
    const auto [left, right] = two_panels(fig);
    i64 merges_at_50 = 0;
    {
        SimDisk disk;
        LogKV db(disk, {.max_file_bytes = 32 * 1024, .sync = false, .merge_ratio = 0.5});
        Vec x, total, live;
        for (std::size_t i = 0; i < writes.size(); ++i) {
            db.put(writes[i].first, writes[i].second);
            if ((i + 1) % 250) continue;
            x.push_back(static_cast<double>(i + 1) / 1000);
            total.push_back(megabytes(db.disk_bytes())), live.push_back(megabytes(db.live_bytes()));
        }
        merges_at_50 = db.merges;
        left.plot(x, total, label(f("bytes on disk ({} merges)", db.merges)));
        left.plot(x, live, label("live bytes (what a perfect store would hold)"));
    }
    left.set_title("Bitcask: garbage accumulates until a merge\n(threshold 50% dead)")
        .set_xlabel("writes (thousands)")
        .set_ylabel("MB")
        .set_ylim(0, 0.88);
    left.grid().legend(loc("upper left"));

    // threshold -> (average space amplification, write amplification)
    std::map<double, std::pair<double, double>> costs;
    Vec space, write;
    for (const double threshold : {0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9}) {
        SimDisk disk;
        LogKV db(disk, {.max_file_bytes = 32 * 1024, .sync = false, .merge_ratio = threshold});
        Vec samples;
        for (std::size_t i = 0; i < writes.size(); ++i) {
            db.put(writes[i].first, writes[i].second);
            // Skip the first 5,000 writes, when little is dead yet.
            if ((i + 1) % 500 == 0 && i >= 5000) samples.push_back(ratio(db.disk_bytes(), db.live_bytes()));
        }
        space.push_back(average(samples)), write.push_back(ratio(disk.counters.bytes_written, db.user_bytes));
        costs[threshold] = {space.back(), write.back()};
        const bool merged = db.merges > 0;
        right.text(space.back(), write.back(),
                   f("{:.0f}%", 100 * threshold) + (merged ? "" : ": no merge ran,\nthe log only grows"),
                   merged ? offset(6, 5) : offset(0, 10), ha(merged ? "left" : "right"), fontsize(9.5));
    }
    right.plot(space, write, "o-");
    right.set_title("The merge threshold trades space for writes\n(label: share of dead bytes that starts a merge)")
        .set_xlabel("average space amplification (disk / live)");
    right.set_ylabel("write amplification (incl. headers, hint files)").set_xlim(0.9, 5).set_ylim(1, 8.6).grid();
    fig.save("storage_engines/images/bitcask_merge.svg");
    print("bitcask merges at 50%, threshold -> (space amp, write amp): {}", std::pair(merges_at_50, costs));
}

// ---------------------------------------------------------------- 8. durability
/// Run writes on an LSM-tree, cut the power at a random disk op, count acked writes that vanished.
int lost_since_ack(Random& rng, i64 seed, LSMOptions options) {
    options.memtable_bytes = 2048, options.block_size = 256;
    SimDisk disk;
    std::map<std::string, std::string> acked;
    {
        LSMTree db(disk, options);
        disk.arm_crash(rng.randrange(50, 600), rng);
        Random keys(seed);
        try {
            for (int i = 0; i < 400; ++i) {
                const std::string key = f("k{:04d}", keys.randrange(300));
                db.put(key, f("v{}", i));
                acked[key] = f("v{}", i);
            }
        } catch (const Crash&) {
        }
    }
    disk.crash(rng);
    LSMTree db(disk, {.memtable_bytes = 2048, .block_size = 256});
    int lost = 0;
    for (const auto& [key, value] : acked) lost += db.get(key) != value;
    return lost;
}

void fig_durability() {
    struct Policy {
        std::string name, tick;
        LSMOptions options;
    };
    const std::vector<Policy> policies = {{"fsync every write", "every\nwrite", {.sync = "always"}},
                                          {"periodic fsync every 4 writes", "every 4\nwrites", {.sync = "every:4"}},
                                          {"periodic fsync every 16 writes", "every 16\nwrites", {.sync = "every:16"}},
                                          {"periodic fsync every 64 writes", "every 64\nwrites", {.sync = "every:64"}},
                                          {"WAL, never fsync", "never", {.sync = "never"}},
                                          {"no WAL", "no WAL\nat all", {.use_wal = false}}};
    Dict<std::string, std::pair<double, double>> results;
    std::vector<std::string> ticks;
    Vec lost, fsyncs;
    for (std::size_t i = 0; i < policies.size(); ++i) {
        const auto& [name, tick, options] = policies[i];
        Random rng(77);
        i64 total = 0;
        for (int t = 0; t < 40; ++t) total += lost_since_ack(rng, 3000 + t, options);
        SimDisk disk;
        LSMTree db(disk, options);
        for (const auto& [key, value] : growth_workload(2000, 500, static_cast<i64>(i))) db.put(key, value);
        ticks.push_back(tick);
        lost.push_back(ratio(total, 40));
        fsyncs.push_back(ratio(disk.counters.fsyncs, 2000) * 1000);
        results[name] = {lost.back(), fsyncs.back()};
    }
    Figure fig(12, 4.6);
    const auto [left, right] = two_panels(fig);
    left.bar(ticks, lost, 0.8, colors({"#44aa44", "#88bb44", "#bbbb44", "#ddbb44", "#dd6644", "#cc3333"}))
        .set_ylim(0, 78);
    left.set_title("Writes acknowledged, then lost\nper power cut (average of 40)")
        .set_ylabel("acked writes lost per crash");
    right.bar(ticks, fsyncs, 0.8, color("#5577aa")).set_yscale("log").set_ylim(50, 2000);
    right.set_title("The price:\nfsyncs per 1,000 writes").set_ylabel("fsyncs (log)");
    for (std::size_t i = 0; i < lost.size(); ++i) {
        left.text(static_cast<double>(i), lost[i], f("{:.1f}", lost[i]), ha("center"), offset(0, 4));
        right.text(static_cast<double>(i), fsyncs[i], f("{:,.0f}", fsyncs[i]), ha("center"), offset(0, 4));
    }
    for (Axes* a : {&left, &right}) a->set_xlabel("when the WAL is fsynced").grid(true, "y");
    fig.save("storage_engines/images/durability.svg");
    print("durability (lost per crash, fsyncs per 1k writes): {}", results);
}

// ---------------------------------------------------------------- 9. ARIES recovery
void fig_recovery() {
    const std::vector<std::pair<std::string, Knobs>> variants = {
        {"ARIES (all ingredients)", {}},
        {"no undo (redo-only)", {.undo = false}},
        {"no redo (undo-only)", {.redo = false}},
        {"redo ignores pageLSN", {.page_lsn_check = false}},
        {"undo without CLRs", {.clrs = false}},
        {"no WAL rule", {.wal_rule = false}},
        {"redo from checkpoint", {.redo_from_checkpoint = true}}};
    const int trials = 200;
    Dict<std::string, double> wrong;
    for (const auto& [name, knobs] : variants) {
        i64 n = 0;
        for (int seed = 0; seed < trials; ++seed) n += crash_test(seed, {.knobs = knobs}).wrong;
        wrong[name] = 100.0 * static_cast<double>(n) / trials;
    }

    struct Row {
        double interval;                              // log records between two checkpoints
        double analysis, redo, longest_log, written;  // records scanned by recovery, held at most, written in total
    };
    std::vector<Row> rows;
    const int runs = 60;
    for (const double p : {0.0, 0.002, 0.005, 0.01, 0.02, 0.05, 0.1}) {
        CrashStats total;
        double longest = 0;
        for (int seed = 0; seed < runs; ++seed) {
            const CrashStats s = crash_test(
                seed, {.rounds = 1, .steps = 1500, .recovery_crash_p = 0, .ckpt_p = p, .crash_within = 1'000'000'000});
            total += s;
            longest += static_cast<double>(s.max_log) / runs;
        }
        const double written = ratio(total.log_span, total.crashes);
        rows.push_back({written / std::max(1.0, ratio(total.checkpoints, runs)),
                        ratio(total.analysis_span, total.crashes), ratio(total.redo_span, total.crashes), longest,
                        written});
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.interval < b.interval; });

    Figure fig(12.5, 4.8);
    const auto [left, right] = two_panels(fig);
    Vec y, rates;
    for (const auto& [name, rate] : wrong)
        y.push_back(static_cast<double>(variants.size() - 1 - y.size())), rates.push_back(rate);
    std::vector<std::string> bar_colors(variants.size(), RED);
    bar_colors[0] = GREEN;
    left.barh(y, rates, 0.8, colors(bar_colors)).set_yticks(y, wrong.keys()).set_xlim(0, 115);
    for (std::size_t i = 0; i < y.size(); ++i)
        left.text(rates[i], y[i], f("{:g}%", rates[i]), offset(5, 0), va("center"));
    left.set_xlabel(f("% of {} crash trials that end with a wrong database", trials));
    left.set_title("Remove one ingredient: recovery breaks\n(3 power cuts per trial, recovery itself cut at random)");

    Vec interval, analysis, redo, longest_log;
    for (const Row& r : rows) {
        interval.push_back(r.interval), longest_log.push_back(r.longest_log);
        analysis.push_back(r.analysis), redo.push_back(r.redo);
    }
    right.plot(interval, longest_log, "^-", color("#7f7f7f"), ms(7), label("longest durable log (cut at checkpoints)"));
    right.plot(interval, analysis, "o-", ms(8), label("records scanned by analysis"));
    right.plot(interval, redo, "s--", ms(5), label("records scanned by redo (from min recLSN)"));
    right.axhline(rows.back().written, color("black"), lw(1), ls(":"),
                  label(f("records written before the crash (~{:.0f})", rows.back().written)));
    right.set_xscale("log")
        .set_xlabel("log records between fuzzy checkpoints (log)")
        .set_ylabel("log records")
        .yformat([](double records) { return f("{:,.0f}", records); })
        .set_ylim(0, 1350)
        .grid()
        .legend(loc("upper left"));
    right.set_title("Checkpoints bound recovery work and log size\n(1,500 actions, then a power cut)");
    fig.save("storage_engines/images/recovery.svg");

    std::vector<std::string> shown;
    for (const Row& r : rows)
        shown.push_back(
            f("({:.1f}, {:.1f}, {:.1f}, {:.1f}, {:.1f})", r.interval, r.analysis, r.redo, r.longest_log, r.written));
    print("recovery (wrong % per variant; checkpoint interval rows): ({}, [{}])", wrong, join(shown, ", "));
}

const Dict<std::string, std::function<void()>> FIGURES = {
    {"write_amp", fig_write_amp}, {"read_cost", fig_read_cost},   {"btree", fig_btree},
    {"bloom", fig_bloom},         {"columnar", fig_columnar},     {"rum", fig_rum},
    {"bitcask", fig_bitcask},     {"durability", fig_durability}, {"recovery", fig_recovery}};

int main(int argc, char** argv) {
    Args args(argc, argv, "Draw the figures of storage_engines/README.md.");
    std::vector<std::string> wanted =
        args.positional("figure ...", "any of " + join(FIGURES.keys(), ", ") + " (default: all)");
    args.done();
    if (wanted.empty()) wanted = FIGURES.keys();
    const double start = now();
    for (const std::string& name : wanted) {
        if (!FIGURES.contains(name)) {
            eprint("unknown figure {}; choose from {}", name, join(FIGURES.keys(), ", "));
            return 2;
        }
        FIGURES.at(name)();
    }
    print("done in {:.0f} s", now() - start);
}
