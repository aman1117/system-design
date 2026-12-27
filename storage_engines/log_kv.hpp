#pragma once
/// @file
/// The simplest databases that work: an append-only log, then the same log with an in-memory hash
/// index (Bitcask, the storage engine Basho shipped with Riak).
///
/// Key idea: appending is the fastest thing a disk can do, so every write (and every delete, as a
/// "tombstone") is appended to the active data file. Lookups:
///
///     SimplestDB  scan the whole log, keep the last value seen       O(total bytes) per get
///     LogKV       keydir: key -> (file, offset, size, seq) in RAM     exactly 1 disk read per get
///
/// The price of LogKV: every key must fit in RAM (the keydir), range scans are impossible (a hash
/// has no order), and overwritten values pile up as garbage until a *merge* (compaction) rewrites
/// the live records of the old, immutable files into new files plus small *hint* files that let the
/// next start-up rebuild the keydir without reading values. Each record carries a CRC and a sequence
/// number: the CRC detects a torn tail after a crash; the sequence number makes recovery correct
/// even if a merge was interrupted and old and merged copies of a record both exist.
///
/// Record format:   crc32 | seq (u64) | key len (u16) | value len (u32, 0xFFFFFFFF = tombstone) | key | value
///
///     ./run storage_engines/log_kv

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/text.hpp"
#include "storage_engines/disk.hpp"

namespace storage_engines {

// ---------------------------------------------------------------- records

inline constexpr i64 RECORD_HEAD = 18;  ///< crc32 (4 bytes), seq (8), key length (2), value length (4)
inline constexpr i64 HINT_HEAD = 26;    ///< crc32 (4), seq (8), key length (2), value offset (8), value length (4)

inline std::string encode_record(u64 seq, const std::string& key, const Value& value) {
    const u64 value_length = value ? value->size() : TOMB_LEN;
    return with_crc(le_bytes(seq, 8) + le_bytes(key.size(), 2) + le_bytes(value_length, 4) + key + value.value_or(""));
}

struct LogRecord {
    u64 seq;
    std::string key;
    i64 value_offset;
    Value value;
    i64 end() const { return value_offset + value_bytes(value); }
};
/// Every record of a log file, up to the first bad one (torn or corrupt).
inline std::vector<LogRecord> scan_records(std::string_view data) {
    std::vector<LogRecord> out;
    Reader r{data};
    while (r.has(RECORD_HEAD)) {
        const std::size_t start = r.pos;
        const u64 crc = r.integer(4), seq = r.integer(8), key_length = r.integer(2), value_length = r.integer(4);
        const bool tomb = value_length == TOMB_LEN;
        const std::size_t rest = key_length + (tomb ? 0 : value_length);
        if (!r.has(rest) || crc32(data.substr(start + 4, RECORD_HEAD - 4 + rest)) != crc) break;
        const std::string key(r.bytes(key_length));
        const i64 value_offset = r.pos;
        out.push_back({seq, key, value_offset, tomb ? Value(TOMB) : Value(r.bytes(value_length))});
    }
    return out;
}

/// One entry of a hint file: where a merged value is, without the value itself.
struct Hint {
    u64 seq;
    std::string key;
    i64 value_offset, value_length;
};
inline std::string encode_hint(const Hint& h) {
    return with_crc(le_bytes(h.seq, 8) + le_bytes(h.key.size(), 2) + le_bytes(h.value_offset, 8) +
                    le_bytes(h.value_length, 4) + h.key);
}
/// Every entry of a hint file, up to the first bad one.
inline std::vector<Hint> scan_hints(std::string_view data) {
    std::vector<Hint> out;
    Reader r{data};
    while (r.has(HINT_HEAD)) {
        const std::size_t start = r.pos;
        const u64 crc = r.integer(4), seq = r.integer(8), key_length = r.integer(2);
        const i64 value_offset = r.integer(8), value_length = r.integer(4);
        if (!r.has(key_length) || crc32(data.substr(start + 4, HINT_HEAD - 4 + key_length)) != crc) break;
        out.push_back({seq, std::string(r.bytes(key_length)), value_offset, value_length});
    }
    return out;
}

// ---------------------------------------------------------------- no index at all

/// put() appends; get() scans everything. Correct, and O(n) per read.
class SimplestDB {
  public:
    explicit SimplestDB(Disk& disk, std::string file = "simple.log") : disk(disk), file(std::move(file)) {
        if (!disk.exists(this->file)) disk.create(this->file);
    }
    void put(const std::string& key, const Value& value) { disk.append(file, encode_record(++seq, key, value)); }
    Value get(const std::string& key) {
        Value found;
        for (const LogRecord& r : scan_records(disk.read_all(file)))
            if (r.key == key) found = r.value;  // keep the LAST value: later records win
        return found;
    }

    Disk& disk;
    std::string file;
    u64 seq = 0;
};

// ---------------------------------------------------------------- a hash index in memory: Bitcask

struct LogKVOptions {
    i64 max_file_bytes = 64 * 1024;  ///< start a new file at this size
    bool sync = true;                ///< fsync after every write
    double merge_ratio = 0;          ///< merge when a larger share of the bytes is dead; 0 = only by hand
};

/// Names that start with an underscore are internal steps, not part of the engine's interface.
class LogKV {
  public:
    explicit LogKV(Disk& disk, LogKVOptions options = {}) : disk(disk), opt(options) { _recover(); }

    // ---- writes
    void put(const std::string& key, const std::string& value) { _append(key, value); }
    void erase(const std::string& key) {
        if (keydir.contains(key)) _append(key, TOMB);
    }

    // ---- reads
    Value get(const std::string& key) {
        const auto e = keydir.find(key);
        if (e == keydir.end()) return std::nullopt;  // absent keys cost ZERO disk reads
        const Location& at = e->second;
        return disk.read(at.file, at.offset, at.length);  // exactly one I/O
    }

    // ---- sizes
    std::vector<std::string> data_files() {
        std::vector<std::string> names = disk.list();
        std::erase_if(names, [](const std::string& n) { return !n.ends_with(".bitcask"); });
        return names;
    }
    i64 disk_bytes() {
        i64 n = 0;
        for (const std::string& name : data_files()) n += disk.size(name);
        return n;
    }
    i64 live_bytes() const {
        i64 n = 0;
        for (const auto& [key, at] : keydir) n += RECORD_HEAD + std::ssize(key) + at.length;
        return n;
    }
    double dead_fraction() const {
        return total_now_ ? 1 - static_cast<double>(live_now_) / static_cast<double>(total_now_) : 0.0;
    }

    /// Rewrite the live records of every immutable file into fresh files + hint files.
    /// Order matters for crash safety: new files are fsynced and the directory synced BEFORE any
    /// old file is deleted; seq numbers resolve duplicates if we die in between.
    void merge() {
        _roll();
        std::vector<std::string> old = data_files();
        std::erase(old, active);
        std::vector<std::pair<std::string, Location>> live(keydir.begin(), keydir.end());
        std::sort(live.begin(), live.end(), [](const auto& a, const auto& b) { return a.second.seq < b.second.seq; });

        std::string out, hint;
        i64 written = 0;
        for (auto& [key, at] : live) {
            if (out.empty() || disk.size(out) >= opt.max_file_bytes) {
                if (!out.empty()) disk.fsync(out), disk.fsync(hint);
                out = f("data-{:06d}.bitcask", next_id++), hint = _hint_of(out);
                disk.create(out);
                disk.create(hint);
            }
            const std::string record = encode_record(at.seq, key, disk.read(at.file, at.offset, at.length));
            at.file = out;
            at.offset = disk.append(out, record) + RECORD_HEAD + std::ssize(key);
            disk.append(hint, encode_hint({at.seq, key, at.offset, at.length}));
            written += std::ssize(record);
        }
        if (!out.empty()) disk.fsync(out), disk.fsync(hint);
        disk.sync_dir();
        for (const auto& [key, at] : live) keydir[key] = at;
        for (const std::string& name : old) {
            total_now_ -= disk.size(name);
            disk.remove(name);
            disk.remove(_hint_of(name));
        }
        disk.sync_dir();
        ++merges;
        merge_written += written;
        total_now_ += written;
    }

    struct Location {
        std::string file;
        i64 offset = 0, length = 0;  ///< of the value
        u64 seq = 0;
    };
    struct Recovery {
        i64 files = 0, keys = 0, torn_bytes = 0;
    };

    Disk& disk;
    LogKVOptions opt;
    Dict<std::string, Location> keydir;  ///< where the latest value of every key lives
    u64 seq = 0;
    int next_id = 1;
    std::string active;  ///< the one file that still grows
    i64 user_bytes = 0;  ///< key + value bytes the application asked to write
    i64 merges = 0, merge_written = 0;
    Recovery recovery;

  private:
    void _append(const std::string& key, const Value& value) {
        const std::string record = encode_record(++seq, key, value);
        const i64 offset = disk.append(active, record);
        if (opt.sync) disk.fsync(active);
        user_bytes += std::ssize(key) + value_bytes(value);
        total_now_ += std::ssize(record);
        if (const auto old = keydir.find(key); old != keydir.end()) {
            live_now_ -= RECORD_HEAD + std::ssize(key) + old->second.length;
            keydir.erase(old);
        }
        if (value) {
            keydir[key] = {active, offset + RECORD_HEAD + std::ssize(key), std::ssize(*value), seq};
            live_now_ += std::ssize(record);
        }
        if (disk.size(active) >= opt.max_file_bytes) _roll();
        if (opt.merge_ratio > 0 && dead_fraction() > opt.merge_ratio) merge();
    }

    /// Close the active file for good and start a new one.
    void _roll() {
        if (!active.empty()) disk.fsync(active);
        active = f("data-{:06d}.bitcask", next_id++);
        disk.create(active);
        disk.sync_dir();
    }
    static std::string _hint_of(const std::string& data_file) { return replace_all(data_file, ".bitcask", ".hint"); }

    /// Rebuild the keydir: from the hint file where a merge left one, else from the records.
    void _recover() {
        struct Newest {
            Location at;
            bool deleted = false;
        };
        Dict<std::string, Newest> newest;  // per key: its record with the highest sequence number
        const auto found = [&](const std::string& key, const Location& at, bool deleted) {
            const auto it = newest.find(key);
            if (it == newest.end() || it->second.at.seq < at.seq) newest[key] = {at, deleted};
        };
        for (const std::string& file : data_files()) {
            ++recovery.files;
            next_id = std::max(next_id, std::stoi(file.substr(5, 6)) + 1);
            if (const std::string hint = _hint_of(file); disk.exists(hint)) {
                for (const Hint& h : scan_hints(disk.read_all(hint)))  // a merge leaves no tombstones
                    found(h.key, {file, h.value_offset, h.value_length, h.seq}, false);
                continue;
            }
            const std::string data = disk.read_all(file);
            i64 end = 0;
            for (const LogRecord& r : scan_records(data)) {
                found(r.key, {file, r.value_offset, value_bytes(r.value), r.seq}, r.value == TOMB);
                end = r.end();
            }
            recovery.torn_bytes += std::ssize(data) - end;
        }
        for (const auto& [key, last] : newest) {
            seq = std::max(seq, last.at.seq);
            if (!last.deleted) keydir[key] = last.at;
        }
        recovery.keys = keydir.size();
        live_now_ = live_bytes(), total_now_ = disk_bytes();
        _roll();  // always start a fresh active file: never append after a torn tail
    }

    i64 live_now_ = 0, total_now_ = 0;  // live_bytes() and disk_bytes(), kept up to date write by write
};

}  // namespace storage_engines
