#pragma once
/// @file
/// Resharding a live system: moving data to a new set of shards while writes keep arriving.
///
/// You cannot stop the world to copy terabytes, so every real migration (Vitess MoveTables / Reshard,
/// Notion's 2021 Postgres resharding, Stripe's and Figma's online migrations) is a variant of: COPY
/// the existing rows while CAPTURING the writes that happen during the copy, then CATCH UP, VERIFY,
/// and CUT OVER in a short pause. This file simulates four strategies tick by tick against the same
/// random write workload and counts the keys that end up wrong:
///
///   1. copy_then_switch        (negative control) Copy rows in batches, then switch. Writes to
///                              rows that were already copied are LOST.
///   2. double_write_blind      (negative control) Turn on double writes (source AND target) first,
///                              then backfill with blind puts. A backfill batch that was read before
///                              a concurrent write but applied after it overwrites the newer value.
///   3. double_write_versioned  The same, but the backfill only writes if its version is newer
///                              (INSERT ... ON CONFLICT DO NOTHING / compare-and-set): correct.
///   4. snapshot_plus_log       Copy a consistent snapshot taken at log position L, then replay the
///                              change log (binlog/WAL/CDC) from L; pause writes only to drain the
///                              last few entries, then switch. Correct; this is how Vitess
///                              VReplication works.
///
///     ./run partitioning/resharding

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace partitioning {

using namespace lab;

struct Row {
    std::string value;
    i64 version = 0;  ///< a global commit counter, like a log sequence number (LSN)
    bool operator==(const Row&) const = default;
};
using Table = std::map<std::string, Row>;
using Write = std::pair<std::string, Row>;

/// The application: random writes over `n_keys` keys, each with the next version number.
class Workload {
  public:
    Workload(int n_keys, u64 seed) : n_keys_(n_keys), rng_(seed) {}

    Table initial() {
        Table rows;
        for (int i = 0; i < n_keys_; ++i) rows.insert(next_write(i));
        return rows;
    }
    std::vector<Write> writes(int n) {
        std::vector<Write> out;
        for (int i = 0; i < n; ++i) out.push_back(next_write(rng_.randrange(n_keys_)));
        return out;
    }

  private:
    Write next_write(i64 key) {
        ++version_;
        return {f("k{:05d}", key), {f("v{}", version_), version_}};
    }
    int n_keys_;
    Random rng_;
    i64 version_ = 0;
};

/// The safe way to apply a copied row or a log entry: never replace a newer version.
inline void put_if_newer(Table& store, const std::string& key, const Row& row) {
    const auto it = store.find(key);
    if (it == store.end() || it->second.version < row.version) store[key] = row;
}

enum class Strategy { copy_then_switch, double_write_blind, double_write_versioned, snapshot_plus_log };

inline const std::vector<std::pair<Strategy, std::string>> STRATEGIES = {
    {Strategy::copy_then_switch, "copy_then_switch"},
    {Strategy::double_write_blind, "double_write_blind"},
    {Strategy::double_write_versioned, "double_write_versioned"},
    {Strategy::snapshot_plus_log, "snapshot_plus_log"}};

struct MigrationOptions {
    int n_keys = 5000;
    int batch = 100;           ///< rows the copy job reads per tick
    int writes_per_tick = 20;  ///< by the application, while the copy runs
    u64 seed = 1;
};
struct Migration {
    int wrong = 0;         ///< keys that differ between source and target after the cutover
    int ticks = 0;         ///< how long it took
    int paused_ticks = 0;  ///< ticks during which writes were blocked
    int copied = 0;        ///< rows copied by the backfill
};

/// Run one migration from start to cutover.
inline Migration migrate(Strategy strategy, const MigrationOptions& o = {}) {
    Workload app(o.n_keys, o.seed);
    Table source = app.initial(), target;
    const Table snapshot = source;  // taken at log position 0; only snapshot_plus_log reads it
    const bool double_write = strategy == Strategy::double_write_blind || strategy == Strategy::double_write_versioned;
    const bool from_snapshot = strategy == Strategy::snapshot_plus_log;
    std::vector<Write> log, in_flight;
    Migration m;

    const auto app_writes = [&] {
        for (const auto& [key, row] : app.writes(o.writes_per_tick)) {
            source[key] = row;
            log.push_back({key, row});
            if (double_write) target[key] = row;
        }
    };

    std::vector<std::string> keys;
    for (const auto& [key, row] : source) keys.push_back(key);
    for (std::size_t next = 0; next < keys.size() || !in_flight.empty();) {
        ++m.ticks;
        // The batch that was read LAST tick lands now: copy jobs read, then write, and there is a gap.
        for (const auto& [key, row] : in_flight) {
            if (strategy == Strategy::double_write_versioned) put_if_newer(target, key, row);
            else target[key] = row;
        }
        m.copied += static_cast<int>(in_flight.size());
        in_flight.clear();
        for (int i = 0; i < o.batch && next < keys.size(); ++i, ++next)
            in_flight.push_back({keys[next], (from_snapshot ? snapshot : source).at(keys[next])});
        app_writes();
    }

    if (from_snapshot) {
        i64 applied = 0;  // log entries the target has seen
        const auto replay = [&](i64 limit) {
            const i64 end = std::min<i64>(applied + limit, std::ssize(log));
            for (; applied < end; ++applied) put_if_newer(target, log[applied].first, log[applied].second);
        };
        // Catch up from the log while the application keeps writing, until the lag is small...
        while (std::ssize(log) - applied > o.writes_per_tick) {
            ++m.ticks;
            replay(2 * o.batch);
            app_writes();
        }
        // ...then block writes for one tick, drain the tail, and cut over.
        ++m.ticks;
        ++m.paused_ticks;
        replay(std::ssize(log));
    }
    for (const std::string& k : keys) {
        const auto it = target.find(k);
        m.wrong += it == target.end() || it->second != source.at(k);
    }
    return m;
}

}  // namespace partitioning
