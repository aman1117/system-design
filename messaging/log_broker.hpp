#pragma once
/// @file
/// A Kafka-like log broker, built from scratch: one partition is an append-only log split into
/// segments; retention deletes whole old segments; compaction keeps the latest record per key; a
/// producer maps keys to partitions with Kafka's own murmur2 hash; an idempotent producer's
/// (producer id, sequence number) lets the broker drop retried duplicates; and a replicated
/// partition has a leader, followers, an in-sync replica set (ISR), a high watermark and leader
/// epochs, so you can watch acks=1 lose acknowledged writes and acks=all + min.insync.replicas not.
///
/// The key idea: a log is the simplest storage structure there is (append at the end, read from an
/// offset), and almost every guarantee Kafka gives is a statement about *which prefix* of that log
/// is safe: the high watermark is the prefix every in-sync replica has, so a consumer only reads
/// below it and a newly elected leader always has it.
///
/// log_broker.cpp shows it at work, kafka_visual.cpp walks through it step by step, and
/// messaging_check.cpp tests it against brute force.
///
///     ./run messaging/log_broker

#include <algorithm>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"

namespace messaging {

using namespace lab;

// ---------------------------------------------------------------- partitioning: key -> partition

/// Kafka's murmur2 (org.apache.kafka.common.utils.Utils.murmur2), as a signed 32-bit integer.
inline i32 murmur2(std::string_view data) {
    constexpr u32 m = 0x5BD1E995;
    const auto byte = [&](std::size_t i) { return static_cast<u32>(static_cast<unsigned char>(data[i])); };
    const std::size_t rest = data.size() % 4, whole = data.size() - rest;
    u32 h = 0x9747B28Cu ^ static_cast<u32>(data.size());
    for (std::size_t i = 0; i < whole; i += 4) {  // mix in four bytes at a time
        u32 k = byte(i) | (byte(i + 1) << 8) | (byte(i + 2) << 16) | (byte(i + 3) << 24);
        k *= m;
        k ^= k >> 24;
        k *= m;
        h = (h * m) ^ k;
    }
    if (rest == 3) h ^= byte(whole + 2) << 16;  // then the last 1 to 3 bytes
    if (rest >= 2) h ^= byte(whole + 1) << 8;
    if (rest >= 1) h = (h ^ byte(whole)) * m;
    h ^= h >> 13;
    h *= m;
    h ^= h >> 15;
    return static_cast<i32>(h);
}

/// Same key -> same partition -> per-key order. This is Kafka's default partitioner for keyed
/// records: toPositive(murmur2(key)) % n.
inline int partition_for(std::string_view key, int n_partitions) { return (murmur2(key) & 0x7FFFFFFF) % n_partitions; }

// ---------------------------------------------------------------- one partition: a log of segments

struct Record {
    i64 offset = 0;
    std::optional<std::string> key;
    std::optional<std::string> value;  ///< absent = tombstone (delete marker for compacted topics)
    double timestamp = 0;
    int epoch = 0;  ///< leader epoch of the leader that appended it
    i64 pid = -1;   ///< idempotent producer id (-1 = none)
    i64 seq = -1;   ///< sequence number, counted per producer and partition

    /// Rough size on disk: 20 bytes of framing + key + value.
    i64 size() const { return static_cast<i64>(20 + key.value_or("").size() + value.value_or("").size()); }
    friend bool operator==(const Record&, const Record&) = default;
};

struct Segment {
    explicit Segment(i64 base_offset = 0) : base_offset(base_offset) {}

    void add(Record r) {
        size += r.size();
        offsets.push_back(r.offset);
        records.push_back(std::move(r));
    }
    /// Replace the content by the records that a cleanup kept.
    void keep_only(std::vector<Record> kept) {
        *this = Segment(base_offset);
        for (Record& r : kept) add(std::move(r));
    }
    /// Position of the first record whose offset is >= `offset`.
    std::size_t find(i64 offset) const {
        return static_cast<std::size_t>(std::lower_bound(offsets.begin(), offsets.end(), offset) - offsets.begin());
    }
    double max_timestamp() const {
        double t = -std::numeric_limits<double>::infinity();
        for (const Record& r : records) t = std::max(t, r.timestamp);
        return t;
    }

    i64 base_offset;
    std::vector<Record> records;
    std::vector<i64> offsets;  ///< the offset index: binary search instead of a scan
    i64 size = 0;
};

struct OffsetOutOfRange : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct OutOfOrderSequence : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct LogConfig {
    i64 segment_bytes = 1024;                 ///< start a new segment past this size
    std::optional<double> segment_ms = {};    ///< ... or when its first record is older than this
    std::optional<double> retention_ms = {};  ///< delete segments whose newest record is older
    std::optional<i64> retention_bytes = {};  ///< delete old segments while the rest holds this much
};

/// A leader epoch and an offset in the log: where the epoch starts, or where it ends.
struct EpochOffset {
    int epoch = -1;
    i64 offset = 0;
};

/// Append-only log. Offsets are assigned by the log and never reused, even after retention or
/// compaction remove records (consumers just see gaps).
class PartitionLog {
  public:
    explicit PartitionLog(LogConfig config = {}) : config(config) {}

    // ---- offsets
    i64 log_start_offset() const {
        for (const Segment& s : segments)
            if (!s.records.empty()) return s.records.front().offset;
        return next_offset;
    }
    /// LEO: the offset the *next* record will get.
    i64 log_end_offset() const { return next_offset; }
    /// Bytes in all segments.
    i64 size() const {
        i64 bytes = 0;
        for (const Segment& s : segments) bytes += s.size;
        return bytes;
    }
    std::vector<Record> records() const {
        std::vector<Record> all;
        for (const Segment& s : segments) all.insert(all.end(), s.records.begin(), s.records.end());
        return all;
    }

    // ---- write path

    /// Add a record at the end and return its offset. A record with a producer id also carries that
    /// producer's sequence number: a number the log has already seen is a retry and is dropped (the
    /// return value is the old offset, or -1 for older numbers), a gap throws OutOfOrderSequence.
    i64 append(std::optional<std::string> key, std::optional<std::string> value, double timestamp = 0, int epoch = 0,
               i64 pid = -1, i64 seq = -1) {
        if (pid >= 0) {
            const LastAppend last = producers.get(pid);
            if (seq <= last.seq) return seq == last.seq ? last.offset : -1;  // duplicate: already in the log
            if (seq != last.seq + 1)
                throw OutOfOrderSequence(f("pid {}: expected seq {}, got {}", pid, last.seq + 1, seq));
        }
        Record rec{next_offset, std::move(key), std::move(value), timestamp, epoch, pid, seq};
        if (must_roll(rec)) segments.emplace_back(next_offset);
        segments.back().add(std::move(rec));
        if (pid >= 0) producers[pid] = {seq, next_offset};
        return next_offset++;
    }
    /// Follower path: copy a leader's record as it is (same offset, same epoch).
    void append_copy(const Record& r) {
        if (r.offset != next_offset) throw std::logic_error(f("copying offset {}, expected {}", r.offset, next_offset));
        append(r.key, r.value, r.timestamp, r.epoch);
    }

    // ---- read path

    /// Up to `max_records` records with an offset >= `offset`, and below `upto` if it is given
    /// (consumers pass the high watermark).
    std::vector<Record> read(i64 offset, i64 max_records = 100, std::optional<i64> upto = {}) const {
        if (offset < log_start_offset() || offset > log_end_offset())
            throw OffsetOutOfRange(f("{} not in [{}, {}]", offset, log_start_offset(), log_end_offset()));
        const i64 limit = upto.value_or(log_end_offset());
        std::vector<Record> out;
        for (const Segment& s : segments)
            for (std::size_t i = s.find(offset); i < s.records.size(); ++i) {
                if (s.records[i].offset >= limit || std::ssize(out) >= max_records) return out;
                out.push_back(s.records[i]);
            }
        return out;
    }

    // ---- cleanup: retention and compaction

    /// Delete whole segments, oldest first, whose newest record is older than retention_ms, or while
    /// the rest of the log still holds retention_bytes. Like Kafka's UnifiedLog, an expired *active*
    /// segment is deleted too: an empty active segment is rolled at the log end offset first, so
    /// offsets are never reused (Kafka also waits for the high watermark to cover it; this
    /// single-replica log has none). Size retention never deletes the active segment. Returns the
    /// number of segments deleted.
    int enforce_retention(double now) {
        int deleted = 0;
        while (!segments.front().records.empty()) {
            const Segment& oldest = segments.front();
            const bool too_old = config.retention_ms && oldest.max_timestamp() < now - *config.retention_ms;
            const bool too_big =
                segments.size() > 1 && config.retention_bytes && size() - oldest.size >= *config.retention_bytes;
            if (!too_old && !too_big) break;
            if (segments.size() == 1) segments.emplace_back(next_offset);  // roll, then delete the old one
            segments.pop_front();
            ++deleted;
        }
        return deleted;
    }

    /// Log compaction: in the closed segments (all but the last, active one), keep only the latest
    /// record per key; the active segment is never touched, like in Kafka's cleaner. Tombstones
    /// survive `delete_retention_ms` (delete.retention.ms) so that consumers can see the delete.
    /// Closed segments that end up empty disappear. Returns the number of records removed.
    /// Graded by messaging_check.cpp section 2 (README section 4).
    int compact(double now = 0, double delete_retention_ms = std::numeric_limits<double>::infinity()) {
        const auto active = std::prev(segments.end());
        std::map<std::optional<std::string>, i64> latest;  // key -> offset of its last closed record
        for (auto s = segments.begin(); s != active; ++s)
            for (const Record& r : s->records) latest[r.key] = r.offset;
        int removed = 0;
        for (auto s = segments.begin(); s != active; ++s) {
            std::vector<Record> kept;
            for (const Record& r : s->records) {
                const bool superseded = latest[r.key] != r.offset;
                const bool expired_tombstone = !r.value && r.timestamp < now - delete_retention_ms;
                if (superseded || expired_tombstone) ++removed;
                else kept.push_back(r);
            }
            s->keep_only(std::move(kept));
        }
        const auto empty = [](const Segment& s) { return s.records.empty(); };
        segments.erase(std::remove_if(segments.begin(), active, empty), active);
        return removed;
    }

    /// Drop every record at or after `offset` (a follower discarding a divergent suffix). Returns
    /// how many were dropped.
    i64 truncate_to(i64 offset) {
        i64 dropped = 0;
        for (Segment& s : segments) {
            const auto cut = s.records.begin() + static_cast<std::ptrdiff_t>(s.find(offset));
            dropped += s.records.end() - cut;
            s.keep_only(std::vector<Record>(s.records.begin(), cut));
        }
        next_offset = std::min(next_offset, offset);
        std::erase_if(segments, [](const Segment& s) { return s.records.empty(); });
        if (segments.empty()) segments.emplace_back(next_offset);
        return dropped;
    }

    // ---- leader epochs (the KIP-101 / KIP-279 truncation protocol)

    /// The first offset of every epoch in this log: Kafka's "leader epoch cache".
    std::vector<EpochOffset> epoch_starts() const {
        std::vector<EpochOffset> out;
        for (const Segment& s : segments)
            for (const Record& r : s.records)
                if (out.empty() || out.back().epoch != r.epoch) out.push_back({r.epoch, r.offset});
        return out;
    }
    /// OffsetsForLeaderEpoch: the largest epoch <= `epoch` in this log and the offset where it ends,
    /// which is the start of the next epoch or the LEO. Epoch -1 if the log has none that old.
    EpochOffset end_offset_for_epoch(int epoch) const {
        EpochOffset found{-1, log_start_offset()};
        const std::vector<EpochOffset> starts = epoch_starts();
        for (std::size_t i = 0; i < starts.size(); ++i)
            if (starts[i].epoch <= epoch)
                found = {starts[i].epoch, i + 1 < starts.size() ? starts[i + 1].offset : log_end_offset()};
        return found;
    }

    /// The last record of one idempotent producer in this log.
    struct LastAppend {
        i64 seq = -1, offset = -1;
    };

    LogConfig config;
    std::deque<Segment> segments{Segment(0)};  ///< oldest first; the last one is the active segment
    i64 next_offset = 0;
    Dict<i64, LastAppend> producers;  ///< by producer id

  private:
    /// Would this record make the active segment too big (segment.bytes) or too old (segment.ms)?
    bool must_roll(const Record& rec) const {
        const Segment& active = segments.back();
        if (active.records.empty()) return false;
        const bool too_old = config.segment_ms && rec.timestamp - active.records.front().timestamp > *config.segment_ms;
        return too_old || active.size + rec.size() > config.segment_bytes;
    }
};

/// Hours until record 0 (written at t = 0) is deleted, with retention checked every hour.
/// `write_every` = hours between later writes (absent = the partition goes idle after t = 0).
/// `closed_only` applies the broken rule "retention never deletes the active segment" instead (a
/// negative control). Returns nothing if the record outlives `horizon` hours.
inline std::optional<int> record_lifetime(std::optional<int> write_every, bool closed_only = false,
                                          double retention = 168, double segment_ms = 168, int horizon = 5000) {
    PartitionLog log({.segment_bytes = 1 << 30, .segment_ms = segment_ms, .retention_ms = retention});
    for (int t = 0; t < horizon; ++t) {
        if (t == 0 || (write_every && t % *write_every == 0)) log.append("k", "v", t);
        if (closed_only) {
            while (log.segments.size() > 1 && log.segments.front().max_timestamp() < t - retention)
                log.segments.pop_front();
        } else {
            log.enforce_retention(t);
        }
        if (log.log_start_offset() > 0) return t;
    }
    return {};
}

/// Where a follower must truncate before it fetches from a (new) leader, computed the way Kafka does
/// it, without comparing records: ask the leader where the follower's last epoch ends in the
/// leader's log. A leader that never saw that epoch answers for the largest epoch below it, so the
/// follower looks up where that epoch ends in its own log too, and cuts at the smaller offset.
/// Graded by messaging_check.cpp section 4 against divergence_offset_bruteforce (README section 9).
inline i64 divergence_offset(const PartitionLog& follower, const PartitionLog& leader) {
    const std::vector<EpochOffset> starts = follower.epoch_starts();
    if (starts.empty()) return follower.log_end_offset();
    const EpochOffset in_leader = leader.end_offset_for_epoch(starts.back().epoch);
    if (in_leader.epoch < 0) return follower.log_start_offset();
    const EpochOffset in_follower = follower.end_offset_for_epoch(in_leader.epoch);
    return std::min({in_leader.offset, in_follower.offset, follower.log_end_offset()});
}

/// Reference: scan for the first offset whose record is missing in the leader's log or has another
/// epoch there.
inline i64 divergence_offset_bruteforce(const PartitionLog& follower, const PartitionLog& leader) {
    std::map<i64, int> leader_epoch;
    for (const Record& r : leader.records()) leader_epoch[r.offset] = r.epoch;
    for (const Record& r : follower.records()) {
        const auto it = leader_epoch.find(r.offset);
        if (it == leader_epoch.end() || it->second != r.epoch) return r.offset;
    }
    return follower.log_end_offset();
}

// ---------------------------------------------------------------- producer: retries and idempotence

/// Keyed records go to partition_for(key); keyless records round-robin. An idempotent producer
/// numbers its records per partition, so sending one again after a timeout is harmless.
class Producer {
  public:
    explicit Producer(std::vector<PartitionLog>& partitions, bool idempotent = false)
        : partitions_(partitions), pid_(idempotent ? next_pid_ : -1), next_seq_(partitions.size(), 0) {
        ++next_pid_;
    }

    int choose(const std::optional<std::string>& key) {
        const int n = static_cast<int>(partitions_.size());
        if (key) return partition_for(*key, n);
        round_robin_ = (round_robin_ + 1) % n;
        return round_robin_;
    }

    struct Sent {
        int partition;
        i64 offset;
    };
    Sent send(const std::optional<std::string>& key, const std::string& value, double timestamp = 0) {
        const auto p = static_cast<std::size_t>(choose(key));
        const i64 seq = pid_ >= 0 ? next_seq_[p] : -1;
        const i64 offset = partitions_[p].append(key, value, timestamp, 0, pid_, seq);
        if (pid_ >= 0) ++next_seq_[p];
        return {static_cast<int>(p), offset};
    }

  private:
    inline static i64 next_pid_ = 1000;
    std::vector<PartitionLog>& partitions_;
    i64 pid_;
    std::vector<i64> next_seq_;
    int round_robin_ = 0;
};

struct RetryOptions {
    int n = 300;            ///< messages to send, numbered 0 .. n-1
    int max_in_flight = 5;  ///< requests outstanding at the same time
    double p_drop_request = 0.05, p_drop_response = 0.05;
    int seed = 0;
};

/// One producer, one partition, an unreliable network. A request can be lost on the way (the broker
/// never sees it) or its response can be lost (the broker appended the record, the producer times
/// out). Requests without an acknowledgement are sent again, in order.
///
/// Returns the message numbers in the log. Without idempotence some appear twice (lost responses)
/// and some too late (a lost request overtaken by the next one). With it, the log is exactly
/// 0 .. n-1: the broker drops seq <= last seq as a duplicate and rejects a gap.
inline std::vector<int> simulate_retries(bool idempotent, const RetryOptions& o = {}) {
    Random rng(o.seed);
    PartitionLog log({.segment_bytes = 1 << 20});
    std::vector<int> pending;  // not acknowledged yet, in order
    for (int i = 0; i < o.n; ++i) pending.push_back(i);
    while (!pending.empty()) {
        std::set<int> acked;
        const auto in_flight = std::min<std::ptrdiff_t>(o.max_in_flight, std::ssize(pending));
        for (auto it = pending.begin(); it != pending.begin() + in_flight; ++it) {
            const int seq = *it;
            if (rng.random() < o.p_drop_request) continue;  // lost on the way: the broker never sees it
            try {
                log.append({}, std::to_string(seq), 0, 0, idempotent ? 1 : -1, idempotent ? seq : -1);
            } catch (const OutOfOrderSequence&) {
                continue;  // an earlier number is missing: retry later
            }
            if (rng.random() >= o.p_drop_response) acked.insert(seq);
        }
        std::erase_if(pending, [&](int seq) { return acked.count(seq) > 0; });
    }
    std::vector<int> numbers;
    for (const Record& r : log.records()) numbers.push_back(std::stoi(*r.value));
    return numbers;
}

/// What retries did to a log of message numbers.
struct RetryDamage {
    int duplicates = 0;  ///< records that repeat an earlier one
    int steps_back = 0;  ///< places where a record is directly followed by a smaller number
};
inline RetryDamage retry_damage(const std::vector<int>& numbers) {
    RetryDamage d;
    d.duplicates = static_cast<int>(numbers.size() - std::set<int>(numbers.begin(), numbers.end()).size());
    for (std::size_t i = 1; i < numbers.size(); ++i) d.steps_back += numbers[i] < numbers[i - 1];
    return d;
}

// ---------------------------------------------------------------- replication: ISR, high watermark, acks

/// When a producer considers a write done.
enum class Acks {
    Zero,  ///< acks=0: it does not wait at all
    One,   ///< acks=1: when the leader has appended the record
    All    ///< acks=all: when the high watermark has passed it, so every ISR member has it
};
inline std::string name(Acks a) { return a == Acks::Zero ? "0" : a == Acks::One ? "1" : "all"; }

/// The broker's answer to a produce request.
enum class Status {
    Acked,
    Pending,           ///< acks=all: the answer comes when the high watermark has passed the record
    Unavailable,       ///< the partition has no leader
    NotEnoughReplicas  ///< acks=all, and the ISR is smaller than min.insync.replicas
};
inline std::string name(Status s) {
    static const char* const names[] = {"acked", "pending", "unavailable", "not_enough_replicas"};
    return names[static_cast<int>(s)];
}

struct Replica {
    int id = 0;
    PartitionLog log{LogConfig{.segment_bytes = 1 << 20}};
    bool alive = true;
    double last_caught_up = 0;
    i64 hw = 0;
};

struct ReplicationConfig {
    int n = 3;               ///< replicas
    int min_isr = 2;         ///< min.insync.replicas
    double lag_max_ms = 30;  ///< replica.lag.time.max.ms
    bool unclean = false;    ///< unclean.leader.election.enable
};

/// One partition replicated on `n` brokers. Followers pull (fetch) from the leader; the leader
/// tracks each follower's log end offset (LEO). The ISR is the set of replicas that have fully
/// caught up within the last `lag_max_ms`. The high watermark (HW) is the smallest LEO in the ISR:
/// everything below it is on every in-sync replica, so it is "committed" and is all a consumer may
/// read. acks=all is refused up front if the ISR has fewer than `min_isr` members.
class ReplicatedPartition {
  public:
    explicit ReplicatedPartition(ReplicationConfig config = {}) : config(config) {
        for (int id = 0; id < config.n; ++id) {
            replicas.push_back({.id = id});
            follower_leo.push_back(0);
            isr.insert(id);
        }
    }

    i64 hw() const { return leader ? replicas[*leader].hw : 0; }
    PartitionLog& leader_log() { return replicas[*leader].log; }
    const PartitionLog& leader_log() const { return replicas[*leader].log; }

    // ---- produce

    struct Produced {
        Status status;
        std::optional<i64> offset;
    };
    Produced produce(const std::string& value, Acks acks) {
        if (!leader) return {acks == Acks::Zero ? Status::Acked : Status::Unavailable, {}};
        if (acks == Acks::All && std::ssize(isr) < config.min_isr) return {Status::NotEnoughReplicas, {}};
        const i64 offset = leader_log().append({}, value, now, epoch);
        follower_leo[*leader] = leader_log().log_end_offset();
        advance_hw();
        if (acks != Acks::All) return {Status::Acked, offset};
        pending.push_back({offset, value});  // acked later, when the HW passes `offset`
        return {Status::Pending, offset};
    }
    /// The values of acks=all requests whose record is now below the HW.
    std::vector<std::string> drain_acks() {
        std::vector<std::string> done;
        for (const Waiting& w : pending)
            if (w.offset < hw()) done.push_back(w.value);
        std::erase_if(pending, [&](const Waiting& w) { return w.offset < hw(); });
        return done;
    }

    // ---- replication

    /// Follower `id` pulls from the leader, starting at its own LEO.
    void fetch(int id, i64 max_records = 5) {
        Replica& r = replicas[id];
        if (!leader || id == *leader || !r.alive) return;
        const Replica& l = replicas[*leader];
        for (const Record& rec : l.log.read(r.log.log_end_offset(), max_records)) r.log.append_copy(rec);
        follower_leo[id] = r.log.log_end_offset();
        if (follower_leo[id] == l.log.log_end_offset()) r.last_caught_up = now;
        if (!isr.count(id) && follower_leo[id] >= l.hw) {
            isr.insert(id);  // the ISR grows
            r.last_caught_up = now;
        }
        advance_hw();
        r.hw = std::min(l.hw, r.log.log_end_offset());
    }
    /// Advance time; followers that have not caught up recently leave the ISR.
    void tick(double t) {
        if (!leader) offline_ms += t - now;
        now = t;
        if (!leader) return;
        std::erase_if(isr,
                      [&](int id) { return id != *leader && now - replicas[id].last_caught_up > config.lag_max_ms; });
        advance_hw();
    }

    // ---- failures and leader election

    /// A broker dies. The controller removes it from the ISR unless it is the last member (then the
    /// ISR stays {id} and the partition waits for it to come back: clean election).
    void crash(int id, bool lose_disk = false) {
        Replica& r = replicas[id];
        r.alive = false;
        if (lose_disk) {
            r.log = PartitionLog(r.log.config);
            r.hw = 0;
        }
        if (isr.size() > 1) isr.erase(id);
        if (leader == id) {
            pending.clear();  // acks=all requests in flight fail; the producer retries them
            elect();
        }
    }
    void restart(int id) {
        Replica& r = replicas[id];
        r.alive = true;
        r.last_caught_up = -std::numeric_limits<double>::infinity();
        if (!leader) {
            if (isr.count(id) || config.unclean) elect();
            return;
        }
        truncate(r);
        follower_leo[id] = r.log.log_end_offset();
    }

    /// Everything a consumer can read: the values below the high watermark.
    std::vector<std::string> committed_values() const {
        std::vector<std::string> out;
        for (const Record& r :
             leader_log().read(leader_log().log_start_offset(), std::numeric_limits<i64>::max(), hw()))
            out.push_back(*r.value);
        return out;
    }

    struct Waiting {
        i64 offset;
        std::string value;
    };
    struct Truncation {
        i64 by_epoch, by_scan;
    };

    ReplicationConfig config;
    std::vector<Replica> replicas;
    std::optional<int> leader = 0;
    int epoch = 0;
    std::set<int> isr;
    std::vector<i64> follower_leo;  ///< LEO of every replica, as far as the leader knows
    std::vector<Waiting> pending;   ///< acks=all requests that wait for the HW
    double now = 0, offline_ms = 0;
    int elections = 0;
    /// If set, every truncation is recorded here together with the brute-force answer.
    std::optional<std::vector<Truncation>> audit;

  private:
    /// The smallest LEO in the ISR: every in-sync replica has all records below it.
    i64 smallest_isr_leo() const {
        i64 leo = std::numeric_limits<i64>::max();
        for (const int id : isr) leo = std::min(leo, follower_leo[id]);
        return leo;
    }
    /// The HW never moves back.
    void advance_hw() {
        Replica& l = replicas[*leader];
        l.hw = std::max(l.hw, smallest_isr_leo());
    }

    /// The controller picks a live ISR member (clean election). Only if unclean leader election is
    /// enabled may it pick a live replica that is out of sync, which can lack records that were
    /// already acknowledged.
    void elect() {
        leader.reset();
        for (const int id : isr)
            if (!leader && replicas[id].alive) leader = id;
        if (!leader && config.unclean)
            for (const Replica& r : replicas)
                if (!leader && r.alive) leader = r.id;
        if (!leader) return;  // offline until an ISR member comes back
        ++epoch, ++elections;
        std::erase_if(isr, [&](int id) { return !replicas[id].alive; });
        isr.insert(*leader);
        for (const int id : isr) replicas[id].last_caught_up = now;
        for (Replica& r : replicas) {
            if (r.id != *leader && r.alive) truncate(r);
            follower_leo[r.id] = r.log.log_end_offset();
        }
        Replica& l = replicas[*leader];
        l.hw = std::min(std::max(l.hw, smallest_isr_leo()), l.log.log_end_offset());
    }
    void truncate(Replica& r) {
        const i64 cut = divergence_offset(r.log, leader_log());
        if (audit) audit->push_back({cut, divergence_offset_bruteforce(r.log, leader_log())});
        r.log.truncate_to(cut);
    }
};

struct FailureOptions {
    Acks acks = Acks::All;
    int min_isr = 2;
    bool unclean = false;
    int n_steps = 600;      ///< one step = 1 ms = one produce request
    double p_fetch = 0.6;   ///< chance per step that a follower fetches
    double p_crash = 0.01;  ///< chance per step that a broker crashes
    int seed = 0;
    double lag_max_ms = 10;
    std::function<void(ReplicatedPartition&)> observe = {};  ///< called after every step
};
struct FailureCounts {
    int acked = 0;   ///< writes that the producer was told are safe
    int lost = 0;    ///< ... and that are not in the final log
    int errors = 0;  ///< produce requests that were refused or found no leader
    int offline_ms = 0;
    int elections = 0;
};

/// Random interleaving of produce / follower fetch / broker crash / restart on a 3-replica
/// partition. At the end every broker restarts and catches up, and we count the acknowledged values
/// that are missing from the final log: data the producer was told was safe, but is not.
inline FailureCounts simulate_failures(const FailureOptions& o = {}) {
    Random rng(o.seed);
    ReplicatedPartition part({.min_isr = o.min_isr, .lag_max_ms = o.lag_max_ms, .unclean = o.unclean});
    if (o.observe) part.audit.emplace();
    std::vector<std::string> acked;
    int errors = 0;
    std::map<int, int> down;  // crashed broker -> the step at which it restarts
    for (int step = 0; step < o.n_steps; ++step) {
        part.tick(step);
        const std::string value = "v" + std::to_string(step);
        const Status status = part.produce(value, o.acks).status;
        if (status == Status::Acked) acked.push_back(value);
        else if (status != Status::Pending) ++errors;
        for (int id = 0; id < part.config.n; ++id)
            if (rng.random() < o.p_fetch) part.fetch(id);
        for (const std::string& v : part.drain_acks()) acked.push_back(v);
        for (const auto& [id, back_at] : std::map(down))  // a copy: the loop erases entries
            if (step >= back_at) {
                part.restart(id);
                down.erase(id);
            }
        if (rng.random() < o.p_crash && down.size() < 2) {
            std::vector<int> alive;
            for (const Replica& r : part.replicas)
                if (r.alive) alive.push_back(r.id);
            const int victim = part.leader && rng.random() < 0.7 ? *part.leader : rng.choice(alive);
            part.crash(victim);
            down[victim] = step + static_cast<int>(rng.randint(5, 60));
        }
        if (o.observe) o.observe(part);
    }
    for (const auto& [id, back_at] : down) part.restart(id);
    for (int t = 0; t < 200; ++t) {
        part.tick(o.n_steps + t);
        for (int id = 0; id < part.config.n; ++id) part.fetch(id, 1000);
    }
    std::set<std::string> in_log;
    for (const Record& r : part.leader_log().records()) in_log.insert(*r.value);
    const auto lost = std::count_if(acked.begin(), acked.end(), [&](const std::string& v) { return !in_log.count(v); });
    return {static_cast<int>(acked.size()), static_cast<int>(lost), errors, static_cast<int>(part.offline_ms),
            part.elections};
}

struct LossRow {
    Acks acks;
    int min_isr;
    bool unclean;
    FailureCounts sum = {};  ///< over all trials
};
/// The same random failure histories (seeds 0 .. trials-1) under six producer / topic settings.
inline std::vector<LossRow> loss_table(int trials = 200) {
    std::vector<LossRow> rows = {{Acks::Zero, 1, false}, {Acks::One, 1, false}, {Acks::All, 1, false},
                                 {Acks::All, 2, false},  {Acks::All, 1, true},  {Acks::All, 2, true}};
    for (LossRow& row : rows)
        for (int seed = 0; seed < trials; ++seed) {
            const FailureCounts c =
                simulate_failures({.acks = row.acks, .min_isr = row.min_isr, .unclean = row.unclean, .seed = seed});
            row.sum.acked += c.acked, row.sum.lost += c.lost, row.sum.errors += c.errors;
            row.sum.offline_ms += c.offline_ms, row.sum.elections += c.elections;
        }
    return rows;
}

}  // namespace messaging
