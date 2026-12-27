#pragma once
/// @file
/// Kafka-style transactions, built from scratch: a transactional producer (transactional.id ->
/// producer id + epoch), a transaction coordinator that writes COMMIT/ABORT markers to every
/// partition the transaction touched, consumer offsets committed *inside* the transaction, the last
/// stable offset (LSO) and read_committed consumers, and zombie fencing by epoch.
///
/// Then the read-process-write loop (consume from `input`, write to `output`, commit the input
/// offset) under random crashes: with transactions the committed output is exactly the transformed
/// input, once each, in order; without them a crash between "write output" and "commit offset"
/// duplicates output. And a zombie (an instance that paused, was replaced, then woke up) is fenced.
///
/// The key idea: "exactly-once" in Kafka is not magic delivery; it is making the output records and
/// the input offset commit ONE atomic write, so a retry after a crash replays a transaction that
/// either fully happened or fully didn't. It only covers what lives in Kafka: an external side
/// effect (an email, a payment API call) inside the loop is still at-least-once.
///
///     ./run messaging/transactions

#include <algorithm>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/text.hpp"
#include "messaging/crash.hpp"

namespace messaging {

using namespace lab;

struct ProducerFenced : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---------------------------------------------------------------- a partition with transaction markers

using TxnId = std::pair<int, int>;  ///< (producer id, number of the transaction of that producer)
enum class Control { None, Commit, Abort };
enum class Isolation { ReadCommitted, ReadUncommitted };

struct TxRecord {
    i64 offset;
    std::string value;
    std::optional<TxnId> txn = {};    ///< none = written outside any transaction
    Control control = Control::None;  ///< Commit and Abort are markers, not data
};

/// A partition that understands transaction markers.
class TxnLog {
  public:
    i64 append(const std::string& value, std::optional<TxnId> txn = {}) {
        const i64 offset = std::ssize(records);
        if (txn && !ended_.count(*txn)) open_.try_emplace(*txn, offset);  // the first record opens it
        records.push_back({offset, value, txn});
        return offset;
    }
    void write_marker(TxnId txn, Control control) {
        records.push_back({std::ssize(records), "", txn, control});
        open_.erase(txn);
        ended_[txn] = control;
    }

    /// LSO: the first offset of the oldest open transaction (or the end of the log). read_committed
    /// consumers never read past it, so one stuck transaction stalls them: transaction.timeout.ms
    /// exists to bound that.
    i64 last_stable_offset() const {
        i64 lso = std::ssize(records);
        for (const auto& [txn, first_offset] : open_) lso = std::min(lso, first_offset);
        return lso;
    }

    /// The data records from `offset` on that a consumer with this isolation level gets.
    std::vector<TxRecord> read(i64 offset, Isolation isolation = Isolation::ReadCommitted) const {
        const bool committed_only = isolation == Isolation::ReadCommitted;
        const i64 end = committed_only ? last_stable_offset() : std::ssize(records);
        std::vector<TxRecord> out;
        for (i64 i = offset; i < end; ++i) {
            const TxRecord& r = records[i];
            if (r.control != Control::None) continue;
            if (committed_only && r.txn && ended_.at(*r.txn) != Control::Commit) continue;  // aborted
            out.push_back(r);
        }
        return out;
    }
    std::vector<std::string> values(Isolation isolation = Isolation::ReadCommitted) const {
        std::vector<std::string> out;
        for (const TxRecord& r : read(0, isolation)) out.push_back(r.value);
        return out;
    }

    std::vector<TxRecord> records;

  private:
    std::map<TxnId, i64> open_;       // -> first offset
    std::map<TxnId, Control> ended_;  // -> how it ended
};

// ---------------------------------------------------------------- the transaction coordinator

/// Owns the state of every transactional.id: its producer id, epoch, current transaction and the
/// partitions it touched. Also holds the consumer offsets (in Kafka they live in the
/// __consumer_offsets topic and become visible with the COMMIT marker).
class TxnCoordinator {
  public:
    struct State {
        int pid = 0, epoch = 0;
        int txn = 0;  ///< number of the current transaction
        bool ongoing = false;
        std::vector<TxnLog*> partitions = {};     ///< touched by the current transaction
        std::map<std::string, i64> offsets = {};  ///< group -> input offset, pending in it
    };

    /// A new instance registers its transactional.id. If an older instance used the same id, its
    /// open transaction is aborted and its epoch becomes stale. Returns the id's current state.
    const State& init_producer(const std::string& transactional_id) {
        const auto [it, is_new] = ids_.try_emplace(transactional_id);
        State& st = it->second;
        if (is_new) {
            st.pid = next_pid_++;
        } else {
            if (st.ongoing) end(st, Control::Abort);  // roll back the predecessor's work
            ++st.epoch;                               // ... and fence it
        }
        return st;
    }
    /// The state of a transactional.id, for the instance that holds the current epoch; any other
    /// instance is a zombie and gets ProducerFenced.
    State& check(const std::string& transactional_id, int epoch) {
        State& st = ids_.at(transactional_id);
        if (epoch != st.epoch) throw ProducerFenced(f("{}: epoch {} < current {}", transactional_id, epoch, st.epoch));
        return st;
    }
    void end_txn(const std::string& transactional_id, int epoch, Control control) {
        end(check(transactional_id, epoch), control);
    }
    i64 committed_offset(const std::string& group) const {
        const auto it = offsets.find(group);
        return it == offsets.end() ? 0 : it->second;
    }

    std::map<std::string, i64> offsets;  ///< consumer group -> committed input offset

  private:
    void end(State& st, Control control) {
        for (TxnLog* log : st.partitions) log->write_marker({st.pid, st.txn}, control);
        if (control == Control::Commit)
            for (const auto& [group, offset] : st.offsets) offsets[group] = offset;
        st.partitions.clear();
        st.offsets.clear();
        st.ongoing = false;
        ++st.txn;
    }
    std::map<std::string, State> ids_;
    int next_pid_ = 1;
};

class TransactionalProducer {
  public:
    TransactionalProducer(TxnCoordinator& coord, std::string transactional_id)
        : coord_(coord), id_(std::move(transactional_id)), epoch_(coord.init_producer(id_).epoch) {}

    void begin() { state().ongoing = true; }
    void send(TxnLog& log, const std::string& value) {
        TxnCoordinator::State& st = state();
        if (std::find(st.partitions.begin(), st.partitions.end(), &log) == st.partitions.end())
            st.partitions.push_back(&log);  // AddPartitionsToTxn
        log.append(value, TxnId{st.pid, st.txn});
    }
    /// Make "this group has consumed its input up to `offset`" part of the transaction.
    void send_offsets(const std::string& group, i64 offset) { state().offsets[group] = offset; }
    void commit() { coord_.end_txn(id_, epoch_, Control::Commit); }
    void abort() { coord_.end_txn(id_, epoch_, Control::Abort); }

  private:
    TxnCoordinator::State& state() { return coord_.check(id_, epoch_); }  // every call is fenced
    TxnCoordinator& coord_;
    std::string id_;
    int epoch_;
};

// ---------------------------------------------------------------- read-process-write under crashes

inline std::string transform(const std::string& value) { return upper(value); }

struct PipelineOptions {
    int n = 300, batch = 7;
    double p_crash = 0.05;  ///< at every step
    int seed = 0;
};
struct PipelineResult {
    std::vector<std::string> committed_output = {}, uncommitted_output = {};
    int crashes = 0;
    int duplicates = 0;  ///< in the committed output
    bool exact = false;  ///< the committed output is the transformed input, once each, in order
};

/// Consume `input`, write transform(value) to `output`, commit the input offset. The instance
/// crashes at random points; a restarted one resumes from the committed offset.
inline PipelineResult run_pipeline(bool transactional, const PipelineOptions& o = {}) {
    Random rng(o.seed);
    TxnLog input, output;
    std::vector<std::string> expected;
    for (int i = 0; i < o.n; ++i) {
        input.append("msg-" + std::to_string(i));
        expected.push_back(transform("msg-" + std::to_string(i)));
    }
    TxnCoordinator coord;
    const std::string group = "uppercaser";

    const auto instance = [&] {  // one life of the application, from start to end or crash
        std::optional<TransactionalProducer> producer;
        if (transactional) producer.emplace(coord, "uppercaser-0");
        while (coord.committed_offset(group) < o.n) {
            std::vector<TxRecord> records = input.read(coord.committed_offset(group));
            records.resize(std::min<std::size_t>(records.size(), static_cast<std::size_t>(o.batch)));
            if (producer) producer->begin();
            for (const TxRecord& r : records) {
                if (producer) producer->send(output, transform(r.value));
                else output.append(transform(r.value));
                maybe_crash(rng, o.p_crash);
            }
            const i64 next = records.back().offset + 1;
            if (producer) {
                producer->send_offsets(group, next);
                maybe_crash(rng, o.p_crash);
                producer->commit();
            } else {
                maybe_crash(rng, o.p_crash);  // crash here: the output is written, the offset is not
                coord.offsets[group] = next;
            }
        }
    };
    PipelineResult r;
    r.crashes = run_until_done(instance);
    r.committed_output = output.values(Isolation::ReadCommitted);
    r.uncommitted_output = output.values(Isolation::ReadUncommitted);
    r.exact = r.committed_output == expected;
    const std::set<std::string> distinct(r.committed_output.begin(), r.committed_output.end());
    r.duplicates = static_cast<int>(r.committed_output.size() - distinct.size());
    return r;
}

struct ZombieResult {
    bool fenced = false;
    std::vector<std::string> output = {};  ///< what read_committed consumers see
};
/// Instance A starts a transaction for msg-0..2 and stalls (a long GC pause). The group gives its
/// work to instance B, which processes the same batch. Then A wakes up and tries to finish. With a
/// shared transactional.id, B's init_producer aborted A's transaction and bumped the epoch, so A is
/// fenced. With a fresh id per instance (no fencing), A's commit succeeds.
inline ZombieResult zombie_scenario(bool fencing) {
    TxnLog input, output;
    for (int i = 0; i < 3; ++i) input.append("msg-" + std::to_string(i));
    TxnCoordinator coord;
    TransactionalProducer a(coord, "worker-0");
    a.begin();
    a.send(output, transform("msg-0"));

    TransactionalProducer b(coord, fencing ? "worker-0" : "worker-0-instance-b");
    b.begin();
    for (const TxRecord& r : input.read(0)) b.send(output, transform(r.value));
    b.send_offsets("g", 3);
    b.commit();

    ZombieResult result;
    try {
        for (const char* v : {"msg-1", "msg-2"}) a.send(output, transform(v));
        a.send_offsets("g", 3);
        a.commit();
    } catch (const ProducerFenced&) {
        result.fenced = true;
    }
    result.output = output.values();
    return result;
}

}  // namespace messaging
