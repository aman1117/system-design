#pragma once
/// @file
/// Online data migration from an old store to a new one while the application keeps writing,
/// simulated tick by tick. Two strategies, the same workload, and a count of every key on which the
/// two stores disagree.
///
/// What it builds:
///   - Store: key -> (value, version). Deletes are kept as tombstones (no value, but a version) so
///     that a late, stale copy cannot resurrect a deleted key. Every store also keeps a change log
///     (CDC, change data capture: every committed write in order; its position is the log sequence
///     number, LSN).
///   - NAIVE: dual write (the app writes the old store, then the new one; a failed second write is
///     logged and dropped) + a blind backfill job (read a batch from the old store, write it to the
///     new one). Races: the backfill reads v1, the app writes v2 to both stores, the backfill then
///     writes v1 over v2. Deletes get resurrected the same way.
///   - CDC: the app keeps writing ONLY the old store (one writer, no dual write). The migration takes
///     a consistent snapshot at LSN s, copies it in batches, and tails the change log from s. Every
///     write into the new store is conditional on the version (apply only if newer), so the order in
///     which backfill and CDC arrive does not matter. A failed apply is retried and only adds lag,
///     never loss. Then: verify (compare range hashes, repair), cut over (stop writes for a moment,
///     drain the lag, switch), and keep a reverse CDC stream new -> old so you can roll back.
///   - Shadow (dark) reads: a sample of reads is served from both stores and compared, which is how
///     you find divergence before you cut over. A mismatch on a key that still has a change in the
///     CDC backlog is "explained by lag" and is not counted as a bug.
///
/// Key idea: one ordered log + idempotent, version-conditional apply turns failures into *delay*.
/// Two independent writes turn failures into *divergence*.
///
/// The program is migration.cpp: ./run architecture/migration

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"

namespace architecture {

using namespace lab;

/// What a store keeps for one key: a value and the version of the write that produced it. No value
/// means the key was deleted (a tombstone).
struct Entry {
    std::optional<std::string> value;
    i64 version = 0;
};

class Store {
  public:
    struct Change {
        int key;
        Entry entry;
    };

    /// Unconditional write: what a naive dual write or a blind backfill does.
    void put(int key, const Entry& e) {
        data[key] = e;
        changelog.push_back({key, e});
    }

    /// Conditional write: the version check makes applying a change idempotent and order-free.
    bool put_if_newer(int key, const Entry& e) {
        const auto cur = data.find(key);
        if (cur != data.end() && cur->second.version >= e.version) return false;
        put(key, e);
        return true;
    }

    /// What a reader sees: a tombstone looks the same as a missing key.
    std::optional<std::string> get(int key) const {
        const auto it = data.find(key);
        return it == data.end() ? std::nullopt : it->second.value;
    }

    /// One hash over the visible values of keys lo .. hi - 1: equal hashes mean equal ranges.
    std::string range_hash(int lo, int hi) const {
        Hasher h(sha256);
        for (int k = lo; k < hi; ++k) h.update(f("{}={};", k, get(k).value_or("<none>")));
        return h.digest();
    }

    std::map<int, Entry> data;
    std::vector<Change> changelog;  ///< every write in order; the index is the LSN
};

/// Number of keys whose visible value differs between the two stores.
inline int divergence(const Store& a, const Store& b, int keys) {
    int n = 0;
    for (int k = 0; k < keys; ++k) n += a.get(k) != b.get(k);
    return n;
}

struct MigrationConfig {
    int keys = 2000;
    int writes_per_tick = 20;
    double delete_fraction = 0.1;
    double hot_keys = 0.2;      ///< the first 20% of the keys are "hot"
    double hot_fraction = 0.8;  ///< share of writes aimed at a hot key; the rest hit any key
    int start = 10;             ///< tick at which the migration starts
    int cutover = 90;           ///< tick at which the application switches to the new store
    int ticks = 120;
    int backfill_batch = 40;  ///< keys copied per tick
    int cdc_batch = 40;       ///< changes applied per tick by the CDC consumer; > the write rate, so lag drains
    std::pair<int, int> cdc_pause = {65, 73};  ///< [65, 73): the CDC consumer is down (a deploy, a stuck task)
    double p_fail = 0.01;                      ///< probability that a write to the NEW store fails
    int shadow_reads = 50;                     ///< per tick, between the end of the backfill and the cutover
    int verify_ranges = 20;

    /// Share of all writes that land on a hot key: the aimed ones, plus the hot keys' part of the
    /// writes that may hit any key: 0.8 + 0.2 x 0.2 = 84%.
    double hot_share() const { return hot_fraction + (1 - hot_fraction) * hot_keys; }
};

struct MigrationResult {
    std::string strategy;
    std::vector<int> timeline;  ///< divergent keys after every tick
    std::vector<int> lag;       ///< CDC changes not yet applied, after every tick
    int lost_writes = 0;        ///< dual writes that failed on the new store
    int stale_overwrites = 0;   ///< the backfill wrote an older version over a newer one
    int resurrected = 0;        ///< the backfill re-created a key deleted meanwhile
    int cdc_retries = 0;
    int max_lag = 0;
    int shadow_reads = 0;
    int shadow_mismatches = 0;  ///< unexplained: a real divergence
    int shadow_lagging = 0;     ///< explained: the key still has a change in the CDC backlog
    int repaired = 0;
    int final_divergence = 0;
    int backfill_done_tick = -1;
};

struct Write {
    int key;
    Entry entry;
};
/// The application's writes: same seed, same writes, whatever the migration strategy.
class WriteStream {
  public:
    WriteStream(const MigrationConfig& c, int seed) : cfg_(c), rng_(seed) {}

    Write next_write() {
        const bool aimed = rng_.random() < cfg_.hot_fraction;
        const auto hottest = static_cast<int>(cfg_.keys * cfg_.hot_keys);
        const auto key = static_cast<int>(rng_.randrange(aimed ? hottest : cfg_.keys));
        const i64 version = next_version();
        if (rng_.random() < cfg_.delete_fraction) return {key, {std::nullopt, version}};
        return {key, {"v" + std::to_string(version), version}};
    }
    i64 next_version() { return ++version_; }

  private:
    MigrationConfig cfg_;
    Random rng_;
    i64 version_ = 0;
};

/// The old store before the migration: every key has one value.
inline Store seed_old_store(const MigrationConfig& cfg, WriteStream& app) {
    Store old;
    for (int k = 0; k < cfg.keys; ++k) {
        const i64 version = app.next_version();
        old.put(k, {"v" + std::to_string(version), version});
    }
    return old;
}

/// Read random keys from both stores and compare. `in_flight` holds the keys that still have a change
/// in the CDC backlog: a mismatch there is lag, not a bug.
inline void shadow_read(const Store& old, const Store& fresh, MigrationResult& r, Random& rng, const MigrationConfig& cfg,
                        const std::set<int>& in_flight = {}) {
    for (int i = 0; i < cfg.shadow_reads; ++i) {
        const auto k = static_cast<int>(rng.randrange(cfg.keys));
        ++r.shadow_reads;
        if (old.get(k) == fresh.get(k)) continue;
        ++(in_flight.count(k) ? r.shadow_lagging : r.shadow_mismatches);
    }
}

/// Strategy 1: the application writes both stores, and a job copies the old data blindly.
inline MigrationResult run_naive(const MigrationConfig& cfg, int seed) {
    MigrationResult r;
    r.strategy = "naive dual write + blind backfill";
    WriteStream app(cfg, seed);
    Random fail(seed + 1), reads(seed + 2);
    Store old = seed_old_store(cfg, app), fresh;
    int cursor = 0;
    for (int t = 0; t < cfg.ticks; ++t) {
        const bool migrating = t >= cfg.start;
        std::vector<Write> batch;
        if (migrating && cursor < cfg.keys) {  // the backfill reads a batch from the old store ...
            const int end = std::min(cursor + cfg.backfill_batch, cfg.keys);
            for (; cursor < end; ++cursor) batch.push_back({cursor, old.data.at(cursor)});
            if (cursor == cfg.keys) r.backfill_done_tick = t;
        }
        for (int i = 0; i < cfg.writes_per_tick; ++i) {  // ... the app writes both stores meanwhile ...
            const Write w = app.next_write();
            old.put(w.key, w.entry);
            if (!migrating) continue;
            if (fail.random() < cfg.p_fail) ++r.lost_writes;  // logged and dropped
            else fresh.put(w.key, w.entry);
        }
        for (const Write& w : batch) {  // ... and then the backfill writes what it read, blindly
            const auto cur = fresh.data.find(w.key);
            if (cur != fresh.data.end() && cur->second.version > w.entry.version) {
                ++r.stale_overwrites;
                r.resurrected += !cur->second.value && w.entry.value;
            }
            fresh.put(w.key, w.entry);
        }
        if (r.backfill_done_tick >= 0 && t < cfg.cutover) shadow_read(old, fresh, r, reads, cfg);
        r.timeline.push_back(divergence(old, fresh, cfg.keys));
    }
    r.final_divergence = r.timeline.back();
    return r;
}

/// Compare per-range hashes (cheap when equal), then key by key in the ranges that differ; repair
/// from the old store, the source of truth, with a version-conditional write.
inline int verify_and_repair(const Store& old, Store& fresh, const MigrationConfig& cfg) {
    int repaired = 0;
    const int step = cfg.keys / cfg.verify_ranges;
    for (int lo = 0; lo < cfg.keys; lo += step) {
        const int hi = std::min(lo + step, cfg.keys);
        if (old.range_hash(lo, hi) == fresh.range_hash(lo, hi)) continue;
        for (int k = lo; k < hi; ++k)
            if (old.get(k) != fresh.get(k)) {
                fresh.put_if_newer(k, old.data.at(k));
                ++repaired;
            }
    }
    return repaired;
}

/// Strategy 2: one writer, a snapshot copied in batches, and the change log applied in order.
inline MigrationResult run_cdc(const MigrationConfig& cfg, int seed) {
    MigrationResult r;
    r.strategy = "CDC + versioned backfill + verify";
    WriteStream app(cfg, seed);
    Random fail(seed + 1), reads(seed + 2);
    Store old = seed_old_store(cfg, app), fresh;
    std::vector<Write> snapshot;
    std::size_t applied = 0, reversed = 0;  // positions in the change logs: old -> new and new -> old
    std::size_t cursor = 0;
    bool verified = false;
    Store* primary = &old;  // where the application writes
    for (int t = 0; t < cfg.ticks; ++t) {
        const bool on = t >= cfg.start, frozen = t == cfg.cutover;  // writes stop for one tick at the cutover
        if (t == cfg.start) {  // the snapshot is taken at LSN s, and the change log is tailed from s
            applied = old.changelog.size();
            for (const auto& [k, e] : old.data) snapshot.push_back({k, e});
        }
        if (!frozen)
            for (int i = 0; i < cfg.writes_per_tick; ++i) {
                const Write w = app.next_write();
                primary->put(w.key, w.entry);  // a single writer, no dual write
            }
        if (on && cursor < snapshot.size()) {
            const std::size_t end = std::min(cursor + cfg.backfill_batch, snapshot.size());
            for (; cursor < end; ++cursor) fresh.put_if_newer(snapshot[cursor].key, snapshot[cursor].entry);
            if (cursor == snapshot.size()) r.backfill_done_tick = t;
        }
        const bool paused = cfg.cdc_pause.first <= t && t < cfg.cdc_pause.second, forward = on && primary == &old;
        if (forward && !paused) {
            int budget = frozen ? std::numeric_limits<int>::max() : cfg.cdc_batch;  // the cutover drains everything
            for (; budget > 0 && applied < old.changelog.size(); --budget) {
                if (fail.random() < cfg.p_fail) {
                    ++r.cdc_retries;  // not acknowledged: try the same change again. A retry costs a
                    continue;         // slot of this tick, never a change
                }
                const Store::Change& c = old.changelog[applied++];
                fresh.put_if_newer(c.key, c.entry);
            }
        }
        const auto backlog = static_cast<int>(forward ? old.changelog.size() - applied : 0);
        r.max_lag = std::max(r.max_lag, backlog);
        r.lag.push_back(backlog);
        if (r.backfill_done_tick >= 0 && !verified && applied == old.changelog.size()) {
            r.repaired = verify_and_repair(old, fresh, cfg);
            verified = true;
        }
        if (r.backfill_done_tick >= 0 && t < cfg.cutover) {
            std::set<int> in_flight;
            for (std::size_t i = applied; i < old.changelog.size(); ++i) in_flight.insert(old.changelog[i].key);
            shadow_read(old, fresh, r, reads, cfg, in_flight);
        }
        if (frozen) {
            if (applied != old.changelog.size()) throw std::logic_error("cutover with changes still in the backlog");
            primary = &fresh;  // cutover: from now on the application writes the new store
            reversed = fresh.changelog.size();
        }
        while (primary == &fresh && reversed < fresh.changelog.size()) {
            const Store::Change& c = fresh.changelog[reversed++];
            old.put_if_newer(c.key, c.entry);  // reverse CDC: the old store stays identical, so you can roll back
        }
        r.timeline.push_back(divergence(old, fresh, cfg.keys));
    }
    r.final_divergence = r.timeline.back();
    return r;
}

}  // namespace architecture
