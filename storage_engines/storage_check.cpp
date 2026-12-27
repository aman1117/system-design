/// Correctness checks for everything in storage_engines/: each engine is compared with a plain
/// dictionary (the reference) over thousands of random operations, crashed at random disk operations
/// and recovered, and checked against formulas and structural invariants. Negative controls prove the
/// tests have teeth: a WAL without fsync, an engine without a WAL, a compaction that drops tombstones
/// too early and a B+tree that never rebalances must all FAIL the same tests.
///
///   1. Bloom filter: no false negatives; measured FPR ~= (1 - e^(-kn/m))^k; serialization
///   2. Bitcask log (log_kv.hpp): == dict, merge, restart from hint files, crash recovery
///   3. LSM-tree (lsm.hpp): == dict over 20k put/get/delete/scan ops (leveled and tiered); level
///      shape invariants; tombstones gone from the bottom level; early tombstone drop resurrects
///   4. Crash recovery: crash at a random disk op (inside WAL appends, flushes, compactions, manifest
///      swaps), recover == a state between the last durable op and the op in flight; torn WAL tails
///      detected by CRC; negative controls without fsync / without a WAL
///   5. B+tree (btree.hpp): == dict over random ops for several orders; invariants (sorted, all
///      leaves at one depth, occupancy, leaf chain); fill factor ~= ln 2; bulk load; height bound
///   6. Column store (columnar.hpp): encodings round-trip; column query == row query, fewer bytes
///   7. Real files: the LSM on RealDisk survives a close/reopen
///   8. LSM snapshots (lsm_snapshots.hpp): reads at a snapshot == a copy taken then; compaction keeps
///      exactly the versions some snapshot can see; ignoring snapshots breaks them (negative control)
///
/// ARIES-style recovery of an update-in-place page store has its own check: recovery_check.cpp.
///
///     ./run storage_engines/storage_check
#include <numbers>

#include "common/check.hpp"
#include "storage_engines/bloom.hpp"
#include "storage_engines/btree.hpp"
#include "storage_engines/columnar.hpp"
#include "storage_engines/disk.hpp"
#include "storage_engines/log_kv.hpp"
#include "storage_engines/lsm.hpp"
#include "storage_engines/lsm_snapshots.hpp"

using namespace storage_engines;

/// The reference every engine is compared with.
using Model = std::map<std::string, std::string>;

Value lookup(const Model& model, const std::string& key) {
    const auto it = model.find(key);
    return it == model.end() ? Value(TOMB) : Value(it->second);
}

struct Request {
    enum Kind { Put, Del, Get, Scan };
    Kind kind;
    std::string key;
    std::string value;  ///< Put: the value; Scan: the last key of the range
};
/// 50% puts, 10% deletes, 35% gets, 5% scans (gets instead if `scans` is false).
std::vector<Request> random_requests(int n, int key_space, i64 seed, bool scans = true) {
    Random rng(seed);
    std::vector<Request> out;
    for (int i = 0; i < n; ++i) {
        const i64 k = rng.randrange(key_space);
        const std::string key = f("k{:05d}", k);
        const double r = rng.random();
        if (r < 0.50) out.push_back({Request::Put, key, f("v{}-", i) + repeat("x", rng.randrange(30))});
        else if (r < 0.60) out.push_back({Request::Del, key, ""});
        else if (r < 0.95 || !scans) out.push_back({Request::Get, key, ""});
        else out.push_back({Request::Scan, key, f("k{:05d}", k + rng.randrange(1, 60))});
    }
    return out;
}
void apply(Model& model, const Request& r) {
    if (r.kind == Request::Put) model[r.key] = r.value;
    else if (r.kind == Request::Del) model.erase(r.key);
}
/// Send a write to an engine; reads are ignored.
template <class Engine>
void write(Engine& db, const Request& r) {
    if (r.kind == Request::Put) db.put(r.key, r.value);
    else if (r.kind == Request::Del) db.erase(r.key);
}

Model all_items(LSMTree& db) {
    const auto rows = db.scan("", "~");
    return {rows.begin(), rows.end()};
}
Model all_items(LogKV& db) {
    Model out;
    for (const auto& [key, at] : db.keydir) out[key] = *db.get(key);
    return out;
}

// ---------------------------------------------------------------- 1
void check_bloom(Checks& checks) {
    checks.section("1. Bloom filter");
    Random rng(0);
    BloomFilter bf = BloomFilter::for_capacity(3000, 10);
    std::vector<std::string> keys;
    for (int i = 0; i < 3000; ++i) keys.push_back(f("key-{}", rng.getrandbits(40)));
    for (const std::string& k : keys) bf.add(k);
    const auto missed =
        std::count_if(keys.begin(), keys.end(), [&](const std::string& k) { return !bf.might_contain(k); });
    checks.report("no false negatives", missed == 0, f("{} of {:,} inserted keys missed", missed, keys.size()));

    double worst = 0;
    std::vector<std::string> detail;
    for (const int bits : {4, 8, 12}) {
        const FprTest t = measure_fpr(bits, 4000, 40000, bits);
        worst = std::max(worst, std::abs(t.measured - t.formula) / t.formula);
        detail.push_back(f("{} b/key k={}: {:.3%} vs {:.3%}", bits, t.k, t.measured, t.formula));
    }
    checks.report("measured FPR ~= (1-e^(-kn/m))^k", worst < 0.2, join(detail, "; "));

    const std::string stored = bf.to_bytes();
    const BloomFilter loaded = BloomFilter::from_bytes(stored);
    bool same = true;
    for (int i = 0; i < 500; ++i)
        for (const std::string& k : {keys[i], f("x{}", i)}) same &= loaded.might_contain(k) == bf.might_contain(k);
    checks.report("serialize / deserialize round-trip", same, f("{:,} bytes for 3,000 keys", stored.size()));
}

// ---------------------------------------------------------------- 2
void check_logkv(Checks& checks) {
    checks.section("2. Bitcask-style log + hash index (log_kv.hpp)");
    SimDisk disk;
    LogKV db(disk, {.max_file_bytes = 4096, .merge_ratio = 0.6});
    Model model;
    int bad = 0;
    for (const Request& r : random_requests(6000, 500, 1, false)) {
        write(db, r);
        if (r.kind == Request::Get) bad += db.get(r.key) != lookup(model, r.key);
        apply(model, r);
    }
    checks.report("LogKV == dict over 6,000 ops with auto-merge", bad == 0 && db.merges > 0,
                  f("{} mismatches, {} merges, {} files", bad, db.merges, db.data_files().size()));
    LogKV reopened(disk);
    checks.report("restart rebuilds the keydir (hint files + log scan)", all_items(reopened) == model,
                  f("{} keys from {} files", reopened.recovery.keys, reopened.recovery.files));

    Random rng(2);
    const int trials = 40;
    int wrong = 0, torn = 0;
    for (int t = 0; t < trials; ++t) {
        SimDisk crashing;
        LogKV victim(crashing, {.max_file_bytes = 1024, .merge_ratio = 0.5});
        crashing.arm_crash(rng.randrange(20, 600), rng);
        Model acked, in_flight;  // the acknowledged writes, without and with the one that was cut
        for (const Request& r : random_requests(400, 60, 100 + t, false)) {
            in_flight = acked;
            apply(in_flight, r);
            try {
                write(victim, r);
            } catch (const Crash&) {
                break;
            }
            acked = in_flight;
        }
        crashing.crash(rng);
        LogKV recovered(crashing);
        const Model got = all_items(recovered);
        wrong += got != acked && got != in_flight;
        torn += recovered.recovery.torn_bytes > 0;
    }
    checks.report("crash anywhere (incl. mid-merge), recover == last acked state", wrong == 0,
                  f("{} crashes, {} wrong, {} had a torn tail cut off by CRC", trials, wrong, torn));
}

// ---------------------------------------------------------------- 3
struct Comparison {
    Model model;
    int mismatches = 0, scans = 0;
};
Comparison run_against_dict(LSMTree& db, const std::vector<Request>& requests) {
    Comparison c;
    for (const Request& r : requests) {
        write(db, r);
        if (r.kind == Request::Get) c.mismatches += db.get(r.key) != lookup(c.model, r.key);
        if (r.kind == Request::Scan) {
            ++c.scans;
            const std::vector<std::pair<std::string, std::string>> want(c.model.lower_bound(r.key),
                                                                        c.model.upper_bound(r.value));
            c.mismatches += db.scan(r.key, r.value) != want;
        }
        apply(c.model, r);
    }
    return c;
}

void check_lsm(Checks& checks) {
    checks.section("3. LSM-tree vs dict (lsm.hpp)");
    for (const auto& [policy, seed] : std::vector<std::pair<std::string, int>>{{"leveled", 3}, {"tiered", 4}}) {
        SimDisk disk;
        LSMTree db(disk, {.memtable_bytes = 2048, .block_size = 256, .compaction = policy});
        const Comparison c = run_against_dict(db, random_requests(10000, 2000, seed));
        const Stats& s = db.stats;
        checks.report(policy + ": == dict over 10,000 ops", c.mismatches == 0 && all_items(db) == c.model,
                      f("{} mismatches, {} scans, {} flushes, {} compactions, write amp {:.1f}", c.mismatches, c.scans,
                        s.flushes, s.compactions, s.write_amp()));
        if (policy == "leveled") {
            bool ok = db.levels[0].size() < db.opt.l0_trigger;
            std::vector<std::size_t> files = {db.levels[0].size()};
            for (std::size_t level = 1; level < db.levels.size(); ++level) {
                const Run& run = db.levels[level];
                files.push_back(run.size());
                ok &= db.shape()[level].second <= db.level_limit(level);
                for (std::size_t i = 1; i < run.size(); ++i) ok &= run[i - 1].max_key < run[i].min_key;
            }
            checks.report("leveled shape: L1+ sorted & non-overlapping, L0 < trigger, sizes <= limits", ok,
                          f("files per level {}", files));
        } else {
            std::vector<int> tiers;
            for (const SSTable& t : db.levels[0]) tiers.push_back(t.tier);
            bool ok = std::is_sorted(tiers.begin(), tiers.end());
            for (const auto& [tier, runs] : tally(tiers)) ok &= runs < static_cast<i64>(db.opt.tier_size);
            checks.report("tiered shape: tiers non-decreasing newest->oldest, < T runs per tier", ok,
                          f("run tiers newest->oldest {}", tiers));
        }
        const Run bottom = policy == "leveled" ? db.levels.back() : Run{db.levels[0].back()};
        int tombstones = 0;
        for (const SSTable& t : bottom) {
            const Stream entries = t.items(disk);
            while (const std::optional<Entry> e = entries()) tombstones += e->value == TOMB;
        }
        checks.report(policy + ": no tombstone survives in the bottom level/oldest run",
                      tombstones == 0 && s.tombstones_dropped > 0,
                      f("{} tombstones at the bottom, {:,} dropped by compaction", tombstones, s.tombstones_dropped));
    }
    SimDisk disk;
    LSMTree db(disk, {.memtable_bytes = 2048, .block_size = 256, .drop_tombstones_anywhere = true});
    const Comparison c = run_against_dict(db, random_requests(10000, 2000, 3));
    int resurrected = 0;
    for (const auto& [key, value] : all_items(db)) resurrected += !c.model.count(key);
    checks.report("negative control: dropping tombstones above the bottom resurrects deleted keys", resurrected > 0,
                  f("{} deleted keys came back, {} wrong reads", resurrected, c.mismatches));
}

// ---------------------------------------------------------------- 4
struct CrashResults {
    int crashes = 0, wrong = 0, torn = 0;
    i64 lost_keys = 0;
    Dict<std::string, i64> sites;  ///< which file was being written when the power failed
};
std::string site_of(const std::string& crash) {
    const std::vector<std::pair<std::string, std::string>> sites = {
        {"wal-", "WAL"}, {"sst-", "SSTable"}, {"MANIFEST", "manifest"}, {"sync_dir", "dir"}};
    for (const auto& [part, site] : sites)
        if (contains(crash, part)) return site;
    return "other";
}
/// Run random writes, crash at a random disk op, recover, compare. Two rounds on the same disk, so
/// the second one also tests appending after a recovered (possibly torn) log.
void crash_trial(CrashResults& out, Random& rng, i64 seed, const std::string& sync = "always", bool use_wal = true) {
    const LSMOptions options = {
        .memtable_bytes = 600, .block_size = 128, .l0_trigger = 3, .sync = sync, .use_wal = use_wal};
    SimDisk disk;
    Model model;
    for (int round = 0; round < 2; ++round) {
        std::vector<Model> states = {model};  // states[0] is on disk for sure; the later ones may be
        bool crashed = false;
        {
            LSMTree db(disk, options);
            disk.arm_crash(rng.randrange(5, 400), rng);
            for (const Request& r : random_requests(300, 80, seed * 10 + round, false)) {
                if (r.kind == Request::Get) continue;
                apply(model, r);
                states.push_back(model);
                try {
                    write(db, r);
                } catch (const Crash& e) {
                    ++out.sites[site_of(e.what())];
                    crashed = true;
                    break;
                }
                const bool memtable_is_safe = (use_wal && db.sync_every > 0) || db.mem.empty();
                if (db.unsynced == 0 && memtable_is_safe) states = {model};  // everything so far is on disk
            }
        }
        disk.crash(rng);
        ++out.crashes;
        LSMTree db(disk, options);
        out.torn += db.recovery.torn_bytes > 0;
        const Model got = all_items(db);
        // An ack promises that everything acknowledged survives (the write in flight may survive too).
        // Only a periodic fsync promises less: some state since the last fsync.
        const std::size_t acked = states.size() - (crashed ? 2 : 1);
        const auto first = states.begin() + (contains(sync, "every") ? 0 : acked);
        if (std::find(first, states.end(), got) == states.end()) {
            ++out.wrong;
            for (const auto& [key, value] : states[acked]) out.lost_keys += lookup(got, key) != value;
        }
        model = got;
    }
}

void check_crash(Checks& checks) {
    checks.section("4. Crash recovery (crash at a random disk operation, SimDisk power-cut model)");
    Random rng(5);
    CrashResults always, periodic, never, no_wal;
    for (int t = 0; t < 60; ++t) crash_trial(always, rng, t);
    std::vector<std::string> sites;
    for (const auto& [site, n] : most_common(always.sites)) sites.push_back(f("{} in {}", n, site));
    checks.report("fsync every write: recover == all acked writes (+ maybe the one in flight)", always.wrong == 0,
                  f("{} crashes: {}; {} wrong", always.crashes, join(sites, ", "), always.wrong));
    checks.report("torn WAL tails detected by CRC and discarded", always.torn > 0,
                  f("{} of {} recoveries cut a torn/garbage tail", always.torn, always.crashes));
    for (int t = 0; t < 60; ++t) crash_trial(periodic, rng, 500 + t, "every:8");
    checks.report("periodic fsync every 8 writes: recover == some prefix >= last fsync", periodic.wrong == 0,
                  f("{} crashes, {} wrong", periodic.crashes, periodic.wrong));
    for (int t = 0; t < 30; ++t) crash_trial(never, rng, 900 + t, "never");
    checks.report("negative control: WAL without fsync loses acknowledged writes", never.wrong > 0,
                  f("{} of {} crashes lost acked data ({} keys)", never.wrong, never.crashes, never.lost_keys));
    for (int t = 0; t < 30; ++t) crash_trial(no_wal, rng, 1300 + t, "always", false);
    checks.report("negative control: no WAL at all loses the whole memtable", no_wal.wrong > 0,
                  f("{} of {} crashes lost acked data", no_wal.wrong, no_wal.crashes));
}

// ---------------------------------------------------------------- 5
using Tree = BPlusTree<i64, i64>;

/// Deliberately broken: never borrows or merges after a delete.
class NoRebalanceTree : public Tree {
  public:
    using Tree::Tree;

  protected:
    void _rebalance(Page&, std::size_t) override {}
};

void check_btree(Checks& checks) {
    checks.section("5. B+tree (btree.hpp)");
    struct Case {
        int order, n_ops, seed;
    };
    for (const auto& [order, n_ops, seed] : {Case{3, 4000, 6}, Case{4, 4000, 7}, Case{5, 4000, 8}, Case{32, 8000, 9}}) {
        Tree t({.order = order});
        Random rng(seed);
        std::map<i64, i64> model;
        int bad = 0;
        std::size_t violations = 0;
        for (int i = 0; i < n_ops; ++i) {
            const i64 k = rng.randrange(3000);
            const double r = rng.random();
            const auto at = model.find(k);
            if (r < 0.5) {
                t.put(k, i);
                model[k] = i;
            } else if (r < 0.8) {
                bad += t.erase(k) != (at != model.end());
                model.erase(k);
            } else if (r < 0.95) {
                bad += t.get(k) != (at == model.end() ? std::nullopt : std::optional(at->second));
            } else {
                const i64 hi = k + rng.randrange(1, 200);
                bad += t.range(k, hi) != std::vector<Tree::Item>(model.lower_bound(k), model.upper_bound(hi));
            }
            if (i % 400 == 0) violations += t.check_invariants().size();
        }
        violations += t.check_invariants().size();
        checks.report(f("order {}: == dict over {:,} ops, invariants every 400 ops", order, n_ops),
                      bad == 0 && violations == 0 && t.size == std::ssize(model),
                      f("{} mismatches, {} violations, height {}, {} splits, {} merges", bad, violations, t.height(),
                        t.splits, t.merges));
    }

    Random rng(10);
    const std::vector<i64> keys = rng.sample_indices(1'000'000'000, 60000);
    Tree t({.order = 64});
    for (const i64 k : keys) t.put(k, k);
    const TreeStats s = t.stats();
    checks.report("random inserts leave leaves ~ln 2 = 69.3% full (Yao 1978)",
                  std::abs(s.leaf_fill - std::numbers::ln2) < 0.03, f("measured {:.1%}", s.leaf_fill));
    const double n = static_cast<double>(keys.size());
    const int tallest = 1 + static_cast<int>(std::ceil(std::log(n / t.min_keys) / std::log(t.min_keys + 1)));
    const int lowest = height_formula(n, t.opt.order, t.max_keys);
    checks.report("height within [full-tree, half-full-tree] bounds", lowest <= s.height && s.height <= tallest,
                  f("{:,} keys, order 64: {} <= {} <= {}", keys.size(), lowest, s.height, tallest));

    std::vector<Tree::Item> items;
    for (const i64 k : keys) items.emplace_back(k, k);
    std::sort(items.begin(), items.end());
    Tree b = Tree::bulk_load(items, 64);
    const TreeStats sb = b.stats();
    bool ok = b.check_invariants().empty();
    for (int i = 0; i < 3000; ++i) ok &= b.get(keys[i]) == keys[i];
    checks.report("bulk load: valid tree, 100% leaves, fewer pages", ok && sb.pages < s.pages,
                  f("{:,} vs {:,} pages, height {} vs {}", sb.pages, s.pages, sb.height, s.height));

    NoRebalanceTree broken({.order = 5});
    for (int k = 0; k < 400; ++k) broken.put(k, k);
    for (int k = 0; k < 400; k += 3) broken.erase(k);
    for (int k = 1; k < 400; k += 3) broken.erase(k);
    const std::vector<std::string> errors = broken.check_invariants();
    checks.report(
        "negative control: no rebalance on delete -> invariant checker flags underfull pages",
        std::any_of(errors.begin(), errors.end(), [](const std::string& e) { return contains(e, "underfull"); }),
        f("{} violations, e.g. {}", errors.size(), errors.empty() ? "-" : errors[0]));
}

// ---------------------------------------------------------------- 6
void check_columnar(Checks& checks) {
    checks.section("6. Column store and encodings (columnar.hpp)");
    Random rng(11);
    bool ok = true;
    for (int i = 0; i < 200; ++i) {
        std::vector<char> letters(rng.randrange(0, 50));
        for (char& c : letters) c = rng.choice("aab");
        ok &= rle_decode(rle_encode(letters)) == letters;
        const DictEncoded<char> d = dict_encode(letters);
        for (std::size_t k = 0; k < letters.size(); ++k) ok &= d.dictionary[d.codes[k]] == letters[k];

        const int bits = static_cast<int>(rng.randrange(1, 13));
        std::vector<int> codes(rng.randrange(0, 60));
        for (int& c : codes) c = static_cast<int>(rng.randrange(i64{1} << bits));
        ok &= bitunpack(bitpack(codes, bits), bits, codes.size()) == codes;

        std::vector<i64> numbers(rng.randrange(0, 40));
        for (i64& x : numbers) x = rng.randrange(-1'000'000, 1'000'000'000'000);
        ok &= delta_varint_decode(delta_varint_encode(numbers)) == numbers;
    }
    checks.report("RLE, dictionary, bit-packing, delta+zigzag varint round-trip", ok, "200 random cases each");

    const std::vector<Event> rows = make_events(30000, 3);
    const RowStore row_store(rows);
    const ColumnStore column_store(rows);
    ok = true;
    Answer a, b;
    for (const char* country : {"US", "IN", "PL"}) {
        a = row_store.sum_where_country(country), b = column_store.sum_where_country(country);
        ok &= a.total == b.total;
    }
    checks.report("column query == row query; bytes scanned", ok,
                  f("row {:,} B vs column {:,} B ({:.1f}x less)", a.bytes, b.bytes,
                    static_cast<double>(a.bytes) / static_cast<double>(b.bytes)));
}

// ---------------------------------------------------------------- 7
void check_real_files(Checks& checks) {
    checks.section("7. Real files (RealDisk under storage_engines/out/)");
    const std::string root = repo_path("storage_engines/out/check_lsm");
    std::filesystem::remove_all(root);
    Comparison c;
    {
        RealDisk disk(root);
        LSMTree db(disk, {.memtable_bytes = 2048, .sync = "every:50"});
        c = run_against_dict(db, random_requests(1500, 300, 12, false));
    }  // the files are closed here
    bool same = false;
    std::size_t files = 0;
    {
        RealDisk disk(root);
        LSMTree db(disk, {.memtable_bytes = 2048});
        same = all_items(db) == c.model;
        files = disk.list().size();
    }
    std::filesystem::remove_all(root);
    checks.report("LSM on real files: close, reopen, == dict", same && c.mismatches == 0,
                  f("{} keys, {} files on disk at reopen", c.model.size(), files));
}

// ---------------------------------------------------------------- 8
/// Brute force: versions a full compaction must keep = per key, the distinct versions that some open
/// snapshot or the latest read sees, minus tombstones with nothing older kept.
std::size_t expected_versions(const std::vector<Version>& history, std::vector<u64> snapshots) {
    std::map<std::string, std::vector<Version>> by_key;
    for (const Version& v : history) by_key[v.key].push_back(v);
    snapshots.push_back(LATEST);
    std::size_t total = 0;
    for (const auto& [key, versions] : by_key) {  // versions: oldest first
        std::vector<const Version*> seen;
        for (const u64 snap : snapshots) {
            const Version* visible = nullptr;
            for (const Version& v : versions)
                if (v.seq <= snap) visible = &v;
            if (visible && (seen.empty() || seen.back() != visible)) seen.push_back(visible);
        }
        // An oldest version that is a tombstone deletes nothing.
        while (!seen.empty() && seen.front()->value == TOMB) seen.erase(seen.begin());
        total += seen.size();
    }
    return total;
}

struct SnapshotRun {
    i64 bad = 0, reads = 0;
    std::size_t snapshots = 0, kept = 0, expected = 0;
    i64 dropped = 0;
};
SnapshotRun snapshot_run(int seed, bool ignore = false) {
    Random rng(seed);
    SnapshotLSM db(16, ignore);
    Model model;
    std::vector<Version> history;
    std::map<u64, Model> views;  // open snapshot -> a copy of the model taken with it
    SnapshotRun out;
    const auto name = [](i64 k) { return f("k{:03d}", k); };
    const auto compare = [&](u64 snap, const Model& view, int step) {
        for (int k = 0; k < 60; k += step) ++out.reads, out.bad += db.get(name(k), snap) != lookup(view, name(k));
    };
    for (int i = 0; i < 3000; ++i) {
        const double r = rng.random();
        const std::string key = name(rng.randrange(60));
        if (r < 0.55) {
            const std::string value = f("v{}", rng.randrange(1'000'000));
            history.push_back({key, db.put(key, value), value});
            model[key] = value;
        } else if (r < 0.70) {
            history.push_back({key, db.erase(key), TOMB});
            model.erase(key);
        } else if (r < 0.73) {
            views[db.snapshot()] = model;
        } else if (r < 0.77 && !views.empty()) {
            const u64 snap = std::next(views.begin(), rng.randrange(std::ssize(views)))->first;
            db.release(snap);
            if (!db.open.count(snap)) views.erase(snap);
        } else if (r < 0.90 && db.runs.size() > 1) {
            const i64 first = rng.randrange(std::ssize(db.runs) - 1);
            db.compact(first, rng.randrange(first + 1, std::ssize(db.runs)));
        } else if (r < 0.93) {
            for (const auto& [snap, view] : views) compare(snap, view, 7);
        }
    }
    db.compact_all();
    for (const auto& [snap, view] : views) compare(snap, view, 1);
    compare(LATEST, model, 1);
    std::vector<u64> open;
    for (const auto& [snap, readers] : db.open) open.push_back(snap);
    out.snapshots = views.size(), out.kept = db.versions(), out.dropped = db.dropped;
    out.expected = expected_versions(history, open);
    return out;
}

void check_snapshots(Checks& checks) {
    checks.section("8. LSM snapshots and sequence numbers (lsm_snapshots.hpp)");
    SnapshotRun all;
    i64 wrong_without = 0;
    for (int seed = 0; seed < 4; ++seed) {
        const SnapshotRun r = snapshot_run(seed);
        all.bad += r.bad, all.reads += r.reads, all.snapshots += r.snapshots;
        all.kept += r.kept, all.expected += r.expected, all.dropped += r.dropped;
        wrong_without += snapshot_run(seed, true).bad;
    }
    checks.report(
        "reads at every open snapshot == a dict copied when it was taken", all.bad == 0,
        f("{:,} snapshot reads through random flushes and partial compactions, {} snapshots open at the end, {} wrong",
          all.reads, all.snapshots, all.bad));
    checks.report("full compaction keeps exactly the versions some snapshot (or the latest) can see",
                  all.kept == all.expected && all.dropped > 0,
                  f("{:,} versions kept vs {:,} by brute force; {:,} dropped", all.kept, all.expected, all.dropped));
    checks.report("negative control: compaction that ignores snapshots breaks snapshot reads", wrong_without > 0,
                  f("{:,} wrong snapshot reads", wrong_without));
}

int main() {
    Checks checks("Storage engines");
    check_bloom(checks);
    check_logkv(checks);
    check_lsm(checks);
    check_crash(checks);
    check_btree(checks);
    check_columnar(checks);
    check_real_files(checks);
    check_snapshots(checks);
    return checks.finish();
}
