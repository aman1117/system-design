#pragma once
/// @file
/// One workload, five engines, three costs: the RUM conjecture measured.
///
/// Key idea (Athanassoulis et al., EDBT 2016): an access method can optimise at most two of Read
/// cost, Update cost and Memory/space overhead; making one cheaper makes another dearer. We run the
/// same workload on every engine in this folder and measure
///
///     write amplification   bytes written to the device / bytes the application wrote
///     read I/Os per get     data-block/page reads for a point lookup, with each engine's in-RAM
///                           structures (keydir; index+bloom; internal B-tree pages) warm
///     range-scan I/Os       reads for a scan of 20 consecutive keys
///     space amplification   bytes on disk / bytes of live key+value data
///
/// Workload: load N keys in random order, then 2N uniform random overwrites (values 40 B).
///
///     ./run storage_engines/compare

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "storage_engines/btree.hpp"
#include "storage_engines/log_kv.hpp"
#include "storage_engines/lsm.hpp"

namespace storage_engines {

/// Keys are spread over the key space ...
inline std::string key_name(i64 i) { return f("key{:08d}", i * 7919 % 100'000'000); }
/// ... so there is room for keys that were never written, each right behind an existing one.
inline std::string absent_key(i64 i) { return f("key{:08d}", (i + 1) * 7919 % 100'000'000 + 1); }

struct Workload {
    std::vector<std::string> keys;                         ///< in the order of creation, not sorted
    std::vector<std::pair<std::string, std::string>> ops;  ///< every put, in order
    std::map<std::string, std::string> model;              ///< what must be stored afterwards

    static i64 bytes(const auto& pairs) {
        i64 n = 0;
        for (const auto& [key, value] : pairs) n += std::ssize(key) + std::ssize(value);
        return n;
    }
};
inline Workload make_workload(int n_keys, i64 seed) {
    Random rng(seed);
    Workload w;
    for (int i = 0; i < n_keys; ++i) w.keys.push_back(key_name(i));
    std::vector<std::string> load = w.keys;
    rng.shuffle(load);
    for (const std::string& key : load) w.ops.emplace_back(key, "v0-" + key);
    for (int i = 0; i < 2 * n_keys; ++i) {
        const std::string& key = w.keys[rng.randrange(n_keys)];
        w.ops.emplace_back(key, ljust(f("v{}-", i + 1), 40, 'x'));
    }
    for (const auto& [key, value] : w.ops) w.model[key] = value;
    return w;
}

/// The bill of one engine.
struct Costs {
    std::string engine;
    double write_amp = 0;
    double get_io = 0;   ///< reads per get of a present key
    double miss_io = 0;  ///< reads per get of an absent key
    double scan_io = 0;  ///< reads per scan of 20 consecutive keys
    double space_amp = 0;
    double ram_bytes_per_key = 0;
    i64 files = 0;                                          ///< data files, or pages of a tree
    std::vector<std::pair<std::string, double>> details{};  ///< what only this engine has
};

/// Average cost of the three kinds of reads: `reads()` is the engine's read counter so far.
/// Every get of a present key is checked against the model.
template <class Reads, class Get, class Scan>
void measure_reads(Costs& c, const Workload& w, Reads reads, Get get, Scan scan) {
    Random rng(1);
    i64 before = reads();
    for (int i = 0; i < 1000; ++i) {
        const std::string& key = w.keys[rng.randrange(std::ssize(w.keys))];
        require(get(key) == w.model.at(key), c.engine + " returns a wrong value");
    }
    c.get_io = static_cast<double>(reads() - before) / 1000;

    std::vector<std::string> sorted = w.keys;
    std::sort(sorted.begin(), sorted.end());
    before = reads();
    for (int i = 0; i < 100; ++i) {
        const i64 first = rng.randrange(std::ssize(sorted) - 20);
        scan(sorted[first], sorted[first + 19]);
    }
    c.scan_io = static_cast<double>(reads() - before) / 100;
}

inline Costs measure_lsm(const std::string& engine, const Workload& w, const LSMOptions& options) {
    SimDisk disk;
    LSMTree db(disk, options);
    for (const auto& [key, value] : w.ops) db.put(key, value);
    Costs c{.engine = engine, .write_amp = db.stats.write_amp()};
    measure_reads(
        c, w, [&] { return disk.counters.reads; }, [&](const std::string& key) { return db.get(key); },
        [&](const std::string& lo, const std::string& hi) { db.scan(lo, hi); });
    const i64 before = disk.counters.reads;
    for (int i = 0; i < 1000; ++i)  // absent keys INSIDE the key range, so blooms are really consulted
        require(db.get(absent_key(i)) == TOMB, engine + " finds a key that was never written");
    c.miss_io = static_cast<double>(disk.counters.reads - before) / 1000;
    c.space_amp = static_cast<double>(db.disk_bytes()) / static_cast<double>(Workload::bytes(w.model));
    c.ram_bytes_per_key =
        options.bloom_bits / 8 + 16.0 * static_cast<double>(db.levels.size()) / 64;  // filter + sparse index
    for (const Run& level : db.levels) c.files += std::ssize(level);
    return c;
}

inline Costs measure_logkv(const std::string& engine, const Workload& w) {
    SimDisk disk;
    LogKV db(disk, {.max_file_bytes = 64 * 1024, .sync = false, .merge_ratio = 0.5});
    for (const auto& [key, value] : w.ops) db.put(key, value);
    Costs c{.engine = engine,
            .write_amp = static_cast<double>(disk.counters.bytes_written) / static_cast<double>(db.user_bytes)};
    measure_reads(
        c, w, [&] { return disk.counters.reads; }, [&](const std::string& key) { return db.get(key); },
        [](const std::string&, const std::string&) {});
    c.files = std::ssize(db.data_files());
    c.scan_io = static_cast<double>(c.files);  // no order: a range scan reads everything
    c.space_amp = static_cast<double>(db.disk_bytes()) / static_cast<double>(Workload::bytes(w.model));
    c.ram_bytes_per_key = 11 + 28;  // the key, and its file, offset, length and sequence number
    c.details = {{"merges", static_cast<double>(db.merges)}};
    return c;
}

enum class Writes { InPlace, CopyOnWrite };
/// In place: a checkpoint writes back the dirty pages after `every` updates; each update also writes
/// a redo-log record. Copy-on-write: a transaction of `every` updates copies each page it touches once.
inline Costs measure_btree(const std::string& engine, const Workload& w, Writes how, int every) {
    BPlusTree<std::string, std::string> t({.order = 64, .page_bytes = 4096, .pin_internal = true});
    const auto write_pages = [&] { return how == Writes::InPlace ? t.checkpoint() : t.cow_commit(); };
    i64 pages = 0, wal = 0;
    for (std::size_t i = 0; i < w.ops.size(); ++i) {
        const auto& [key, value] = w.ops[i];
        t.put(key, value);
        if (how == Writes::InPlace) wal += std::ssize(encode_wal_record(PUT, key, value));
        if ((i + 1) % every == 0) pages += write_pages();
    }
    pages += write_pages();
    Costs c{
        .engine = engine,
        .write_amp = static_cast<double>(pages * t.opt.page_bytes + wal) / static_cast<double>(Workload::bytes(w.ops))};
    measure_reads(
        c, w, [&] { return t.page_reads; }, [&](const std::string& key) { return t.get(key); },
        [&](const std::string& lo, const std::string& hi) { t.range(lo, hi); });
    c.miss_io = c.get_io;  // an absent key is looked for in the leaf where it would be
    const TreeStats s = t.stats();
    c.space_amp = static_cast<double>(s.pages * t.opt.page_bytes) / static_cast<double>(Workload::bytes(w.model));
    c.ram_bytes_per_key = static_cast<double>(s.internal * t.opt.page_bytes) / static_cast<double>(w.keys.size());
    c.files = s.pages;
    c.details = {{"height", s.height}, {"leaf_fill", s.leaf_fill}};
    return c;
}

inline std::vector<Costs> run_all(int n_keys = 20000, i64 seed = 0) {
    const Workload w = make_workload(n_keys, seed);
    return {measure_logkv("Bitcask log", w),
            measure_lsm("LSM leveled", w, {.compaction = "leveled"}),
            measure_lsm("LSM tiered", w, {.compaction = "tiered"}),
            measure_btree("B+tree in-place", w, Writes::InPlace, 1000),
            measure_btree("B+tree CoW", w, Writes::CopyOnWrite, 1),
            measure_btree("B+tree CoW txn1k", w, Writes::CopyOnWrite, 1000)};
}

}  // namespace storage_engines
