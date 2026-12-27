#pragma once
/// @file
/// Exactly-once stream processing from scratch: aligned checkpoint barriers (the Chandy-Lamport
/// snapshot specialised to a DAG), a replayable log, crash and recovery, and transactional vs
/// idempotent vs naive sinks.
///
/// The key idea (Carbone et al. 2015, "Lightweight Asynchronous Snapshots for Distributed
/// Dataflows", the algorithm behind Apache Flink): the job coordinator periodically asks every
/// source to inject a *barrier* n into its output streams, right after recording its read offset in
/// the log. Barriers flow with the data. An operator with several inputs *aligns*: when barrier n
/// arrives on one input it stops reading that input until barrier n has arrived on all of them,
/// then snapshots its state and forwards the barrier. The set {source offsets, operator states} at
/// barrier n is a consistent cut: every record before the barrier is reflected in the state, none
/// after. After a crash you restore the last complete snapshot, rewind the sources to its offsets,
/// and replay: the state ends up exactly as if nothing had happened.
///
/// State is "exactly-once"; *output* is exactly-once only if the sink cooperates: either a
/// transactional sink that publishes a checkpoint's output only when that checkpoint completes
/// (two-phase commit), or an idempotent sink whose writes can be repeated safely.
///
/// The topology simulated here:
///
///     log partitions --> P source tasks --hash(key)--> K counting operators --> 1 sink --> output
///
/// A seeded scheduler picks which task runs next, so message interleavings are random but
/// reproducible. `crash_at` lists scheduler steps at which the whole job dies (in-memory state,
/// in-flight messages and the sink's open transaction are lost; the log and the committed output
/// survive).
///
/// checkpoint.cpp measures it: ./run stream_processing/checkpoint

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"

namespace stream_processing {

using namespace lab;

struct Record {
    std::string key;
    i64 value;
};
/// A replayable, partitioned log (think Kafka topic): reading is by (partition, offset).
using Log = std::vector<std::vector<Record>>;

inline Log make_log(int n_partitions = 3, int per_partition = 150, i64 seed = 0, int n_keys = 6) {
    Random rng(seed);
    std::vector<std::string> keys;
    for (int i = 0; i < n_keys; ++i) keys.push_back(f("k{}", i));
    Log log(static_cast<std::size_t>(n_partitions));
    for (std::vector<Record>& partition : log)
        for (int i = 0; i < per_partition; ++i) {
            const std::string key = rng.choice(keys);
            partition.push_back({key, rng.randint(1, 9)});
        }
    return log;
}

/// Which of n operators owns a key.
inline int route(const std::string& key, int n) { return static_cast<int>(crc32(key) % static_cast<u32>(n)); }

// ---------------------------------------------------------------- what flows, and what is saved

/// "Everything before me belongs to checkpoint n."
struct Barrier {
    int n;
};
/// One output row: `key` was seen for the `count`-th time, and its values add up to `sum`.
struct Output {
    std::string key;
    i64 count, sum;
};
/// A bounded FIFO queue between two tasks. When it is full its writer must wait: backpressure.
template <class T>
using Channel = std::deque<std::variant<T, Barrier>>;

struct KeyState {
    i64 count = 0, sum = 0;
    bool operator==(const KeyState&) const = default;
};
using OperatorState = std::map<std::string, KeyState>;

/// A consistent cut: where every source was in the log, and every operator's state at that point.
struct Checkpoint {
    std::vector<i64> offsets;
    std::vector<OperatorState> ops;
};

enum class Sink {
    Transactional,  ///< publishes a checkpoint's rows when that checkpoint completes
    Idempotent,     ///< upserts by (key, count): writing a row twice changes nothing
    Direct          ///< appends every row at once
};
inline std::string name(Sink s) {
    static const std::vector<std::string> names = {"transactional", "idempotent", "direct"};
    return names[static_cast<std::size_t>(s)];
}

struct PipelineOptions {
    int n_ops = 2;      ///< parallel counting operators
    int interval = 40;  ///< records emitted between two checkpoint triggers
    bool align = true;  ///< false: operators keep reading an input whose barrier has passed (wrong)
    Sink sink = Sink::Transactional;
    i64 seed = 0;                                             ///< of the scheduler
    std::vector<i64> crash_at = {};                           ///< scheduler steps
    std::size_t capacity = 8;                                 ///< messages per channel
    std::function<void(const std::string&)> trace = nullptr;  ///< called with one line per protocol step
};

struct PipelineResult {
    std::vector<Output> committed;  ///< what downstream readers saw
    OperatorState state;            ///< final state of all operators
    int checkpoints = 0, restores = 0;
    i64 replayed = 0;  ///< log records read more than once
    i64 steps = 0;
    std::size_t max_aligning = 0;  ///< peak number of messages held back by alignment
};

/// One run of the pipeline. Call run() once.
class Pipeline {
  public:
    explicit Pipeline(Log log, PipelineOptions options = {})
        : log(std::move(log)),
          o(std::move(options)),
          n_sources(static_cast<int>(this->log.size())),
          rng(o.seed),
          read_upto(this->log.size(), 0) {
        for (const auto& partition : this->log) log_end.push_back(static_cast<i64>(partition.size()));
        checkpoints[0] = {std::vector<i64>(this->log.size(), 0),
                          std::vector<OperatorState>(static_cast<std::size_t>(o.n_ops))};
        restore(0);
    }

    PipelineResult run(i64 max_steps = 200000) {
        PipelineResult result;
        i64 step = 0;
        while (step < max_steps) {
            ++step;
            if (std::find(o.crash_at.begin(), o.crash_at.end(), step) != o.crash_at.end()) crash(step);
            const bool exhausted = offsets == log_end;
            if (!in_progress && (emitted_since >= o.interval || exhausted)) {
                // Finished: a complete checkpoint covers the whole log and nothing is in flight.
                if (exhausted && last_complete > 0 && checkpoints[last_complete].offsets == log_end && ready().empty())
                    break;
                trigger();
            }
            const std::vector<Turn> turns = ready();
            if (turns.empty()) continue;
            const Turn t = rng.choice(turns);
            if (t.task == Turn::Source) step_source(t.id);
            else if (t.task == Turn::Operator) step_operator(t.id, t.input);
            else step_sink(t.id);
            result.max_aligning = std::max(result.max_aligning, held_back());
        }
        for (const OperatorState& s : ops) result.state.insert(s.begin(), s.end());
        if (o.sink == Sink::Idempotent)
            for (const auto& [row, sum] : upserts) committed.push_back({row.first, row.second, sum});
        result.committed = committed;
        result.checkpoints = last_complete;
        result.restores = restores;
        result.replayed = replayed;
        result.steps = step;
        return result;
    }

  private:
    template <class... A>
    void trace(std::string_view text, const A&... args) const {
        if (o.trace) o.trace(f(text, args...));
    }

    // ------------------------------------------------------------ lifecycle

    /// Start from checkpoint n with empty channels: all that a crash leaves behind.
    void restore(int n) {
        offsets = checkpoints[n].offsets;
        ops = checkpoints[n].ops;
        const auto k = static_cast<std::size_t>(o.n_ops);
        in.assign(k, std::vector<Channel<Record>>(log.size()));
        out.assign(k, {});
        op_barriers.assign(k, {});
        sink_barriers.clear();
        sink_open.clear();
        staged.clear();
        in_progress.reset();
        to_inject.clear();
        acks = 0;
        emitted_since = 0;
        next_id = checkpoints.rbegin()->first + 1;
    }

    void crash(i64 step) {
        std::size_t lost = 0;
        for (const auto& inputs : in)
            for (const auto& channel : inputs) lost += channel.size();
        for (const auto& channel : out) lost += channel.size();
        trace(
            "step {}: CRASH. lost {} in-flight messages, all operator state and the sink's open transaction ({} rows)",
            step, lost, sink_open.size());
        checkpoints.erase(checkpoints.upper_bound(last_complete), checkpoints.end());  // unfinished ones are useless
        restore(last_complete);
        ++restores;
        trace("          restore checkpoint {}: offsets {}, rewind the log and replay", last_complete, offsets);
    }

    void trigger() {
        const int n = next_id++;
        in_progress = n;
        for (int p = 0; p < n_sources; ++p) to_inject.insert(p);
        acks = 0;
        checkpoints[n] = {std::vector<i64>(log.size(), -1), std::vector<OperatorState>(ops.size())};
        emitted_since = 0;
        trace("coordinator: trigger checkpoint {}", n);
    }

    /// A task has saved its part of checkpoint n. When all have, it is complete.
    void ack(int n) {
        if (++acks < n_sources + o.n_ops + 1) return;
        last_complete = n;
        in_progress.reset();
        if (o.sink == Sink::Transactional) {
            committed.insert(committed.end(), staged[n].begin(), staged[n].end());
            staged.erase(n);
        }
        trace("coordinator: checkpoint {} COMPLETE (offsets {}); sink commits its transaction", n,
              checkpoints[n].offsets);
    }

    // ------------------------------------------------------------ tasks

    /// Source p: save the offset and inject the barrier if one is due, else emit one log record.
    void step_source(int p) {
        if (to_inject.erase(p)) {
            const int n = *in_progress;
            checkpoints[n].offsets[p] = offsets[p];
            for (auto& inputs : in) inputs[p].push_back(Barrier{n});
            trace("source {}: offset {} saved, barrier {} injected", p, offsets[p], n);
            ack(n);
            return;
        }
        const Record& r = log[p][offsets[p]];
        if (offsets[p] < read_upto[p]) ++replayed;
        ++offsets[p];
        read_upto[p] = std::max(read_upto[p], offsets[p]);
        in[route(r.key, o.n_ops)][p].push_back(r);
        ++emitted_since;
    }

    /// Operator op takes one message from source p.
    void step_operator(int op, int p) {
        const std::variant<Record, Barrier> message = std::move(in[op][p].front());
        in[op][p].pop_front();
        if (const Record* r = std::get_if<Record>(&message)) {
            KeyState& s = ops[op][r->key];
            s.count += 1;
            s.sum += r->value;
            out[op].push_back(Output{r->key, s.count, s.sum});
            return;
        }
        const int n = std::get<Barrier>(message).n;
        op_barriers[op].insert(p);
        if (static_cast<int>(op_barriers[op].size()) < n_sources) {  // ready() stops reading input p while aligning
            if (o.align)
                trace("op {}: barrier {} from source {}; block that input until the other barriers arrive", op, n, p);
            return;
        }
        checkpoints[n].ops[op] = ops[op];
        op_barriers[op].clear();
        out[op].push_back(Barrier{n});
        if (o.trace) {
            std::map<std::string, i64> counts;
            for (const auto& [key, s] : ops[op]) counts[key] = s.count;
            trace("op {}: all barriers {} in, snapshot state {}, forward barrier", op, n, counts);
        }
        ack(n);
    }

    /// The sink takes one message from operator op.
    void step_sink(int op) {
        const std::variant<Output, Barrier> message = std::move(out[op].front());
        out[op].pop_front();
        if (const Output* row = std::get_if<Output>(&message)) {
            if (o.sink == Sink::Direct) committed.push_back(*row);
            else if (o.sink == Sink::Idempotent) upserts[{row->key, row->count}] = row->sum;
            else sink_open.push_back(*row);
            return;
        }
        const int n = std::get<Barrier>(message).n;
        sink_barriers.insert(op);
        if (static_cast<int>(sink_barriers.size()) < o.n_ops) return;
        staged[n] = std::exchange(sink_open, {});
        sink_barriers.clear();
        trace("sink: barrier {} aligned, pre-commit {} rows", n, staged[n].size());
        ack(n);
    }

    /// One thing the scheduler may do next: a task, and for an operator the input it reads.
    struct Turn {
        enum Task { Source, Operator, Sink } task;
        int id, input = 0;
    };
    std::vector<Turn> ready() const {
        std::vector<Turn> turns;
        for (int p = 0; p < n_sources; ++p) {
            if (to_inject.count(p)) turns.push_back({Turn::Source, p});
            else if (offsets[p] < log_end[p] && in[route(log[p][offsets[p]].key, o.n_ops)][p].size() < o.capacity)
                turns.push_back({Turn::Source, p});
        }
        for (int op = 0; op < o.n_ops; ++op) {
            if (out[op].size() < o.capacity)
                for (int p = 0; p < n_sources; ++p)
                    if (!in[op][p].empty() && !(o.align && op_barriers[op].count(p)))
                        turns.push_back({Turn::Operator, op, p});
            if (!out[op].empty() && !sink_barriers.count(op)) turns.push_back({Turn::Sink, op});
        }
        return turns;
    }
    /// Messages waiting behind a barrier.
    std::size_t held_back() const {
        std::size_t n = 0;
        for (int op = 0; op < o.n_ops; ++op)
            for (const int p : op_barriers[op]) n += in[op][p].size();
        return n;
    }

    const Log log;
    const PipelineOptions o;
    const int n_sources;
    Random rng;
    std::vector<i64> log_end;  // length of every partition

    // Survives a crash: the external systems, the completed checkpoints and our own statistics.
    std::vector<Output> committed;
    std::map<std::pair<std::string, i64>, i64> upserts;  // the idempotent sink's table: (key, count) -> sum
    std::map<int, Checkpoint> checkpoints;
    int last_complete = 0;
    std::vector<i64> read_upto;  // highest offset ever read
    i64 replayed = 0;
    int restores = 0;

    // Lost in a crash: everything in memory.
    std::vector<i64> offsets;  // next record of each source
    std::vector<OperatorState> ops;
    std::vector<std::vector<Channel<Record>>> in;  // in[op][p]: from source p to operator op
    std::vector<Channel<Output>> out;              // out[op]: from operator op to the sink
    std::vector<std::set<int>> op_barriers;        // inputs of each operator whose barrier has arrived
    std::set<int> sink_barriers;
    std::vector<Output> sink_open;              // the sink's open transaction
    std::map<int, std::vector<Output>> staged;  // pre-committed rows of each checkpoint
    std::optional<int> in_progress;             // the running checkpoint, one at a time
    std::set<int> to_inject;                    // sources that still have to inject its barrier
    int acks = 0;
    int emitted_since = 0;  // records emitted since the last trigger
    int next_id = 1;
};

inline PipelineResult run_pipeline(const Log& log, const PipelineOptions& o = {}) { return Pipeline(log, o).run(); }

/// The test for exactly-once. The batch answer has, per key, one output row per record with counts
/// 1..n (sums depend on the interleaving, counts do not), and one final (count, sum).
inline bool exactly_once(const PipelineResult& result, const Log& log) {
    OperatorState state;
    for (const auto& partition : log)
        for (const Record& r : partition) {
            state[r.key].count += 1;
            state[r.key].sum += r.value;
        }
    std::multiset<std::pair<std::string, i64>> want, got;
    for (const auto& [key, s] : state)
        for (i64 c = 1; c <= s.count; ++c) want.insert({key, c});
    for (const Output& row : result.committed) got.insert({row.key, row.count});
    return got == want && result.state == state;
}

}  // namespace stream_processing
