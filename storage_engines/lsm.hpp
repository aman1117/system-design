#pragma once
/// @file
/// An LSM-tree (log-structured merge-tree) from scratch: the engine behind Bigtable, LevelDB,
/// RocksDB, Cassandra and ScyllaDB.
///
/// Key idea: never update in place. A write is appended to a write-ahead log (WAL) and inserted into
/// a sorted in-memory table (the memtable). When the memtable is full it is frozen (immutable) and
/// written out sequentially as a sorted, immutable file (an SSTable). Background compaction
/// merge-sorts SSTables to bound how many files a read has to look at, keeping only the newest
/// version of each key and dropping deletes (tombstones) once nothing older can exist below them.
/// Writes become sequential I/O; reads pay by checking several places, which bloom filters (one per
/// SSTable) and a sparse index (one key per block) make cheap.
///
/// What is in here (every piece is the real mechanism, small):
///     WAL            CRC32-framed records, fsync policy (always / every N writes / never),
///                    torn-tail detection on replay
///     memtable       a std::map (sorted by key) and its size in bytes
///     SSTable        data blocks (each with a CRC) + sparse index (first key per block) + bloom
///                    filter + fixed footer; opened by reading the footer, index and filter, and
///                    one block to learn the largest key
///     MANIFEST       the list of live SSTables, swapped atomically (write tmp, fsync, rename,
///                    fsync dir); recovery = load manifest + replay WALs newer than it
///     compaction     "leveled" (LevelDB/RocksDB: L0 -> L1 -> ... each level 10x the previous,
///                    non-overlapping files) or "tiered" (Cassandra STCS: merge T similar-size runs)
///     Stats          write amplification, read I/Os per get, bloom skips, space on disk
///
///     ./run storage_engines/lsm

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "common/json.hpp"
#include "common/text.hpp"
#include "storage_engines/bloom.hpp"
#include "storage_engines/disk.hpp"

namespace storage_engines {

struct Stats {
    i64 user_bytes = 0;     ///< key + value bytes the application asked to write
    i64 wal_bytes = 0;      ///< bytes appended to the write-ahead log
    i64 flush_bytes = 0;    ///< SSTable bytes written by memtable flushes
    i64 compact_write = 0;  ///< SSTable bytes written by compactions
    i64 compact_read = 0;
    i64 flushes = 0, compactions = 0;
    i64 gets = 0;
    i64 files_probed = 0;     ///< SSTables whose bloom filter was consulted
    i64 bloom_skips = 0;      ///< ... and said "definitely not here"
    i64 bloom_false_pos = 0;  ///< bloom said maybe, block read, key absent
    i64 blocks_read = 0;      ///< data-block reads = random I/Os on a cold cache
    i64 tombstones_dropped = 0;

    double write_amp(bool include_wal = true) const {
        const i64 device = flush_bytes + compact_write + (include_wal ? wal_bytes : 0);
        return static_cast<double>(device) / static_cast<double>(std::max<i64>(1, user_bytes));
    }
};

// ---------------------------------------------------------------- the write-ahead log

enum Op { PUT = 1, DEL = 2 };

struct WalRecord {
    int op;
    std::string key, value;
};
struct WalContents {
    std::vector<WalRecord> records;
    i64 valid_bytes = 0;
};

/// crc32 of the payload (4 bytes) | payload length (4) | payload = op (1), key length (4), key, value.
inline std::string encode_wal_record(int op, const std::string& key, const std::string& value) {
    const std::string payload = le_bytes(op, 1) + le_bytes(key.size(), 4) + key + value;
    return le_bytes(crc32(payload), 4) + le_bytes(payload.size(), 4) + payload;
}

/// Parse WAL bytes [crc32(payload), length][op, key length, key, value] into records.
/// Stops at the first short or CRC-mismatched record (a torn tail): nothing after it is trusted.
/// Also returns how many bytes were valid, so that recovery can cut the file to that prefix.
/// README section 5; graded by storage_check section 4 ("torn WAL tails detected by CRC",
/// "recover == all acked writes") and the LSM == dict lines that replay the WAL on reopen.
inline WalContents decode_wal(std::string_view data) {
    WalContents out;
    Reader r{data};
    while (r.has(8)) {
        const u64 crc = r.integer(4), length = r.integer(4);
        if (length < 5 || !r.has(length)) break;  // too short; "< 5" also stops at a tail of zeros, whose CRC is 0
        const std::string_view payload = r.bytes(length);
        if (crc32(payload) != crc) break;  // torn or garbage tail: everything after it is untrustworthy
        Reader p{payload};
        const int op = static_cast<int>(p.integer(1));
        const std::string key(p.bytes(p.integer(4)));
        out.records.push_back({op, key, std::string(payload.substr(p.pos))});
        out.valid_bytes = r.pos;
    }
    return out;
}

// ---------------------------------------------------------------- SSTables: sorted, immutable files

struct Entry {
    std::string key;
    Value value;  ///< TOMB if the key was deleted
};
inline constexpr i64 ENTRY_HEAD = 6;  ///< key length (2 bytes), value length (4)
/// Offset and length of the index and of the bloom filter, entry count (8 bytes each), MAGIC (4).
inline constexpr i64 FOOTER_BYTES = 44;
inline constexpr u32 MAGIC = 0x5354424C;

inline std::string encode_entry(const Entry& e) {
    return le_bytes(e.key.size(), 2) + le_bytes(e.value ? e.value->size() : TOMB_LEN, 4) + e.key + e.value.value_or("");
}
inline std::vector<Entry> decode_block(std::string_view block) {
    std::vector<Entry> out;
    Reader r{block};
    while (r.pos < block.size()) {
        const u64 key_length = r.integer(2), value_length = r.integer(4);
        Entry e{std::string(r.bytes(key_length)), TOMB};
        if (value_length != TOMB_LEN) e.value = std::string(r.bytes(value_length));
        out.push_back(std::move(e));
    }
    return out;
}

/// A sorted sequence of entries, read lazily: call it for the next one; an empty result is the end.
using Stream = std::function<std::optional<Entry>()>;

/// The k-way merge behind compactions and range scans. `sources` are sorted streams, newest first;
/// visit(entry) is called once per key, in key order, with the newest version of that key.
template <class Visit>
void merge_newest(const std::vector<Stream>& sources, Visit visit) {
    struct Head {
        Entry entry;
        std::size_t source;
        bool operator<(const Head& o) const {  // the queue serves the largest: smallest key, then newest source
            return std::tie(o.entry.key, o.source) < std::tie(entry.key, source);
        }
    };
    std::priority_queue<Head> heads;  // the next entry of every stream
    const auto advance = [&](std::size_t s) {
        if (std::optional<Entry> e = sources[s]()) heads.push({std::move(*e), s});
    };
    for (std::size_t s = 0; s < sources.size(); ++s) advance(s);
    std::optional<std::string> last;
    while (!heads.empty()) {
        const Head h = heads.top();
        heads.pop();
        advance(h.source);
        if (h.entry.key == last) continue;  // an older version of the key just visited
        last = h.entry.key;
        visit(h.entry);
    }
}

struct BlockRef {
    std::string first_key;
    i64 offset = 0, length = 0;  ///< where the block is in the file; 4 bytes of CRC follow it
};
struct Lookup {
    bool found = false;
    Value value;
};

/// In-memory handle of an immutable sorted file: index + bloom live in RAM, blocks on disk.
class SSTable {
  public:
    bool overlaps(const std::string& lo, const std::string& hi) const { return min_key <= hi && lo <= max_key; }

    std::vector<Entry> read_block(Disk& disk, std::size_t i) const {
        const std::string raw = disk.read(name, index[i].offset, index[i].length + 4);
        const std::string_view body = std::string_view(raw).substr(0, index[i].length);
        if (le_bytes(crc32(body), 4) != raw.substr(body.size()))
            throw std::runtime_error(f("{}: block {} checksum mismatch", name, i));
        return decode_block(body);
    }

    /// Point lookup in this file; a tombstone counts as found (its value is TOMB).
    /// Order: min/max key range -> bloom filter -> _block_of(key) -> read ONE block (CRC check).
    /// Must count stats.files_probed, bloom_skips, blocks_read, bloom_false_pos exactly as named.
    /// README sections 6 and 8; graded by storage_check section 3 (leveled/tiered == dict, the
    /// tombstone negative control) and sections 4 and 7 (recovery and real-file reads).
    Lookup get(Disk& disk, const std::string& key, Stats& stats) const {
        if (key < min_key || key > max_key) return {};
        ++stats.files_probed;
        if (bloom && !bloom->might_contain(key)) {
            ++stats.bloom_skips;
            return {};
        }
        ++stats.blocks_read;
        for (const Entry& e : read_block(disk, _block_of(key)))
            if (e.key == key) return {true, e.value};
        ++stats.bloom_false_pos;
        return {};
    }

    /// The entries with lo <= key (<= hi, if given), reading one block at a time. The table must
    /// live longer than the stream.
    Stream items(Disk& disk, const std::string& lo = "", const std::optional<std::string>& hi = {}) const {
        return [this, &disk, lo, hi, next = _block_of(lo), block = std::vector<Entry>(),
                i = std::size_t{0}]() mutable -> std::optional<Entry> {
            for (;; ++i) {
                if (i == block.size()) {
                    if (next == index.size() || (hi && index[next].first_key > *hi)) return std::nullopt;
                    block = read_block(disk, next++);
                    i = 0;
                }
                if (hi && block[i].key > *hi) return std::nullopt;
                if (block[i].key >= lo) return std::move(block[i++]);
            }
        };
    }

    std::string name;
    std::vector<BlockRef> index;       ///< the sparse index: one entry per block
    std::optional<BloomFilter> bloom;  ///< none: every lookup has to read a block
    i64 count = 0, size = 0;           ///< entries, bytes on disk
    std::string min_key, max_key;
    int tier = 0;  ///< tiered compaction: how often its data was merged

  private:
    /// The only block that can hold `key`: the last one that starts at or before it.
    std::size_t _block_of(const std::string& key) const {
        const auto after = std::upper_bound(index.begin(), index.end(), key,
                                            [](const std::string& k, const BlockRef& b) { return k < b.first_key; });
        return after == index.begin() ? 0 : after - index.begin() - 1;
    }
};
/// One sorted run of a tree, or all files of a level.
using Run = std::vector<SSTable>;

/// Write sorted entries to a new file. The data is fsynced before anything refers to the file.
inline SSTable write_sstable(Disk& disk, const std::string& name, const std::vector<Entry>& entries, i64 block_size,
                             double bloom_bits, int tier = 0) {
    disk.create(name);
    SSTable t;
    t.name = name, t.tier = tier, t.count = std::ssize(entries);
    std::string block, first_key;
    i64 offset = 0;
    const auto emit = [&] {
        disk.append(name, block + le_bytes(crc32(block), 4));
        t.index.push_back({first_key, offset, std::ssize(block)});
        offset += std::ssize(block) + 4;
        block.clear();
    };
    if (bloom_bits > 0) t.bloom = BloomFilter::for_capacity(t.count, bloom_bits);
    for (const Entry& e : entries) {
        if (block.empty()) first_key = e.key;
        block += encode_entry(e);
        if (std::ssize(block) >= block_size) emit();
        if (t.bloom) t.bloom->add(e.key);
    }
    if (!block.empty()) emit();

    std::string index;
    for (const BlockRef& b : t.index)
        index += le_bytes(b.first_key.size(), 2) + le_bytes(b.offset, 8) + le_bytes(b.length, 4) + b.first_key;
    const std::string bloom = t.bloom ? t.bloom->to_bytes() : "";
    const std::string footer = le_bytes(offset, 8) + le_bytes(index.size(), 8) + le_bytes(offset + index.size(), 8) +
                               le_bytes(bloom.size(), 8) + le_bytes(t.count, 8) + le_bytes(MAGIC, 4);
    disk.append(name, index + bloom + footer);
    disk.fsync(name);
    t.size = offset + std::ssize(index + bloom + footer);
    if (!entries.empty()) t.min_key = entries.front().key, t.max_key = entries.back().key;
    return t;
}

/// Read the footer (at a fixed distance from the end), then the index and the bloom filter it
/// points to, and the last block to learn the largest key.
inline SSTable open_sstable(Disk& disk, const std::string& name, int tier = 0) {
    SSTable t;
    t.name = name, t.tier = tier, t.size = disk.size(name);
    const std::string footer = t.size >= FOOTER_BYTES ? disk.read(name, t.size - FOOTER_BYTES, FOOTER_BYTES) : "";
    if (!footer.ends_with(le_bytes(MAGIC, 4))) throw std::runtime_error(name + ": bad footer");
    Reader foot{footer};
    const i64 index_at = foot.integer(8), index_length = foot.integer(8);
    const i64 bloom_at = foot.integer(8), bloom_length = foot.integer(8);
    t.count = foot.integer(8);
    const std::string index = disk.read(name, index_at, index_length);
    Reader r{index};
    while (r.pos < index.size()) {
        const u64 key_length = r.integer(2);
        BlockRef b;
        b.offset = r.integer(8), b.length = r.integer(4);
        b.first_key = std::string(r.bytes(key_length));
        t.index.push_back(b);
    }
    if (bloom_length > 0) t.bloom = BloomFilter::from_bytes(disk.read(name, bloom_at, bloom_length));
    if (!t.index.empty()) {
        t.min_key = t.index.front().first_key;
        t.max_key = t.read_block(disk, t.index.size() - 1).back().key;
    }
    return t;
}

// ---------------------------------------------------------------- the tree

struct LSMOptions {
    i64 memtable_bytes = 4096;           ///< flush the memtable at this size (RocksDB: 64 MB)
    i64 block_size = 512;                ///< bytes per data block (RocksDB: 4 KB)
    double bloom_bits = 10;              ///< bloom filter bits per key; 0 = no filters
    std::string compaction = "leveled";  ///< or "tiered"
    std::size_t l0_trigger = 4;          ///< leveled: merge L0 into L1 at this many files
    i64 level_base_bytes = 0;            ///< leveled: budget of L1; 0 = four memtables
    i64 fanout = 10;                     ///< leveled: every level may be this many times larger than the one above
    std::size_t tier_size = 4;           ///< tiered: merge this many runs of the same tier
    std::string sync = "always";         ///< when to fsync the WAL: "always", "every:N" writes, "never"
    bool use_wal = true;
    bool drop_tombstones_anywhere = false;  ///< a deliberate bug, for the checks
};

/// Names that start with an underscore are internal steps, not part of the engine's interface.
class LSMTree {
  public:
    explicit LSMTree(Disk& disk, LSMOptions options = {}) : disk(disk), opt(std::move(options)) {
        if (opt.compaction != "leveled" && opt.compaction != "tiered")
            throw std::invalid_argument("unknown compaction policy " + opt.compaction);
        if (opt.level_base_bytes == 0) opt.level_base_bytes = 4 * opt.memtable_bytes;
        sync_every = opt.sync == "always" ? 1 : opt.sync == "never" ? 0 : std::stoll(split(opt.sync, ":").at(1));
        _recover();
    }

    // ---- write path
    void put(const std::string& key, const std::string& value) { _write(PUT, key, value); }
    void erase(const std::string& key) { _write(DEL, key, TOMB); }

    /// Freeze the memtable, start a new WAL, write the frozen table as the newest L0 SSTable, commit
    /// the manifest, then delete the old WALs (only now are they unnecessary); compact if needed.
    /// An empty memtable needs no flush, except at start-up, when there is no WAL yet.
    /// README sections 5 and 6; graded by storage_check section 3 (== dict), section 4 (a crash
    /// between any two of these steps loses nothing) and section 7.
    void flush() {
        if (mem.empty() && !wal_name.empty()) return;
        const Memtable immutable = std::exchange(mem, {});
        mem_size = 0;
        const std::vector<std::string> old_wals = _files_named("wal-");
        _new_wal();
        if (!immutable.empty()) {
            std::vector<Entry> entries;
            for (const auto& [key, value] : immutable) entries.push_back({key, value});
            const SSTable t = write_sstable(disk, _file_name("sst", "sst"), entries, opt.block_size, opt.bloom_bits);
            stats.flush_bytes += t.size;
            ++stats.flushes;
            levels[0].insert(levels[0].begin(), t);
        }
        _commit_manifest();
        for (const std::string& wal : old_wals) disk.remove(wal);
        while (opt.compaction == "tiered" ? _tiered_step() : _leveled_step()) continue;
    }

    // ---- read path
    struct Step {
        std::string where, what;
    };
    struct Explained {
        Value value;  ///< TOMB if the key is absent or deleted
        std::vector<Step> steps;
    };
    Value get(const std::string& key) { return get_explained(key).value; }

    /// The value and the places looked at: the memtable, then L0 newest-first, then one file per
    /// deeper level. Stops at the first hit; a tombstone hit means "deleted".
    Explained get_explained(const std::string& key) {
        ++stats.gets;
        const auto in_memory = mem.find(key);
        if (in_memory != mem.end()) return {in_memory->second, {{"memtable", "hit"}}};
        Explained out{TOMB, {{"memtable", "miss"}}};
        for (std::size_t level = 0; level < levels.size(); ++level)
            for (const SSTable* t : _candidates(level, key)) {
                const Stats before = stats;
                const Lookup result = t->get(disk, key, stats);
                std::string what =
                    result.found ? "bloom: maybe -> 1 block read -> hit" : "bloom: maybe -> 1 block read -> absent";
                if (stats.files_probed == before.files_probed) what = "key outside [min,max]";
                else if (stats.bloom_skips > before.bloom_skips) what = "bloom: no";
                out.steps.push_back({f("L{} {}", level, t->name), what});
                if (result.found) {
                    out.value = result.value;
                    return out;
                }
            }
        return out;
    }

    /// All live (key, value) with lo <= key <= hi, merging every source, newest wins.
    std::vector<std::pair<std::string, std::string>> scan(const std::string& lo, const std::string& hi) {
        std::vector<Stream> sources;
        sources.push_back([this, &hi, it = mem.lower_bound(lo)]() mutable -> std::optional<Entry> {
            if (it == mem.end() || it->first > hi) return std::nullopt;
            const auto& [key, value] = *it++;
            return Entry{key, value};
        });
        for (const Run& level : levels)
            for (const SSTable& t : level)  // one source per file: L0 files overlap, the newer one must win
                if (t.overlaps(lo, hi)) sources.push_back(t.items(disk, lo, hi));
        std::vector<std::pair<std::string, std::string>> out;
        merge_newest(sources, [&](const Entry& e) {
            if (e.value != TOMB) out.emplace_back(e.key, *e.value);
        });
        return out;
    }

    // ---- sizes
    i64 disk_bytes() const {
        i64 n = 0;
        for (const Run& level : levels) n += _bytes(level);
        return n;
    }
    /// (files, bytes) of every level.
    std::vector<std::pair<i64, i64>> shape() const {
        std::vector<std::pair<i64, i64>> out;
        for (const Run& level : levels) out.emplace_back(std::ssize(level), _bytes(level));
        return out;
    }
    /// The size at which level 1, 2, ... overflows into the next one.
    i64 level_limit(std::size_t level) const {
        i64 limit = opt.level_base_bytes;
        for (std::size_t i = 1; i < level; ++i) limit *= opt.fanout;
        return limit;
    }

    using Memtable = std::map<std::string, Value>;
    struct Recovery {
        i64 replayed = 0, torn_bytes = 0;
    };

    Disk& disk;
    LSMOptions opt;
    Stats stats;
    Memtable mem;
    i64 mem_size = 0;
    std::vector<Run> levels{1};  ///< levels[0]: newest file first; deeper levels: sorted by key, no overlap
    std::string wal_name;
    i64 sync_every = 1;  ///< fsync the WAL after this many writes; 0 = never
    i64 unsynced = 0;    ///< writes in the WAL that no fsync has covered yet
    Recovery recovery;

  private:
    void _write(Op op, const std::string& key, const Value& value) {
        stats.user_bytes += std::ssize(key) + value_bytes(value);
        if (opt.use_wal) {
            const std::string record = encode_wal_record(op, key, value.value_or(""));
            disk.append(wal_name, record);
            stats.wal_bytes += std::ssize(record);
            ++unsynced;
            if (sync_every > 0 && unsynced >= sync_every) {
                disk.fsync(wal_name);  // the write is durable (acked) only after this
                unsynced = 0;
            }
        }
        _mem_insert(key, value);
        if (mem_size >= opt.memtable_bytes) flush();
    }

    void _mem_insert(const std::string& key, const Value& value) {
        const auto [it, is_new] = mem.try_emplace(key);
        if (is_new) mem_size += std::ssize(key) + 8;
        mem_size += value_bytes(value) - value_bytes(it->second);
        it->second = value;
    }

    void _new_wal() {
        log_number = next_file;
        wal_name = _file_name("wal", "log");
        if (opt.use_wal) {
            disk.create(wal_name);
            disk.sync_dir();  // the new log must survive a crash before we ack into it
        }
        unsynced = 0;
    }

    std::string _file_name(const std::string& kind, const std::string& extension) {
        return f("{}-{:06d}.{}", kind, next_file++, extension);
    }
    std::vector<std::string> _files_named(const std::string& prefix) {
        std::vector<std::string> names = disk.list();
        std::erase_if(names, [&](const std::string& n) { return !n.starts_with(prefix); });
        return names;
    }

    /// Publish the current set of SSTables: a crash leaves the old list or the new one, never a mix.
    void _commit_manifest() {
        Json lists = Json::array();
        std::set<std::string> live;
        for (const Run& level : levels) {
            Json files = Json::array();
            for (const SSTable& t : level) files.push_back(Json::array({t.name, t.tier})), live.insert(t.name);
            lists.push_back(files);
        }
        const Json state = Json::object({{"next_file", next_file}, {"log_number", log_number}, {"levels", lists}});
        disk.create("MANIFEST.tmp");
        disk.append("MANIFEST.tmp", with_crc(state.dump()));
        disk.fsync("MANIFEST.tmp");
        disk.rename("MANIFEST.tmp", "MANIFEST");  // atomic switch to the new version
        disk.sync_dir();
        for (const std::string& name : _files_named("sst-"))
            if (!live.count(name)) disk.remove(name);
    }

    // ---- compaction: each step does one merge and says whether it found work
    bool _leveled_step() {
        if (levels[0].size() >= opt.l0_trigger) {
            _compact(0, levels[0]);
            return true;
        }
        for (std::size_t level = 1; level < levels.size(); ++level) {
            const Run& files = levels[level];
            if (_bytes(files) <= level_limit(level)) continue;
            // Round-robin: the first file behind the one that was moved down last time.
            std::string& moved = compacted_up_to[level];
            auto pick = std::find_if(files.begin(), files.end(), [&](const SSTable& t) { return t.min_key > moved; });
            if (pick == files.end()) pick = files.begin();
            moved = pick->max_key;
            _compact(level, {*pick});
            return true;
        }
        return false;
    }

    /// Merge `inputs`, files of `level`, into the overlapping files of the next level. (Passed by
    /// value: they are copied out of the level that this function changes.)
    void _compact(std::size_t level, const Run inputs) {
        const std::size_t target = level + 1;
        if (levels.size() == target) levels.emplace_back();
        std::string lo = inputs[0].min_key, hi = inputs[0].max_key;
        for (const SSTable& t : inputs) lo = std::min(lo, t.min_key), hi = std::max(hi, t.max_key);

        // Newer sources first: L0 already is in that order, and a level is newer than the one below.
        Run sources = inputs, untouched;
        for (const SSTable& t : levels[target]) (t.overlaps(lo, hi) ? sources : untouched).push_back(t);
        std::vector<const SSTable*> deeper;
        for (std::size_t i = target + 1; i < levels.size(); ++i)
            for (const SSTable& t : levels[i]) deeper.push_back(&t);
        for (SSTable& t : _merge_write(sources, deeper)) untouched.push_back(std::move(t));
        std::sort(untouched.begin(), untouched.end(),
                  [](const SSTable& a, const SSTable& b) { return a.min_key < b.min_key; });
        levels[target] = std::move(untouched);
        std::erase_if(levels[level], [&](const SSTable& t) {
            return std::any_of(inputs.begin(), inputs.end(), [&](const SSTable& in) { return in.name == t.name; });
        });
        ++stats.compactions;
        _commit_manifest();
    }

    bool _tiered_step() {
        Run& runs = levels[0];  // newest first, so runs of the same tier are neighbours
        for (std::size_t i = 0, end = 0; i < runs.size(); i = end) {
            while (end < runs.size() && runs[end].tier == runs[i].tier) ++end;
            if (end - i < opt.tier_size) continue;
            const auto last = runs.begin() + end, first = last - opt.tier_size;
            const Run group(first, last);  // the oldest T runs of this tier
            std::vector<const SSTable*> older;
            for (auto t = last; t != runs.end(); ++t) older.push_back(&*t);
            const Run merged = _merge_write(group, older, group[0].tier + 1);
            runs.insert(runs.erase(first, last), merged.begin(), merged.end());
            ++stats.compactions;
            _commit_manifest();
            return true;
        }
        return false;
    }

    /// Merge `sources` (newest first) into new files: the newest version of a key wins, and a
    /// tombstone is dropped only if no `older` file could hold its key.
    Run _merge_write(const Run& sources, const std::vector<const SSTable*>& older, int tier = 0) {
        std::vector<Stream> streams;
        for (const SSTable& t : sources) {
            stats.compact_read += t.size;
            streams.push_back(t.items(disk));
        }
        const auto may_exist_below = [&](const std::string& key) {
            return std::any_of(older.begin(), older.end(), [&](const SSTable* t) { return t->overlaps(key, key); });
        };
        Run out;
        std::vector<Entry> batch;
        i64 batch_bytes = 0;
        const auto write_batch = [&] {
            out.push_back(write_sstable(disk, _file_name("sst", "sst"), batch, opt.block_size, opt.bloom_bits, tier));
            stats.compact_write += out.back().size;
            batch.clear();
            batch_bytes = 0;
        };
        merge_newest(streams, [&](const Entry& e) {
            if (e.value == TOMB && (opt.drop_tombstones_anywhere || !may_exist_below(e.key))) {
                ++stats.tombstones_dropped;
                return;  // safe: nothing older can exist below
            }
            batch.push_back(e);
            batch_bytes += ENTRY_HEAD + std::ssize(e.key) + value_bytes(e.value);
            // Leveled: many small files, so that a later compaction can move just one of them.
            if (batch_bytes >= opt.memtable_bytes && opt.compaction == "leveled") write_batch();
        });
        if (!batch.empty()) write_batch();
        return out;
    }

    /// The files of a level that a get has to ask: all of L0 (they overlap), at most one below.
    std::vector<const SSTable*> _candidates(std::size_t level, const std::string& key) const {
        const Run& files = levels[level];
        std::vector<const SSTable*> out;
        if (level == 0) {
            for (const SSTable& t : files) out.push_back(&t);
            return out;
        }
        const auto after = std::upper_bound(files.begin(), files.end(), key,
                                            [](const std::string& k, const SSTable& t) { return k < t.min_key; });
        if (after != files.begin() && std::prev(after)->max_key >= key) out.push_back(&*std::prev(after));
        return out;
    }

    static i64 _bytes(const Run& files) {
        i64 n = 0;
        for (const SSTable& t : files) n += t.size;
        return n;
    }

    /// Load the manifest, replay every WAL that is newer than it, then flush.
    void _recover() {
        if (disk.exists("MANIFEST")) {
            const std::string raw = disk.read_all("MANIFEST"), body = raw.substr(std::min<std::size_t>(4, raw.size()));
            if (with_crc(body) != raw) throw std::runtime_error("MANIFEST corrupt");
            const Json state = Json::parse(body);
            next_file = state["next_file"].integer(), log_number = state["log_number"].integer();
            levels.clear();
            for (const Json& files : state["levels"].items()) {
                Run& level = levels.emplace_back();
                for (const Json& t : files.items())
                    level.push_back(open_sstable(disk, t[0].str(), static_cast<int>(t[1].integer())));
            }
        }
        for (const std::string& name : _files_named("wal-")) {
            const i64 number = std::stoll(name.substr(4, 6));
            if (number < log_number) continue;  // its writes are in an SSTable of the manifest
            const std::string data = disk.read_all(name);
            const WalContents wal = decode_wal(data);
            recovery.torn_bytes += std::ssize(data) - wal.valid_bytes;
            recovery.replayed += std::ssize(wal.records);
            for (const WalRecord& r : wal.records) _mem_insert(r.key, r.op == DEL ? Value(TOMB) : Value(r.value));
            next_file = std::max(next_file, number + 1);
        }
        // Start a fresh WAL and flush what we replayed: never append after a torn tail.
        flush();
    }

    i64 next_file = 1;                                   // number of the next file, WAL or SSTable
    i64 log_number = 0;                                  // WALs below this number are already in SSTables
    std::map<std::size_t, std::string> compacted_up_to;  // per level: the last key moved down (round-robin)
};

}  // namespace storage_engines
