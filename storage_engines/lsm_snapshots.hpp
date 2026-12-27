#pragma once
/// @file
/// Snapshots and sequence numbers in an LSM-tree: how RocksDB-style engines give a reader a
/// consistent point-in-time view without locks, and why an open snapshot pins old versions through
/// compaction. This is the mechanism under MVCC on LSM engines (MyRocks' consistent reads,
/// CockroachDB on Pebble, TiKV on RocksDB).
///
/// Key idea. Every write gets a global, increasing sequence number; the engine stores internal keys
/// (user key, seq). A snapshot is just a sequence number S: a read at S returns the newest version
/// with seq <= S. Compaction must keep every version some open snapshot can still see. Sort the open
/// snapshots s1 < s2 < ... < sk: they cut the sequence numbers into stripes
///
///     1..s1,  s1+1..s2,  ...,  sk+1 and later
///
/// Inside one stripe only the newest version of a key is visible to any reader, so compaction keeps
/// exactly one version per (key, stripe) and drops the rest (RocksDB's compaction iterator does
/// this). A tombstone can go only in a compaction that includes the oldest data (the bottommost
/// level) and only if no older version survives.
///
/// `ignore_snapshots` is the negative control: compaction keeps only the newest version, and reads
/// at old snapshots silently return the wrong value.
///
///     ./run storage_engines/lsm_snapshots

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "storage_engines/disk.hpp"

namespace storage_engines {

/// One version of a key: the value written by write number `seq` (TOMB: that write deleted the key).
struct Version {
    std::string key;
    u64 seq;
    Value value;
    /// The order inside a run: by key, and the newest version of a key first.
    friend bool operator<(const Version& a, const Version& b) { return a.key != b.key ? a.key < b.key : a.seq > b.seq; }
};

inline constexpr u64 LATEST = UINT64_MAX;  ///< a snapshot that sees every write

/// In-memory LSM with sequence numbers: memtable + sorted runs (newest first).
class SnapshotLSM {
  public:
    using Versions = std::vector<Version>;

    explicit SnapshotLSM(std::size_t memtable_limit = 64, bool ignore_snapshots = false)
        : memtable_limit(memtable_limit), ignore_snapshots(ignore_snapshots) {}

    // ---- writes: each returns its sequence number
    u64 put(const std::string& key, const Value& value) {
        mem.push_back({key, ++seq, value});
        if (mem.size() >= memtable_limit) flush();
        return seq;
    }
    u64 erase(const std::string& key) { return put(key, TOMB); }

    // ---- snapshots
    u64 snapshot() {
        ++open[seq];
        return seq;
    }
    void release(u64 snap) {
        if (--open.at(snap) == 0) open.erase(snap);
    }

    /// The newest value written at or before `snap`; TOMB if there is none or it was a delete.
    Value get(const std::string& key, u64 snap = LATEST) const {
        for (auto v = mem.rbegin(); v != mem.rend(); ++v)  // newer than every run; the last write is the newest
            if (v->key == key && v->seq <= snap) return v->value;
        for (const Versions& run : runs) {  // newer runs hold larger sequence numbers
            const auto v = std::lower_bound(run.begin(), run.end(), Version{key, snap, TOMB});
            if (v != run.end() && v->key == key) return v->value;
        }
        return TOMB;
    }

    void flush() {
        if (mem.empty()) return;
        std::sort(mem.begin(), mem.end());
        const bool bottommost = runs.empty();
        runs.insert(runs.begin(), _gc(mem, bottommost));
        mem.clear();
    }
    /// Merge the adjacent runs i..j (0 = newest) into one.
    void compact(std::size_t i, std::size_t j) {
        Versions merged;
        for (std::size_t r = i; r <= j; ++r) merged.insert(merged.end(), runs[r].begin(), runs[r].end());
        std::sort(merged.begin(), merged.end());
        const bool bottommost = j + 1 == runs.size();
        runs[i] = _gc(merged, bottommost);
        runs.erase(runs.begin() + i + 1, runs.begin() + j + 1);
    }
    void compact_all() {
        flush();
        if (!runs.empty()) compact(0, runs.size() - 1);
    }

    /// Versions stored right now.
    std::size_t versions() const {
        std::size_t n = mem.size();
        for (const Versions& run : runs) n += run.size();
        return n;
    }

    u64 seq = 0;                 ///< number of the last write
    Versions mem;                ///< in the order of arrival
    std::vector<Versions> runs;  ///< newest first; each sorted by key, newest version first
    std::map<u64, int> open;     ///< open snapshots: sequence number -> how many readers hold it
    std::size_t memtable_limit;
    bool ignore_snapshots;
    i64 dropped = 0;  ///< versions removed by flushes and compactions

  private:
    /// Garbage collection over sorted versions: keep the newest version per (key, stripe).
    Versions _gc(const Versions& sorted, bool bottommost) {
        const std::map<u64, int> snaps = ignore_snapshots ? std::map<u64, int>() : open;
        // A stripe is named by its upper end: the first snapshot that sees the write.
        const auto stripe_of = [&](u64 seq) {
            const auto s = snaps.lower_bound(seq);
            return s == snaps.end() ? LATEST : s->first;
        };
        Versions out;
        for (auto v = sorted.begin(); v != sorted.end();) {
            const std::string& key = v->key;
            Versions kept;
            u64 last_stripe = 0;
            for (; v != sorted.end() && v->key == key; ++v) {  // newest first
                const u64 stripe = stripe_of(v->seq);
                if (stripe == last_stripe) continue;  // a newer version hides it from every reader
                last_stripe = stripe;
                kept.push_back(*v);
            }
            // A tombstone with nothing older below it hides nothing.
            while (bottommost && !kept.empty() && kept.back().value == TOMB) kept.pop_back();
            out.insert(out.end(), kept.begin(), kept.end());
        }
        dropped += std::ssize(sorted) - std::ssize(out);
        return out;
    }
};

}  // namespace storage_engines
