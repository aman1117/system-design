#pragma once
/// @file
/// An SQS-like work queue, built from scratch: send (with an optional delay), receive (the message
/// becomes invisible for a visibility timeout instead of being removed), delete with the receipt
/// handle of the latest receive, change the visibility (to extend a lease, or to back off before a
/// retry), a receive count per message and a dead-letter queue (DLQ) after `max_receives`. Plus two
/// simulations on a discrete clock: workers that crash or meet poison messages, and the
/// "insurmountable backlog" that a short outage leaves behind when capacity has little headroom.
/// Finally OffsetTracker and simulate_parallel_partition(): queue semantics on a log, i.e. a worker
/// pool processing one partition out of order while the commit point stays safe.
///
/// The key idea: a queue cannot know whether a worker finished, so it never trusts a receive; it
/// lends the message out for a while. If the worker does not delete it in time (crash, slow, bug),
/// the message comes back. That is at-least-once delivery by construction, and it is why handlers
/// must be idempotent and why a message that always fails needs a DLQ, or it is retried forever.
///
///     ./run messaging/work_queue

#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace messaging {

using namespace lab;

// ---------------------------------------------------------------- the queue

struct Message {
    i64 id = 0;
    std::string body;
    double visible_at = 0;  ///< the message can be received at or after this time
    int receive_count = 0;
    std::optional<std::string> receipt = {};  ///< of the latest receive
};

/// What a worker gets: the message is lent to it, and `receipt` proves that it is the holder.
struct Received {
    i64 id;
    std::string body, receipt;
    int receive_count;
};

/// Whether a message is available is decided by `visible_at` on a simulated clock. Receive returns
/// the visible messages with the earliest visible_at (roughly FIFO, like an SQS standard queue makes
/// a best effort to be, without guaranteeing it).
class WorkQueue {
  public:
    explicit WorkQueue(double visibility_timeout = 30, std::optional<int> max_receives = {}, WorkQueue* dlq = nullptr)
        : visibility_timeout(visibility_timeout), max_receives(max_receives), dlq(dlq) {}

    /// The message is invisible for `delay` seconds after it is sent (SQS: DelaySeconds).
    i64 send(const std::string& body, double now = 0, double delay = 0) {
        messages[next_id_] = {next_id_, body, now + delay};
        return next_id_++;
    }

    /// Lend up to `max_messages` visible messages (visible_at <= now), earliest visible_at first
    /// (ties by id). Each one gets receive_count + 1, a fresh receipt (so older receipts can no
    /// longer delete it) and visible_at = now + timeout: it is hidden, NOT removed. A message that
    /// was already received `max_receives` times goes to the DLQ instead.
    /// Graded by messaging_check.cpp section 7 (README section 3).
    std::vector<Received> receive(double now, int max_messages = 1, std::optional<double> timeout = {}) {
        std::vector<Message*> ready;
        for (auto& [id, m] : messages)
            if (m.visible_at <= now) ready.push_back(&m);
        std::stable_sort(ready.begin(), ready.end(),
                         [](const Message* a, const Message* b) { return a->visible_at < b->visible_at; });
        std::vector<Received> out;
        for (Message* m : ready) {
            if (std::ssize(out) >= max_messages) break;
            if (max_receives && m->receive_count >= *max_receives) {
                move_to_dlq(*m, now);  // the redrive policy
                continue;
            }
            ++m->receive_count;
            m->receipt = "r" + std::to_string(++receipts_);
            m->visible_at = now + timeout.value_or(visibility_timeout);  // lent out, not removed
            out.push_back({m->id, m->body, *m->receipt, m->receive_count});
        }
        return out;
    }

    /// Only the receipt of the *latest* receive deletes. A worker whose lease expired holds a stale
    /// receipt: its delete is ignored and the message stays for the new holder.
    bool delete_message(const std::string& receipt) {
        const Message* m = holder(receipt);
        if (!m) return false;
        messages.erase(m->id);
        ++deleted;
        return true;
    }

    /// Extend a lease (heartbeat for long jobs) or set a retry delay (timeout = backoff).
    bool change_visibility(const std::string& receipt, double now, double timeout) {
        Message* m = holder(receipt);
        if (m) m->visible_at = now + timeout;
        return m != nullptr;
    }

    struct Depth {
        i64 visible, in_flight;
    };
    /// The two numbers you alarm on. (Delayed messages count as in flight.)
    Depth approximate_depth(double now) const {
        const auto visible =
            std::count_if(messages.begin(), messages.end(), [&](const auto& m) { return m.second.visible_at <= now; });
        return {visible, std::ssize(messages) - visible};
    }

    std::vector<std::string> bodies() const {
        std::vector<std::string> out;
        for (const auto& [id, m] : messages) out.push_back(m.body);
        return out;
    }

    double visibility_timeout;
    std::optional<int> max_receives;  ///< none = retry forever
    WorkQueue* dlq;                   ///< where dead letters go; nullptr = they are dropped
    std::map<i64, Message> messages;  ///< by id, which is also the order of sending
    int deleted = 0, moved_to_dlq = 0;

  private:
    /// The message that this receipt still holds, or nullptr if the receipt is stale.
    Message* holder(const std::string& receipt) {
        for (auto& [id, m] : messages)
            if (m.receipt == receipt) return &m;
        return nullptr;
    }
    void move_to_dlq(const Message& m, double now) {
        ++moved_to_dlq;
        if (dlq) dlq->send(m.body, now);
        messages.erase(m.id);
    }
    i64 next_id_ = 0;
    int receipts_ = 0;
};

/// Exponential backoff for a failed attempt (set via change_visibility): the ceiling doubles with
/// every receive. With a random generator the delay is uniform below the ceiling ("full jitter"),
/// so that many failures at the same moment do not all come back at the same moment.
inline double backoff(int receive_count, double base = 1, double cap = 60, Random* rng = nullptr) {
    const double ceiling = std::min(cap, base * std::pow(2.0, receive_count - 1));
    return rng ? rng->uniform(0, ceiling) : ceiling;
}

// ---------------------------------------------------------------- queue semantics on a log

/// A log partition has one commit point (an integer), but a worker pool finishes records out of
/// order. The tracker keeps the set of acked offsets *above* the committed offset; the commit point
/// is the lowest offset not yet acked, so a crash never skips unfinished work and replays at most
/// the in-flight window. Confluent's parallel consumer and Kafka share groups (KIP-932) keep the
/// same bookkeeping.
class OffsetTracker {
  public:
    explicit OffsetTracker(i64 start = 0) : committed(start) {}

    /// Record that `offset` is fully processed (any order, duplicates allowed) and return the new
    /// commit point: the lowest offset >= the old one that is NOT acked. Invariants: `committed`
    /// never moves past an unacked offset, and `acked` holds only offsets above it, so its memory is
    /// the out-of-order window. Graded by messaging_check.cpp section 11 against a brute-force
    /// minimum (README section 13).
    i64 ack(i64 offset) {
        if (offset < committed) return committed;  // a replayed record finished again: nothing to do
        acked.insert(offset);
        while (acked.erase(committed)) ++committed;
        return committed;
    }

    i64 committed;        ///< every offset below this has been acked
    std::set<i64> acked;  ///< acked offsets above `committed` (the "acked ranges")
};

/// True if, per key, the FIRST application of each offset happens in offset order.
inline bool per_key_first_order_ok(const std::vector<int>& applied, const std::vector<int>& keys) {
    std::set<int> seen;
    std::map<int, int> last;  // key -> its latest offset so far
    for (const int offset : applied) {
        if (!seen.insert(offset).second) continue;
        const auto it = last.find(keys[offset]);
        if (it != last.end() && offset < it->second) return false;
        last[keys[offset]] = offset;
    }
    return true;
}

enum class CommitRule {
    LowestIncomplete,  ///< OffsetTracker::committed
    HighestAcked       ///< the largest finished offset + 1, as a naive pool would: loses records
};
inline std::string name(CommitRule r) {
    return r == CommitRule::LowestIncomplete ? "lowest_incomplete" : "highest_acked";
}

struct PoolOptions {
    int n_records = 400, n_keys = 16;
    int n_workers = 8;
    int window = 32;        ///< records fetched past the commit point, at most
    double p_crash = 0.02;  ///< after each finished record
    CommitRule rule = CommitRule::LowestIncomplete;
    int seed = 0;
};
struct PoolResult {
    std::vector<int> applied = {};  ///< offsets, in the order in which their effect was applied
    int lost = 0, duplicates = 0, crashes = 0;
    int max_replay = 0;  ///< most finished records that one crash repeats
    double time = 0;     ///< simulated time units
    bool order_ok = true;
};

/// One partition consumed by a pool of workers, at most one record in flight per key (so per-key
/// order holds). Work takes Exp(1) time units. After each completion the effect is applied (it
/// survives a crash) and the offset is committed; with probability p_crash the consumer then
/// crashes, losing its in-flight work, and restarts from the committed offset.
inline PoolResult simulate_parallel_partition(const PoolOptions& o = {}) {
    Random rng(o.seed);
    std::vector<int> keys;
    for (int i = 0; i < o.n_records; ++i) keys.push_back(static_cast<int>(rng.randrange(o.n_keys)));
    PoolResult r;
    i64 committed = 0;
    while (committed < o.n_records && r.crashes < 10'000) {  // one turn per start of the consumer
        OffsetTracker tracker(committed);
        i64 next_fetch = committed, highest = committed - 1;
        std::vector<int> waiting;  // fetched but not started, in offset order
        std::set<int> busy_keys;
        using Finish = std::pair<double, int>;  // (time, offset): the earliest is on top
        std::priority_queue<Finish, std::vector<Finish>, std::greater<>> running;
        double now = 0;
        bool crashed = false;
        while (!crashed) {
            while (next_fetch < o.n_records && next_fetch - tracker.committed < o.window)
                waiting.push_back(static_cast<int>(next_fetch++));
            for (auto it = waiting.begin(); it != waiting.end() && std::ssize(running) < o.n_workers;) {
                if (!busy_keys.insert(keys[*it]).second) {  // an earlier record of this key is running
                    ++it;
                    continue;
                }
                running.push({now + rng.expovariate(1.0), *it});
                it = waiting.erase(it);
            }
            if (running.empty()) break;
            const int offset = running.top().second;
            now = running.top().first;
            running.pop();
            busy_keys.erase(keys[offset]);
            r.applied.push_back(offset);  // the side effect happens here
            tracker.ack(offset);
            highest = std::max<i64>(highest, offset);
            committed = o.rule == CommitRule::LowestIncomplete ? tracker.committed : highest + 1;
            crashed = rng.random() < o.p_crash;
        }
        r.time += now;
        if (!crashed) break;
        ++r.crashes;
        const std::set<int> done(r.applied.begin(), r.applied.end());
        const auto replay = std::count_if(done.begin(), done.end(), [&](int offset) { return offset >= committed; });
        r.max_replay = std::max(r.max_replay, static_cast<int>(replay));
    }
    const int distinct = static_cast<int>(std::set<int>(r.applied.begin(), r.applied.end()).size());
    r.lost = o.n_records - distinct;
    r.duplicates = static_cast<int>(r.applied.size()) - distinct;
    r.order_ok = per_key_first_order_ok(r.applied, keys);
    return r;
}

// ---------------------------------------------------------------- simulation: crashes, poison, slow jobs

struct WorkerOptions {
    int n_messages = 200, n_workers = 4;
    double work_time = 5, work_jitter = 2;  ///< a job takes work_time +- work_jitter seconds
    double visibility_timeout = 30;
    int max_receives = 4;
    double p_crash = 0.1;       ///< a worker dies in the middle of a job
    std::set<i64> poison = {};  ///< these messages always fail
    bool use_backoff = false;   ///< after a failure, delay the retry exponentially
    int seed = 0;
};
struct WorkerResult {
    std::map<i64, int> processed = {};  ///< message id -> how often its effect happened
    std::map<i64, int> attempts = {};   ///< message id -> how often a worker started on it
    std::vector<std::string> dlq = {};
    int remaining = 0;
    int overlaps = 0;  ///< times two workers were on the same message at the same moment
    double end_time = 0;
};

/// Discrete-event simulation. Each worker loops: receive one message, work on it, then delete it. A
/// worker that dies in the middle of a job restarts at once, but the message is NOT deleted. A poison
/// message always fails (no delete; with use_backoff the worker sets a backoff visibility instead).
inline WorkerResult simulate_workers(const WorkerOptions& o = {}) {
    Random rng(o.seed);
    WorkQueue dlq, q(o.visibility_timeout, o.max_receives, &dlq);
    for (int i = 0; i < o.n_messages; ++i) q.send("job-" + std::to_string(i));
    struct Event {
        double time;
        int tie;  // events at the same time happen in the order in which they were planned
        int worker;
        std::optional<Received> job;  // the job that ends now; none = the worker asks for a message
        bool operator>(const Event& e) const { return std::pair(time, tie) > std::pair(e.time, e.tie); }
    };
    std::priority_queue<Event, std::vector<Event>, std::greater<>> events;
    int tie = 0;
    for (int w = 0; w < o.n_workers; ++w) events.push({0, tie++, w, {}});

    WorkerResult r;
    std::map<i64, std::vector<std::pair<double, double>>> working;  // message id -> (start, end) of each attempt
    std::set<std::string> crashed_jobs;                             // by receipt
    while (!events.empty() && r.end_time < 1e6) {
        const Event e = events.top();
        events.pop();
        const double now = r.end_time = e.time;
        if (e.job) {  // a job finishes (or dies)
            if (o.poison.count(e.job->id)) {
                if (o.use_backoff)
                    q.change_visibility(e.job->receipt, now, backoff(e.job->receive_count, 10, 300, &rng));
            } else if (!crashed_jobs.count(e.job->receipt)) {
                ++r.processed[e.job->id];          // the side effect is done
                q.delete_message(e.job->receipt);  // ignored if the lease expired: stale receipt
            }
        } else if (q.messages.empty()) {
            continue;  // nothing left: the worker stops
        }
        const std::vector<Received> got = q.receive(now);
        if (got.empty()) {
            events.push({now + 1, ++tie, e.worker, {}});  // poll again later
            continue;
        }
        const Received& job = got[0];
        ++r.attempts[job.id];
        const double duration = std::max(0.1, o.work_time + rng.uniform(-o.work_jitter, o.work_jitter));
        working[job.id].push_back({now, now + duration});
        if (rng.random() < o.p_crash) crashed_jobs.insert(job.receipt);  // dies in the middle: never deletes
        events.push({now + duration, ++tie, e.worker, job});
    }
    for (auto& [id, spans] : working) {
        std::sort(spans.begin(), spans.end());
        for (std::size_t i = 1; i < spans.size(); ++i) r.overlaps += spans[i].first < spans[i - 1].second;
    }
    r.dlq = dlq.bodies();
    r.remaining = static_cast<int>(q.messages.size());
    return r;
}

// ---------------------------------------------------------------- simulation: the insurmountable backlog

enum class ServeOrder { Fifo, Lifo };

struct BacklogOptions {
    double headroom = 0.25;  ///< capacity = arrival_rate * (1 + headroom)
    ServeOrder order = ServeOrder::Fifo;
    int arrival_rate = 100;                                  ///< messages/s
    int outage_start = 60, outage_end = 120, horizon = 900;  ///< seconds
    double sla = 30;  ///< a message is on time if it is served within this many seconds
};
struct BacklogResult {
    std::vector<int> backlog = {};       ///< messages waiting at the end of each second
    double within_sla = 0;               ///< fraction of the served messages
    std::optional<int> drain_time = {};  ///< seconds after the outage until the backlog is gone
    int served = 0;
};

/// One-second steps. During the outage nothing is served. FIFO serves the oldest message first
/// (everyone after the outage waits behind the backlog); LIFO serves the newest first (fresh work
/// meets the SLA, the backlog waits or expires).
inline BacklogResult simulate_backlog(const BacklogOptions& o = {}) {
    BacklogResult r;
    std::deque<int> queue;  // arrival times, oldest first
    int on_time = 0;
    double can_serve = 0;  // keeps the fraction of a message for the next second
    for (int t = 0; t < o.horizon; ++t) {
        queue.insert(queue.end(), static_cast<std::size_t>(o.arrival_rate), t);
        if (t < o.outage_start || t >= o.outage_end) {
            can_serve += o.arrival_rate * (1 + o.headroom);
            const int n = static_cast<int>(can_serve);
            can_serve -= n;
            for (int i = 0; i < n && !queue.empty(); ++i) {
                const bool fifo = o.order == ServeOrder::Fifo;
                const int arrived = fifo ? queue.front() : queue.back();
                if (fifo) queue.pop_front();
                else queue.pop_back();
                on_time += t - arrived <= o.sla;
                ++r.served;
            }
        }
        r.backlog.push_back(static_cast<int>(queue.size()));
    }
    for (int t = o.outage_end; t < o.horizon && !r.drain_time; ++t)
        if (r.backlog[t] <= o.arrival_rate) r.drain_time = t - o.outage_end;
    r.within_sla = static_cast<double>(on_time) / std::max(1, r.served);
    return r;
}

}  // namespace messaging
