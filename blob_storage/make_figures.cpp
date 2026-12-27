/// Draw every figure of blob_storage/README.md from this folder's own code (no hand-entered
/// results): durability from the Markov chain in durability.hpp, repair costs and loss-pattern counts
/// from the real codes in reed_solomon.hpp, dedup and chunk sizes from chunking.hpp, and the tier
/// costs from the price table in object_store.hpp.
///
/// Writes blob_storage/images/*.svg.
///
///     ./run blob_storage/make_figures
#include <functional>
#include <numeric>
#include <set>

#include "blob_storage/durability.hpp"
#include "blob_storage/object_store.hpp"
#include "common/check.hpp"
#include "common/plot.hpp"

using namespace blob_storage;
using namespace lab::plot;

namespace {

const double AFR = 0.02;
const std::string IMAGES = "blob_storage/images/";

std::vector<Scheme> all_schemes() {
    return {replication(2),          replication(3),          replication(4),
            mds("RS(4,2)", 6, 4),    mds("RS(6,3)", 9, 6),    mds("RS(10,4)", 14, 10),
            mds("RS(12,4)", 16, 12), mds("RS(17,3)", 20, 17), lrc_scheme(12, 2, 2)};
}
std::string family(const Scheme& s) {
    return s.name.starts_with("RS") ? "RS" : s.name.starts_with("LRC") ? "LRC" : "replication";
}
std::string family_color(const Scheme& s) {
    return family(s) == "RS" ? "tab:blue" : family(s) == "LRC" ? "tab:green" : "tab:red";
}

double nines_at(const Scheme& s, double mttr_h) { return nines(annual_loss(mttdl(s, AFR, mttr_h))); }

void overhead_vs_durability(const std::vector<Scheme>& schemes) {
    const double mttr = 6.0;
    Figure fig(10, 5.5);
    Axes& ax = fig.axes();
    std::set<std::string> seen;
    for (const Scheme& s : schemes) {
        const double y = nines_at(s, mttr);
        ax.scatter({s.overhead()}, {y}, ms(10), color(family_color(s)), zorder(3),
                   label(seen.insert(family(s)).second ? family(s) : ""));
        // Names go to the right of their point, except where a neighbour or the 11-nines line is there.
        const std::string text = f("{}\n{:.1f} nines", s.name, y);
        if (s.name == "3x replication")
            ax.text(s.overhead(), y, text, fontsize(9), offset(0, -9), ha("center"), va("top"));
        else if (s.name == "RS(12,4)" || s.name == "LRC(12,2,2)")
            ax.text(s.overhead(), y, text, fontsize(9), offset(-10, 0), ha("right"), va("center"));
        else ax.text(s.overhead(), y, text, fontsize(9), offset(10, 0), ha("left"), va("center"));
    }
    ax.axhline(11, color("gray"), ls("--"), lw(1));
    ax.text(3.6, 11.2, "11 nines", color("#555555"), fontsize(9.5));
    ax.set_xlabel("storage overhead (bytes stored per byte of data)");
    ax.set_ylabel("durability (nines per stripe-year)");
    ax.set_title(
        f("Overhead vs durability: Markov model, disk AFR {:.0%}, MTTR {:.0f} h for every scheme, independent failures",
          AFR, mttr),
        fontsize(12));
    ax.set_xlim(1.0, 4.4);
    ax.set_ylim(5, 18);
    ax.grid();
    ax.legend(loc("lower right"));
    fig.save(IMAGES + "overhead_vs_durability.svg");
}

void repair_traffic(const std::vector<Scheme>& schemes) {
    std::vector<std::string> names, bar_colors;
    Vec reads, hours, at;
    for (const Scheme& s : schemes) {
        at.push_back(static_cast<double>(names.size()));
        names.push_back(s.name);
        bar_colors.push_back(family_color(s));
        reads.push_back(s.repair_reads);
        hours.push_back(mttr_hours(20.0, s, 50.0, 100, 0.0));
    }
    Figure fig(12, 4.8);
    const auto ax = fig.subplots(1, 2);
    const auto panel = [&](Axes& a, const Vec& values, double limit, const std::string& xlabel,
                           const std::string& title, const std::function<std::string(double)>& write) {
        a.barh(at, values, 0.72, colors(bar_colors));
        for (std::size_t i = 0; i < values.size(); ++i)
            a.text(values[i], at[i], write(values[i]), offset(5, 0), va("center"), fontsize(9));
        a.set_yticks(at, names);
        a.invert_y();
        a.set_xlim(0, limit);
        a.set_xlabel(xlabel);
        a.set_title(title);
        a.grid(true, "x");
    };
    panel(*ax[0], reads, 20, "TB read over the network to rebuild 1 TB of lost shards",
          "Repair traffic per failure (mean over shard positions)",
          [](double v) { return v == std::floor(v) ? f("{:.0f} TB", v) : f("{:.2f} TB", v); });
    panel(*ax[1], hours, 22, "hours to rebuild a dead 20 TB disk (100 helpers x 50 MB/s)",
          "Rebuild time when the read side is the bottleneck", [](double v) { return f("{:.1f} h", v); });
    fig.save(IMAGES + "repair_traffic.svg");
}

void lrc_vs_rs() {
    const ReedSolomon rs(12, 4);
    const LRC lrc(12, 2, 2);
    Figure fig(12, 4.6);
    const auto ax = fig.subplots(1, 2);
    const double w = 0.38;
    // Two bars side by side per group, each with its value on top.
    const auto grouped = [&](Axes& a, const Vec& rs_values, const Vec& lrc_values,
                             const std::vector<std::string>& groups, int decimals) {
        for (const int side : {0, 1}) {
            const Vec& values = side ? lrc_values : rs_values;
            Vec at;
            for (std::size_t i = 0; i < values.size(); ++i) at.push_back(static_cast<double>(i) + (side - 0.5) * w);
            a.bar(at, values, w, color(side ? "tab:orange" : "tab:blue"), label(side ? lrc.name : rs.name));
            for (std::size_t i = 0; i < values.size(); ++i)
                a.text(at[i], values[i], f("{:.{}f}", values[i], decimals), offset(0, 3), ha("center"), va("bottom"),
                       fontsize(9));
        }
        Vec ticks(groups.size());
        std::iota(ticks.begin(), ticks.end(), 0);
        a.set_xticks(ticks, groups);
        a.grid(true, "y");
        a.legend(loc("upper center"), ncol(2));
    };

    const auto recoverable = [](const LinearCode& code) {  // percent of the loss patterns, for 1 to 5 losses
        Vec percent;
        for (int losses = 1; losses <= 5; ++losses)
            percent.push_back(losses <= code.m ? 100 * recoverable_fraction(code, losses).fraction() : 0.0);
        return percent;
    };
    grouped(*ax[0], recoverable(rs), recoverable(lrc), {"1", "2", "3", "4", "5"}, 1);
    ax[0]->set_xlabel("shards lost at the same time (of 16)");
    ax[0]->set_ylabel("loss patterns that are recoverable (%)");
    ax[0]->set_ylim(0, 125);
    ax[0]->set_yticks({0, 20, 40, 60, 80, 100});
    ax[0]->set_title("Both store 1.33x: RS(12,4) is MDS, LRC(12,2,2) is not");

    const auto reads = [](const LinearCode& code) {  // for a lost data shard, local parity and global parity
        Vec shards;
        for (const int lost : {0, 12, 14}) shards.push_back(code.repair_reads(lost));
        return shards;
    };
    grouped(*ax[1], reads(rs), reads(lrc), {"lost data shard", "lost local parity", "lost global parity"}, 0);
    ax[1]->set_ylabel("shards read to rebuild one lost shard");
    ax[1]->set_ylim(0, 15);
    ax[1]->set_title("Single-failure repair cost (the common case)");
    fig.save(IMAGES + "lrc_vs_rs.svg");
}

void durability_vs_mttr() {
    const Vec hours = logspace(0, std::log10(24.0 * 14), 30).vec();
    Figure fig(10, 5.2);
    Axes& ax = fig.axes();
    const std::vector<std::pair<Scheme, std::string>> lines = {{replication(2), "tab:pink"},
                                                               {replication(3), "tab:red"},
                                                               {mds("RS(6,3)", 9, 6), "tab:cyan"},
                                                               {mds("RS(10,4)", 14, 10), "tab:blue"},
                                                               {lrc_scheme(12, 2, 2), "tab:green"}};
    for (const auto& [s, line_color] : lines) {
        Vec y;
        for (const double h : hours) y.push_back(nines_at(s, h));
        ax.plot(hours, y, color(line_color), lw(2), label(f("{} (tolerates {})", s.name, s.tolerated())));
    }
    ax.axhline(11, color("gray"), ls("--"), lw(1));
    ax.text(1.05, 11.15, "11 nines", color("#555555"), fontsize(9.5));
    ax.set_xscale("log");
    ax.set_xlim(0.9, 370);
    ax.set_xticks({1, 6, 24, 72, 168, 336}, {"1 h", "6 h", "1 day", "3 days", "1 week", "2 weeks"});
    ax.set_xlabel("mean time to repair one lost shard");
    ax.set_ylabel("durability (nines per stripe-year)");
    ax.set_title(f("Durability vs repair time (AFR {:.0%}): slope = number of tolerated failures", AFR));
    ax.grid();
    ax.legend(loc("upper right"));
    fig.save(IMAGES + "durability_vs_mttr.svg");
}

void correlated_failures() {
    Vec failed;
    for (int x = 3; x <= 30; ++x) failed.push_back(x);
    const auto loss = [&](double stripes, const std::string& placement) {
        Vec p;
        for (const double x : failed)
            p.push_back(simultaneous_loss_prob(1000, 3, static_cast<int>(x), stripes, placement));
        return p;
    };
    Figure fig(10, 5.2);
    Axes& ax = fig.axes();
    ax.plot(failed, loss(10'000'000, "random"), color("tab:red"), lw(2), label("random placement, 10,000,000 stripes"));
    ax.plot(failed, loss(100'000, "random"), color("tab:red"), lw(2), ls(":"),
            label("random placement, 100,000 stripes"));
    ax.plot(failed, loss(10'000'000, "copyset"), color("tab:green"), lw(2),
            label("copysets: 333 fixed groups (same for any stripe count >= 333)"));
    ax.set_yscale("log");
    ax.set_ylim(1e-7, 2);
    ax.axvline(10, color("gray"), ls("--"), lw(1));
    ax.text(10.3, 2.5e-7, "1% of nodes", color("#555555"), fontsize(9.5));
    ax.set_xlabel("nodes failing at the same instant (of 1,000), 3 replicas");
    ax.set_ylabel("P(at least one stripe loses all replicas)");
    ax.set_title("Correlated failures: random replica placement almost guarantees some loss");
    ax.grid();
    ax.legend(loc("lower right"));
    fig.save(IMAGES + "correlated_failures.svg");
}

void tier_costs() {
    const std::vector<std::string> palette = {"tab:red", "tab:orange", "tab:olive", "tab:blue", "tab:purple"};
    Figure fig(12.5, 4.8);
    const auto ax = fig.subplots(1, 2);
    Vec at, storage;
    std::vector<std::string> names;
    for (const Tier& t : TIERS)
        at.push_back(static_cast<double>(at.size())), storage.push_back(1000 * t.storage), names.push_back(t.name);
    ax[0]->barh(at, storage, 0.75, colors(palette));
    for (std::size_t i = 0; i < TIERS.size(); ++i) {
        const Tier& t = TIERS[i];
        const std::string minimum = t.min_days ? f("min {} d", t.min_days) : "no minimum";
        ax[0]->text(storage[i], at[i], f("\\${:.2f}  ({}, {})", storage[i], t.first_byte, minimum), offset(5, 0),
                    va("center"), fontsize(9));
    }
    ax[0]->set_yticks(at, names);
    ax[0]->invert_y();
    ax[0]->set_xlim(0, 42);
    ax[0]->set_xlabel("\\$ per TB-month, storage only (S3 list price, us-east-1)");
    ax[0]->set_title("Storage price by tier: 23x from hot to deep archive");
    ax[0]->grid(true, "x");

    const Vec percent = linspace(0, 100, 101).vec();
    for (std::size_t i = 0; i < TIERS.size(); ++i) {
        Vec cost;
        for (const double p : percent) cost.push_back(monthly_cost_per_tb(TIERS[i], p / 100));
        ax[1]->plot(percent, cost, color(palette[i]), lw(2), label(TIERS[i].name));
    }
    // Where two tiers cost the same: storage_a + retrieval_a * x = storage_b + retrieval_b * x.
    for (const auto& [a, b] : {std::pair{2, 1}, {4, 3}}) {
        const double x = (TIERS[b].storage - TIERS[a].storage) / (TIERS[a].retrieval - TIERS[b].retrieval),
                     y = monthly_cost_per_tb(TIERS[a], x);
        ax[1]->scatter({100 * x}, {y}, ms(7), color("#222222"), zorder(4));
        ax[1]->text(100 * x, y, f("{:.1f}%", 100 * x), offset(0, 7), ha("center"), va("bottom"), fontsize(9));
    }
    ax[1]->set_xlabel("fraction of the data read back each month (%)");
    ax[1]->set_ylabel("\\$ per TB-month (storage + retrieval)");
    ax[1]->set_title("Which tier is cheapest depends on how often you read");
    ax[1]->set_ylim(0, 48);
    ax[1]->grid();
    ax[1]->legend(loc("upper left"));
    fig.save(IMAGES + "tier_costs.svg");
}

void chunk_sizes() {
    const Bytes data = make_corpus(2 * 1024 * 1024, 22);
    const std::size_t avg = 2048, lo = 512, hi = 16384;
    const std::vector<std::pair<std::string, std::vector<Bytes>>> sets = {
        {"Rabin CDC", rabin_chunks(data, avg, lo, hi)},
        {"Gear CDC", gear_chunks(data, avg, lo, hi)},
        {"FastCDC (normalized, level 2)", fastcdc_chunks(data, avg, lo, hi)}};
    const std::vector<std::string> palette = {"tab:orange", "tab:blue", "tab:green"};
    Vec edges;
    for (int e = 0; e < 12500; e += 250) edges.push_back(e);
    Figure fig(10, 5);
    Axes& ax = fig.axes();
    for (std::size_t i = 0; i < sets.size(); ++i) {
        const auto& [name, chunks] = sets[i];
        const SizeStats s = size_stats(chunks);
        Vec sizes;
        for (std::size_t c = 0; c + 1 < chunks.size(); ++c) sizes.push_back(static_cast<double>(chunks[c].size()));
        ax.hist(sizes, edges, outline_only(), color(palette[i]), lw(2),
                label(f("{}: n={}, mean {:.0f}, sd {:.0f}", name, sizes.size(), s.mean, s.sd)));
    }
    ax.axvline(static_cast<double>(lo), color("gray"), ls(":"), lw(1.2));
    ax.text(static_cast<double>(lo), 262, "min 512", offset(4, 0), color("#555555"), fontsize(9), va("center"));
    ax.axvline(static_cast<double>(avg), color("black"), ls("--"), lw(1.2));
    ax.text(static_cast<double>(avg), 262, "target 2,048 (= fixed size)", offset(4, 0), fontsize(9), va("center"));
    ax.set_ylim(0, 275);
    ax.set_xlabel("chunk size (bytes)");
    ax.set_ylabel("number of chunks");
    ax.set_title("Chunk-size distribution on 2 MiB of text (target 2 KiB, min 512 B, max 16 KiB)");
    ax.legend(loc("upper right"), anchor(1, 0.9));
    ax.grid();
    fig.save(IMAGES + "chunk_sizes.svg");
}

void cdc_dedup_vs_edits() {
    const Bytes data = make_corpus(512 * 1024, 21);
    struct Line {
        std::string name, color;
        Chunker chunk;
        int trials;
    };
    const std::vector<Line> lines = {
        {"fixed 4 KiB", "tab:red", [](const Bytes& d) { return fixed_chunks(d, 4096); }, 40},
        {"Rabin CDC", "tab:orange", [](const Bytes& d) { return rabin_chunks(d, 4096, 1024, 16384); }, 3},
        {"Gear CDC", "tab:blue", [](const Bytes& d) { return gear_chunks(d, 4096, 1024, 16384); }, 3},
        {"FastCDC", "tab:green", [](const Bytes& d) { return fastcdc_chunks(d, 4096, 1024, 16384); }, 3}};
    const Vec edits = {1, 2, 4, 8, 16, 32, 64};
    Figure fig(10, 5.2);
    Axes& ax = fig.axes();
    for (const Line& line : lines) {
        const std::set<std::string> stored = digests(line.chunk(data));
        Vec reuse;
        for (const double e : edits) {
            double sum = 0;
            for (int t = 0; t < line.trials; ++t) {
                Random rng(static_cast<int>(100 * e) + t);
                Bytes changed = data;
                for (int i = 0; i < static_cast<int>(e); ++i) changed = edit(changed, rng);
                sum += dedup_stats(stored, changed, line.chunk).reuse;
            }
            reuse.push_back(100 * sum / line.trials);
        }
        ax.plot(edits, reuse, "o-", color(line.color), lw(1.8),
                label(f("{} (mean of {} runs)", line.name, line.trials)));
    }
    const double mean_chunk = static_cast<double>(data.size()) / static_cast<double>(lines[3].chunk(data).size());
    Vec fixed_theory, cdc_theory;
    for (const double e : edits) {
        fixed_theory.push_back(100 / (e + 1));
        cdc_theory.push_back(100 * (1 - e * mean_chunk / static_cast<double>(data.size())));
    }
    ax.plot(edits, fixed_theory, ls("--"), color("tab:red"), alpha(0.6), label("fixed, theory: 1 / (edits + 1)"));
    ax.plot(edits, cdc_theory, ls("--"), color("tab:green"), alpha(0.6),
            label(f("CDC, theory: 1 − edits × mean chunk ({:,.0f} B) / size", mean_chunk)));
    ax.set_xscale("log", 2);
    ax.set_xticks(edits, {"1", "2", "4", "8", "16", "32", "64"});
    ax.set_ylim(-3, 103);
    ax.set_xlabel("random 16-byte insertions into a 512 KiB file");
    ax.set_ylabel("bytes of the new version already stored (%)");
    ax.set_title("Dedup after edits: fixed-size blocks vs content-defined chunking (avg 4 KiB)");
    ax.grid();
    ax.legend(loc("center"), anchor(0.4, 0.55));
    fig.save(IMAGES + "cdc_dedup_vs_edits.svg");
}

}  // namespace

int main() {
    const double start = now();
    const std::vector<Scheme> schemes = all_schemes();
    overhead_vs_durability(schemes);
    repair_traffic(schemes);
    lrc_vs_rs();
    durability_vs_mttr();
    correlated_failures();
    tier_costs();
    chunk_sizes();
    cdc_dedup_vs_edits();
    print("done in {:.1f} s", now() - start);
}
