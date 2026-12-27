#pragma once
/// @file
/// Raft from scratch: leader election, log replication, commit, snapshots and a replicated
/// key-value store, on a deterministic simulated network that delays, drops, duplicates and
/// reorders messages, cuts links (partitions) and crashes/restarts servers.
///
/// The key idea (Ongaro & Ousterhout, "In Search of an Understandable Consensus Algorithm",
/// USENIX ATC 2014): one leader per term appends client commands to its log and replicates them;
/// an entry is committed once a majority stores it. Two rules make that safe across leader changes:
///   - the election restriction: a server votes only for a candidate whose log is at least as
///     up-to-date as its own, so every new leader already holds every committed entry;
///   - a leader commits only entries from its *current* term by counting replicas (Figure 8);
///     older entries become committed indirectly, when a later entry commits.
///
/// Every rule of the paper's Figure 2 is here (search for "Fig. 2"), plus InstallSnapshot
/// (Figure 13), client sessions for exactly-once commands, and three read paths: through the log,
/// ReadIndex, and leader leases (plus an unsafe "local" read used as a negative control).
/// SafetyMonitor checks the paper's safety properties on every step. Time is simulated (ms).
///
/// raft.cpp runs a 5-server cluster under faults and prints statistics.

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "common/dict.hpp"
#include "common/random.hpp"
#include "consensus/linearizability.hpp"  // Op: one client operation in a history, [invoke, response]

namespace consensus {

using Names = std::vector<std::string>;

// ---------------------------------------------------------------- the replicated state machine

/// What to do with the store: put(key, a), get(key), or cas(key, a, b): write b if the value is a.
struct Action {
    Kind kind = Kind::Get;
    std::string key;
    Value a{}, b{};
    bool operator==(const Action&) const = default;
};
/// An action on its way through the log: which client sent it, and that client's request number.
struct Command {
    std::string client;
    i64 seq = 0;
    Action action;
    bool operator==(const Command&) const = default;
};
struct Entry {
    i64 term = 0;
    std::optional<Command> command{};  ///< empty: the no-op of a new leader
    bool operator==(const Entry&) const = default;
};

/// The replicated state machine: a map, plus client sessions so that a command retried by a client
/// is applied once (Raft dissertation section 6.3). It is a plain value: a snapshot is a copy.
struct KVStore {
    struct Session {
        i64 seq = 0;   ///< the client's last command that was applied
        Value result;  ///< and what it answered
    };
    std::map<std::string, Value> data;
    std::map<std::string, Session> sessions;

    Value apply(const std::optional<Command>& command) {
        if (!command) return {};
        const auto last = sessions.find(command->client);
        if (last != sessions.end() && command->seq <= last->second.seq)  // duplicate: answer from the session
            return command->seq == last->second.seq ? last->second.result : Value{};
        const Value result = execute(command->action);
        sessions[command->client] = {command->seq, result};
        return result;
    }
    Value execute(const Action& x) {
        switch (x.kind) {
            case Kind::Put: data[x.key] = x.a; return "ok";
            case Kind::Get: return read(x.key);
            case Kind::Cas:
                if (read(x.key) != x.a) return false;
                data[x.key] = x.b;
                return true;
        }
        return {};
    }
    Value read(const std::string& key) const {
        const auto it = data.find(key);
        return it == data.end() ? Value{} : it->second;
    }
};

// ---------------------------------------------------------------- messages

struct RequestVote {
    i64 term;
    std::string candidate;
    i64 last_log_index, last_log_term;
};
struct RequestVoteReply {
    i64 term;
    bool granted;
};
struct AppendEntries {
    i64 term;
    std::string leader;
    i64 prev_index, prev_term;
    std::vector<Entry> entries;
    i64 leader_commit;
    i64 round;       ///< heartbeat round, echoed back: confirms leadership for ReadIndex
    double sent_at;  ///< echoed back: the start of a leader lease
};
struct AppendEntriesReply {
    i64 term;
    bool success;
    i64 match;  ///< on success: the follower's log matches the leader's up to here
    i64 hint;   ///< on failure: where the leader should retry (fast log backtracking)
    i64 round;
    double sent_at;
};
struct InstallSnapshot {
    i64 term;
    std::string leader;
    i64 last_index, last_term;
    KVStore state;
    i64 round;
    double sent_at;
};
struct InstallSnapshotReply {
    i64 term;
    i64 match;
    i64 round;
    double sent_at;
};
struct ClientRequest {
    Command command;
};
struct ClientReply {
    i64 seq;
    bool ok;
    Value result{};
    std::optional<std::string> leader_hint{};
};
using Message = std::variant<RequestVote, RequestVoteReply, AppendEntries, AppendEntriesReply, InstallSnapshot,
                             InstallSnapshotReply, ClientRequest, ClientReply>;

/// One function per message type: std::visit(Overloaded{[](const RequestVote& m) {...}, ...}, message).
template <class... F> struct Overloaded : F... {
    using F::operator()...;
};
template <class... F> Overloaded(F...) -> Overloaded<F...>;

// ---------------------------------------------------------------- simulation

/// Discrete-event simulator: a clock in milliseconds and a queue of things that will happen.
class Sim {
  public:
    double now = 0;

    void at(double t, std::function<void()> action) {
        queue_.push_back({t, scheduled_++, std::move(action)});
        std::push_heap(queue_.begin(), queue_.end(), later);
    }
    void after(double delay, std::function<void()> action) { at(now + delay, std::move(action)); }

    /// Run events up to t_end; return true early if stop() becomes true.
    bool run_until(double t_end, const std::function<bool()>& stop = {}) {
        while (!queue_.empty() && queue_.front().t <= t_end) {
            std::pop_heap(queue_.begin(), queue_.end(), later);
            const Event e = std::move(queue_.back());
            queue_.pop_back();
            now = e.t;
            e.action();
            if (stop && stop()) return true;
        }
        now = std::max(now, t_end);
        return false;
    }

  private:
    struct Event {
        double t;
        i64 seq;  // tie-breaker: equal times run in scheduling order (determinism)
        std::function<void()> action;
    };
    static bool later(const Event& a, const Event& b) { return std::tie(a.t, a.seq) > std::tie(b.t, b.seq); }
    std::vector<Event> queue_;  // a heap with the earliest event in front
    i64 scheduled_ = 0;
};

/// A duration in ms, drawn uniformly between two bounds.
struct Range {
    double lo = 0, hi = 0;
    double draw(Random& rng) const { return rng.uniform(lo, hi); }
};

/// Anything with an address on the network. A crashed endpoint receives nothing.
struct Endpoint {
    bool crashed = false;
    virtual void receive(const std::string& src, const Message& msg) = 0;
    Endpoint() = default;
    Endpoint(const Endpoint&) = delete;  // the network and the timers hold its address
    Endpoint& operator=(const Endpoint&) = delete;
    virtual ~Endpoint() = default;
};

struct NetworkConfig {
    Range delay = {1.0, 10.0};  ///< one way
    double drop = 0;            ///< probability that a message is lost
    double duplicate = 0;       ///< probability that it is delivered twice
    double long_delay = 0;      ///< probability of 50-200 ms more: a straggler, reorders badly
    /// If set: the one-way delay from src to dst, instead of the two fields above.
    std::function<double(const std::string& src, const std::string& dst, Random& rng)> delay_fn{};
    /// If positive: each sender's uplink in bytes/ms. Its messages leave one after another, so
    /// sending to many followers costs time.
    double bandwidth = 0;
};
inline constexpr double ENTRY_BYTES = 100;  ///< one log entry on the wire (bandwidth model)
inline constexpr double HEADER_BYTES = 60;  ///< fixed size of every RPC

/// Unreliable network. Each message gets an independent random delay, so messages are reordered;
/// it can be dropped, duplicated, or blocked by a cut link.
class Network {
  public:
    struct Stats {
        i64 sent = 0, delivered = 0, dropped = 0, duplicated = 0;
    };
    struct Traced {
        double t;
        std::string src, dst;
        Message msg;
        bool delivered;
    };

    Network(Sim& sim, Random rng, NetworkConfig cfg) : cfg(std::move(cfg)), rng(std::move(rng)), sim_(sim) {}

    NetworkConfig cfg;
    Random rng;
    Stats stats;
    std::vector<Traced>* trace = nullptr;  ///< if set, every message is recorded here

    void connect(const std::string& name, Endpoint& endpoint) { endpoints_[name] = &endpoint; }
    void cut(const std::string& a, const std::string& b) {
        cut_links_.insert({a, b});
        cut_links_.insert({b, a});
    }
    void mend(const std::string& a, const std::string& b) {
        cut_links_.erase({a, b});
        cut_links_.erase({b, a});
    }
    void heal() { cut_links_.clear(); }
    /// Only nodes in the same group can talk; endpoints in no group reach everyone.
    void partition(const std::vector<Names>& groups) {
        heal();
        for (std::size_t i = 0; i < groups.size(); ++i)
            for (std::size_t j = i + 1; j < groups.size(); ++j)
                for (const std::string& a : groups[i])
                    for (const std::string& b : groups[j]) cut(a, b);
    }

    void send(const std::string& src, const std::string& dst, const Message& msg) {
        ++stats.sent;
        if (cut_links_.count({src, dst}) || (cfg.drop > 0 && rng.random() < cfg.drop)) return lose(src, dst, msg);
        deliver_later(src, dst, msg);
        if (cfg.duplicate > 0 && rng.random() < cfg.duplicate) {
            ++stats.duplicated;
            deliver_later(src, dst, msg);
        }
    }

  private:
    void deliver_later(const std::string& src, const std::string& dst, const Message& msg) {
        sim_.after(delay(src, dst, msg), [this, src, dst, msg] {
            Endpoint& target = *endpoints_.at(dst);
            if (cut_links_.count({src, dst}) || target.crashed) return lose(src, dst, msg);
            ++stats.delivered;
            record(src, dst, msg, true);
            target.receive(src, msg);
        });
    }
    double delay(const std::string& src, const std::string& dst, const Message& msg) {
        double d = cfg.delay_fn ? cfg.delay_fn(src, dst, rng) : cfg.delay.draw(rng);
        if (!cfg.delay_fn && cfg.long_delay > 0 && rng.random() < cfg.long_delay) d += rng.uniform(50.0, 200.0);
        if (cfg.bandwidth > 0) {
            const auto* append = std::get_if<AppendEntries>(&msg);
            const double entries = append ? static_cast<double>(append->entries.size()) : 0;
            double& free_at = uplink_free_[src];
            free_at = std::max(sim_.now, free_at) + (HEADER_BYTES + ENTRY_BYTES * entries) / cfg.bandwidth;
            d += free_at - sim_.now;
        }
        return d;
    }
    void lose(const std::string& src, const std::string& dst, const Message& msg) {
        ++stats.dropped;
        record(src, dst, msg, false);
    }
    void record(const std::string& src, const std::string& dst, const Message& msg, bool delivered) {
        if (trace) trace->push_back({sim_.now, src, dst, msg, delivered});
    }

    Sim& sim_;
    std::map<std::string, Endpoint*> endpoints_;
    std::set<std::pair<std::string, std::string>> cut_links_;
    std::map<std::string, double> uplink_free_;  // when each sender's uplink has sent everything
};

// ---------------------------------------------------------------- safety monitor

class RaftNode;

/// Checks Raft's safety properties (paper Figure 3) as the simulation runs: the servers report
/// every election, commit, truncation and applied entry.
class SafetyMonitor {
  public:
    struct Committed {
        Entry entry;
        i64 term;  ///< the lowest term in which a server knew it to be committed
    };
    Dict<i64, std::string> leaders;                 ///< by term
    Dict<i64, double> elected_at;                   ///< by term: the simulated time of the election
    std::map<i64, Committed> committed;             ///< by log index
    std::map<i64, std::optional<Command>> applied;  ///< by log index
    std::vector<std::string> violations;

    void on_leader(const RaftNode& node);
    void on_commit(const RaftNode& node, i64 old_index, i64 new_index);
    void on_truncate(const RaftNode& node, i64 index);
    void on_apply(const RaftNode& node, i64 index, const Entry& entry);
};

// ---------------------------------------------------------------- the server

enum class ReadMode { Log, ReadIndex, Lease, Local };  ///< Local is unsafe: a negative control
inline std::string name(ReadMode m) {
    static const Names names = {"log", "readindex", "lease", "local"};
    return names[static_cast<std::size_t>(m)];
}

struct RaftConfig {
    Range election_timeout = {150.0, 300.0};
    double heartbeat = 50.0;
    int max_batch = 64;      ///< entries per AppendEntries
    double fsync = 0;        ///< ms to make an append durable before acknowledging it
    int snapshot_every = 0;  ///< compact the log every N applied entries (0 = never)
    ReadMode read_mode = ReadMode::Log;
    double lease_fraction = 0.9;  ///< lease = this x the minimum election timeout (clock-drift margin)
    bool noop_on_elect = true;    ///< a new leader appends a no-op to commit its predecessors' entries
    // The safety rules. Switching one off is a negative control for the check.
    bool election_restriction = true;
    bool commit_only_current_term = true;
    bool persist_vote = true;
};

enum class State { Follower, Candidate, Leader };
inline std::string name(State s) {
    return s == State::Follower ? "follower" : s == State::Candidate ? "candidate" : "leader";
}

/// What a leader knows about one follower.
struct Progress {
    i64 next_index = 1;                ///< the next entry to send
    i64 match_index = 0;               ///< the highest entry known to be stored there
    std::optional<double> inflight{};  ///< when the RPC that is still unanswered was sent
    i64 acked_round = 0;               ///< the latest heartbeat round it answered
    double acked_sent_at = -INF;       ///< and when the leader had sent that message
};

/// One Raft server. Methods that start with an underscore are the inside of the protocol.
class RaftNode : public Endpoint {
  public:
    RaftNode(std::string id, const Names& ids, Sim& sim, Network& net, const RaftConfig& cfg, Random rng,
             SafetyMonitor& monitor)
        : id(std::move(id)), majority(ids.size() / 2 + 1), sim(sim), net(net), cfg(cfg), fsync(cfg.fsync),
          rng_(std::move(rng)), monitor_(monitor) {
        for (const std::string& p : ids)
            if (p != this->id) peers.push_back(p);
        _reset_volatile();
    }

    const std::string id;
    Names peers;
    const std::size_t majority;
    Sim& sim;
    Network& net;
    const RaftConfig& cfg;
    double fsync;  ///< this server's disk (cfg.fsync unless a test gives it a slower one)

    // Persistent state (Fig. 2): survives crashes ("updated on stable storage before responding to
    // RPCs"; in this simulation every handler runs atomically).
    i64 current_term = 0;
    std::optional<std::string> voted_for;
    std::vector<Entry> log;  ///< entries snap_index + 1 .. last_index()
    i64 snap_index = 0, snap_term = 0;
    KVStore snap_state;

    // Volatile state: gone after a crash.
    State state = State::Follower;
    std::optional<std::string> leader_id;
    i64 commit_index = 0, last_applied = 0;
    KVStore kv;
    Dict<std::string, Progress> followers;  ///< leader only

    struct Stats {
        i64 elections = 0, snapshots_sent = 0, snapshots_installed = 0;
    } stats;

    // ---- log helpers (absolute 1-based indexes; the prefix up to snap_index is compacted)

    i64 last_index() const { return snap_index + std::ssize(log); }
    i64 last_term() const { return log.empty() ? snap_term : log.back().term; }
    /// The entry at `index`; empty if it is compacted or does not exist.
    std::optional<Entry> entry(i64 index) const {
        if (index <= snap_index || index > last_index()) return {};
        return log[static_cast<std::size_t>(index - snap_index - 1)];
    }
    /// The term of the entry at `index`, also for the last compacted one; empty if unknown.
    std::optional<i64> term_at(i64 index) const {
        if (index == snap_index) return snap_term;
        if (index < snap_index || index > last_index()) return {};
        return log[static_cast<std::size_t>(index - snap_index - 1)].term;
    }

    // ---- lifecycle

    void start() { _reset_election_timer(); }
    void crash() {
        crashed = true;
        ++timer_gen_;  // every pending timer of this incarnation is now stale
    }
    void restart() {
        crashed = false;
        if (!cfg.persist_vote) voted_for.reset();  // BUG on purpose (negative control): forgets its vote
        _reset_volatile();
        // A restarted server forgot when it last heard from a leader. With leases it waits one minimum
        // election timeout before voting, so that no live lease is violated.
        if (cfg.read_mode == ReadMode::Lease) vote_blocked_until_ = sim.now + cfg.election_timeout.lo;
        _reset_election_timer();
    }
    void receive(const std::string& src, const Message& msg) override {
        std::visit(Overloaded{
                       [&](const RequestVote& m) { _on_request_vote(src, m); },
                       [&](const RequestVoteReply& m) { _on_request_vote_reply(src, m); },
                       [&](const AppendEntries& m) { _on_append_entries(src, m); },
                       [&](const AppendEntriesReply& m) { _on_append_reply(src, m); },
                       [&](const InstallSnapshot& m) { _on_install_snapshot(src, m); },
                       [&](const InstallSnapshotReply& m) { _on_install_snapshot_reply(src, m); },
                       [&](const ClientRequest& m) { _on_client_request(src, m.command); },
                       [](const ClientReply&) {},  // servers never get one
                   },
                   msg);
    }

    /// Leader only: append a command and start replicating it; returns its log index.
    i64 propose(const Command& command) {
        _append({current_term, command});
        _replicate_now();
        return last_index();
    }

    // ---- elections (Fig. 2, "Candidates" and "RequestVote RPC")

    /// Convert to candidate (Fig. 2): increment currentTerm, vote for self, reset the election timer,
    /// and send RequestVote with the index and term of the last log entry to all other servers. A
    /// cluster of one wins at once. README section 5; graded by check sections 1-4 (elections,
    /// liveness and every scripted scenario).
    void start_election() {
        state = State::Candidate;
        ++current_term;
        voted_for = id;
        leader_id.reset();
        votes_ = {id};
        ++stats.elections;
        _reset_election_timer();
        for (const std::string& p : peers) net.send(id, p, RequestVote{current_term, id, last_index(), last_term()});
        if (votes_.size() >= majority) _become_leader();
    }

  private:
    /// All servers: if an RPC request or response contains term T > currentTerm: set currentTerm = T,
    /// convert to follower.
    void _step_down(i64 term) {
        if (term > current_term) {
            current_term = term;
            voted_for.reset();
        }
        if (state == State::Leader) _fail_pending();
        if (state != State::Follower) {
            state = State::Follower;
            _reset_election_timer();
        }
    }

    /// The election restriction (section 5.4.1): compare last terms, then lengths.
    bool _log_up_to_date(const RequestVote& m) const {
        if (!cfg.election_restriction) return true;
        return std::pair(m.last_log_term, m.last_log_index) >= std::pair(last_term(), last_index());
    }

    /// RequestVote receiver (Fig. 2): adopt a higher term, then grant if and only if m.term ==
    /// currentTerm, votedFor is empty or the candidate, and _log_up_to_date(m). On a grant, persist
    /// votedFor and reset the election timer. Always reply RequestVoteReply{term, granted}.
    /// Lease mode: ignore it while a leader was heard within a minimum election timeout.
    /// README sections 5 and 7; graded by check sections 1-4 (Election Safety, Leader Completeness,
    /// the election-restriction negative control).
    void _on_request_vote(const std::string& src, const RequestVote& m) {
        if (m.term > current_term) {
            const bool heard_leader = sim.now - last_heard_ < cfg.election_timeout.lo;
            if (cfg.read_mode == ReadMode::Lease &&
                (state == State::Leader || heard_leader || sim.now < vote_blocked_until_))
                return;  // a leader is (probably) alive: ignore, so that its lease stays valid
            _step_down(m.term);
        }
        const bool free_to_vote = !voted_for || voted_for == m.candidate;
        const bool granted = m.term == current_term && free_to_vote && _log_up_to_date(m);
        if (granted) {
            voted_for = m.candidate;
            _reset_election_timer();
        }
        net.send(id, src, RequestVoteReply{current_term, granted});
    }

    void _on_request_vote_reply(const std::string& src, const RequestVoteReply& m) {
        if (m.term > current_term) return _step_down(m.term);
        if (state != State::Candidate || m.term != current_term || !m.granted) return;
        votes_.insert(src);
        if (votes_.size() >= majority) _become_leader();
    }

    void _become_leader() {
        state = State::Leader;
        leader_id = id;
        followers.clear();
        for (const std::string& p : peers) followers[p].next_index = last_index() + 1;
        persisted_ = last_index();
        monitor_.on_leader(*this);
        if (cfg.noop_on_elect) _append({current_term});
        ++timer_gen_;  // stops the election timer
        _broadcast();
        _heartbeat_later();
        if (peers.empty()) _advance_commit();
    }

    // ---- replication (Fig. 2, "Leaders" and "AppendEntries RPC")

    void _append(const Entry& e) {
        log.push_back(e);
        if (fsync <= 0) {
            persisted_ = last_index();
            return;
        }
        sim.after(fsync, [this, index = last_index(), term = current_term] {
            if (crashed || current_term != term || state != State::Leader) return;
            persisted_ = std::max(persisted_, index);
            _advance_commit();
        });
    }

    /// One heartbeat round: AppendEntries (maybe empty) to every follower.
    void _broadcast() {
        ++round_;
        for (const std::string& p : peers) _send_append(p);
    }

    void _send_append(const std::string& p) {
        Progress& f = followers.at(p);
        f.inflight = sim.now;
        const i64 prev = f.next_index - 1;
        if (prev < snap_index) {  // the entries it needs are compacted
            ++stats.snapshots_sent;
            net.send(id, p, InstallSnapshot{current_term, id, snap_index, snap_term, snap_state, round_, sim.now});
            return;
        }
        const i64 prev_term = term_at(prev).value();
        const auto first = log.begin() + (prev - snap_index);
        const auto last = first + std::min<i64>(cfg.max_batch, log.end() - first);
        net.send(id, p, AppendEntries{current_term, id, prev, prev_term, {first, last}, commit_index, round_, sim.now});
    }

    /// Send new entries at once, but keep one RPC in flight per follower (until it looks lost).
    void _replicate_now() {
        for (const std::string& p : peers) {
            const std::optional<double> sent = followers.at(p).inflight;
            if (!sent || sim.now - *sent >= cfg.heartbeat) _send_append(p);
        }
    }

    /// Common start of AppendEntries and InstallSnapshot on the receiver.
    bool _accept_leader(i64 term, const std::string& leader) {
        if (term < current_term) return false;
        // A candidate steps down too when it hears from the leader of its own term.
        if (term > current_term || state != State::Follower) _step_down(term);
        leader_id = leader;
        last_heard_ = sim.now;
        _reset_election_timer();
        return true;
    }

    /// AppendEntries receiver (Fig. 2 steps 1-5): reject a stale term; reject unless the log holds
    /// prev_index with prev_term (hint = first index of the conflicting term); truncate only at the
    /// first entry whose term differs (a delayed or duplicated RPC must never cut acknowledged
    /// entries), append the rest, set commitIndex = min(leaderCommit, last new index). Reply with
    /// match = prev_index + number of entries. README section 6; graded by check sections 1-3 (Log
    /// Matching, State Machine Safety, convergence).
    void _on_append_entries(const std::string& src, const AppendEntries& m) {
        // 1. Reply false if term < currentTerm.
        if (!_accept_leader(m.term, m.leader)) return _reply_append(src, m, false, 0, 0);
        // 2. Reply false if the log has no entry at prevLogIndex whose term matches prevLogTerm.
        if (m.prev_index > last_index()) return _reply_append(src, m, false, 0, last_index() + 1);
        if (m.prev_index >= snap_index && term_at(m.prev_index) != m.prev_term) {
            i64 hint = m.prev_index;  // go back over the whole conflicting term in one round trip
            while (hint - 1 > snap_index && term_at(hint - 1) == term_at(m.prev_index)) --hint;
            return _reply_append(src, m, false, 0, hint);
        }
        // 3./4. Delete conflicting entries and all that follow; append new ones. Entries that already
        // match are left alone: a delayed, reordered RPC must never truncate the log.
        i64 index = m.prev_index;
        for (const Entry& e : m.entries) {
            ++index;
            if (index <= snap_index) continue;  // already compacted into the snapshot (and so committed)
            if (index <= last_index()) {
                if (term_at(index) == e.term) continue;
                monitor_.on_truncate(*this, index);
                log.erase(log.begin() + (index - snap_index - 1), log.end());
            }
            log.push_back(e);
        }
        // 5. If leaderCommit > commitIndex, set commitIndex = min(leaderCommit, last new entry).
        const i64 last_new = m.prev_index + std::ssize(m.entries);
        if (m.leader_commit > commit_index) _set_commit(std::min(m.leader_commit, last_new));
        _reply_append(src, m, true, last_new, 0);
    }

    void _reply_append(const std::string& src, const AppendEntries& m, bool success, i64 match, i64 hint) {
        const AppendEntriesReply reply{current_term, success, match, hint, m.round, m.sent_at};
        if (!success || m.entries.empty() || fsync <= 0) return net.send(id, src, reply);
        sim.after(fsync, [this, src, reply] {  // acknowledge entries only when they are on disk
            if (!crashed) net.send(id, src, reply);
        });
    }

    void _on_append_reply(const std::string& src, const AppendEntriesReply& m) {
        if (m.term > current_term) return _step_down(m.term);
        if (state != State::Leader || m.term != current_term) return;  // a stale reply from an older term
        Progress& f = followers.at(src);
        _note_ack(f, m.round, m.sent_at);
        if (m.success) {
            _note_match(src, m.match);
        } else {
            // Decrement nextIndex and retry, but never below what is known to match: replies arrive
            // reordered, so a stale failure must not undo progress.
            f.next_index = std::max(f.match_index + 1, std::min(f.next_index, m.hint));
            _send_append(src);
        }
        _serve_reads();
    }

    void _note_ack(Progress& f, i64 round, double sent_at) {
        f.inflight.reset();
        f.acked_round = std::max(f.acked_round, round);
        f.acked_sent_at = std::max(f.acked_sent_at, sent_at);
    }
    /// The follower stores our log up to `match`: commit what a majority has, then send it the rest.
    void _note_match(const std::string& src, i64 match) {
        Progress& f = followers.at(src);
        f.match_index = std::max(f.match_index, match);
        f.next_index = std::max(f.next_index, f.match_index + 1);
        _advance_commit();
        if (f.next_index <= last_index()) _send_append(src);
    }

    /// If there exists an N > commitIndex such that a majority of matchIndex[i] >= N, and log[N].term
    /// == currentTerm: set commitIndex = N (Fig. 2). The leader counts itself with what is on its own
    /// disk (persisted_). README sections 6 and 7; graded by check sections 1-4 (every commit, and the
    /// Figure 8 scenario).
    void _advance_commit() {
        std::vector<i64> matches = {persisted_};
        for (const auto& [p, f] : followers) matches.push_back(f.match_index);
        std::sort(matches.rbegin(), matches.rend());  // largest first
        const i64 n = matches[majority - 1];          // the highest index stored on a majority
        if (n <= commit_index) return;
        if (cfg.commit_only_current_term && term_at(n) != current_term)
            return;  // Figure 8: never commit an older term's entry by counting replicas
        _set_commit(n);
    }

    void _set_commit(i64 n) {
        if (n <= commit_index) return;
        monitor_.on_commit(*this, commit_index, n);
        commit_index = n;
        _apply();
    }

    /// If commitIndex > lastApplied: increment lastApplied, apply log[lastApplied].
    void _apply() {
        while (last_applied < commit_index) {
            const Entry e = entry(++last_applied).value();
            const Value result = kv.apply(e.command);
            monitor_.on_apply(*this, last_applied, e);
            const auto waiting = pending_writes_.extract(last_applied);
            if (waiting && state == State::Leader && e.command == waiting.mapped())
                net.send(id, e.command->client, ClientReply{e.command->seq, true, result, id});
        }
        if (cfg.snapshot_every && last_applied - snap_index >= cfg.snapshot_every) _take_snapshot();
        _serve_reads();
    }

    // ---- log compaction (Figure 13, InstallSnapshot)

    void _take_snapshot() {
        snap_term = term_at(last_applied).value();
        log.erase(log.begin(), log.begin() + (last_applied - snap_index));
        snap_index = last_applied;
        snap_state = kv;
    }

    void _on_install_snapshot(const std::string& src, const InstallSnapshot& m) {
        if (!_accept_leader(m.term, m.leader))
            return net.send(id, src, InstallSnapshotReply{current_term, 0, m.round, m.sent_at});
        if (m.last_index > snap_index) {
            // If our log agrees with the snapshot, keep what follows it; otherwise discard everything.
            const bool agrees = term_at(m.last_index) == m.last_term;
            log.erase(log.begin(), agrees ? log.begin() + (m.last_index - snap_index) : log.end());
            snap_index = m.last_index, snap_term = m.last_term, snap_state = m.state;
            if (last_applied < m.last_index) {
                kv = m.state;
                last_applied = m.last_index;
            }
            commit_index = std::max(commit_index, m.last_index);
            ++stats.snapshots_installed;
            _apply();
        }
        net.send(id, src, InstallSnapshotReply{current_term, m.last_index, m.round, m.sent_at});
    }

    void _on_install_snapshot_reply(const std::string& src, const InstallSnapshotReply& m) {
        if (m.term > current_term) return _step_down(m.term);
        if (state != State::Leader || m.term != current_term) return;
        _note_ack(followers.at(src), m.round, m.sent_at);
        _note_match(src, m.match);
        _serve_reads();
    }

    // ---- clients: writes go through the log; reads take one of four paths

    void _on_client_request(const std::string& src, const Command& c) {
        if (state != State::Leader) return net.send(id, src, ClientReply{c.seq, false, {}, leader_id});
        if (c.action.kind == Kind::Get && cfg.read_mode != ReadMode::Log) return _read(src, c);
        pending_writes_[propose(c)] = c;
        if (peers.empty()) _advance_commit();
    }

    /// Only a leader that committed an entry of its own term knows the latest commit point: its
    /// predecessors may have committed entries that it does not know to be committed.
    bool _committed_in_term() const { return term_at(commit_index) == current_term; }

    bool _lease_valid() const {
        std::vector<double> acks = {sim.now};
        for (const auto& [p, f] : followers) acks.push_back(f.acked_sent_at);
        std::sort(acks.rbegin(), acks.rend());
        const double lease_start = acks[majority - 1];  // a majority acknowledged a message sent then
        return sim.now < lease_start + cfg.lease_fraction * cfg.election_timeout.lo;
    }

    void _read(const std::string& src, const Command& c) {
        const auto answer = [&] { net.send(id, src, ClientReply{c.seq, true, kv.read(c.action.key), id}); };
        // UNSAFE: a deposed leader that does not know it yet serves stale data.
        if (cfg.read_mode == ReadMode::Local) return answer();
        if (!_committed_in_term()) return net.send(id, src, ClientReply{c.seq, false, {}, id});  // retry shortly
        if (cfg.read_mode == ReadMode::Lease && _lease_valid()) return answer();
        // ReadIndex (dissertation 6.4): remember commitIndex, confirm leadership with a fresh heartbeat
        // round acknowledged by a majority, wait until applied, then answer.
        pending_reads_.push_back({commit_index, round_ + 1, src, c});
        _broadcast();
    }

    void _serve_reads() {
        if (pending_reads_.empty() || state != State::Leader) return;
        std::vector<i64> rounds = {round_};
        for (const auto& [p, f] : followers) rounds.push_back(f.acked_round);
        std::sort(rounds.rbegin(), rounds.rend());
        const i64 confirmed = rounds[majority - 1];
        std::vector<PendingRead> still;
        for (const PendingRead& r : pending_reads_) {
            const bool ready = r.round <= confirmed && last_applied >= r.read_index;
            if (ready) net.send(id, r.src, ClientReply{r.command.seq, true, kv.read(r.command.action.key), id});
            else still.push_back(r);
        }
        pending_reads_ = still;
    }

    /// On losing leadership, tell waiting clients to retry elsewhere. A write may still commit later;
    /// the client's retry is deduplicated by its session.
    void _fail_pending() {
        for (const auto& [index, c] : pending_writes_) net.send(id, c.client, ClientReply{c.seq, false});
        for (const PendingRead& r : pending_reads_) net.send(id, r.src, ClientReply{r.command.seq, false});
        pending_writes_.clear();
        pending_reads_.clear();
    }

    // ---- timers

    void _reset_election_timer() {
        const int gen = ++timer_gen_;
        sim.after(cfg.election_timeout.draw(rng_), [this, gen] {
            if (gen == timer_gen_ && !crashed && state != State::Leader) start_election();
        });
    }
    void _heartbeat_later() {
        sim.after(cfg.heartbeat, [this, gen = timer_gen_] {
            if (gen != timer_gen_ || crashed || state != State::Leader) return;
            _broadcast();
            _heartbeat_later();
        });
    }

    void _reset_volatile() {
        state = State::Follower;
        leader_id.reset();
        commit_index = last_applied = snap_index;
        kv = snap_state;
        followers.clear();
        votes_.clear();
        persisted_ = last_index();
        round_ = 0;
        pending_writes_.clear();
        pending_reads_.clear();
        last_heard_ = vote_blocked_until_ = -INF;
    }

    struct PendingRead {
        i64 read_index, round;
        std::string src;
        Command command;
    };
    Random rng_;
    SafetyMonitor& monitor_;
    int timer_gen_ = 0;  // a timer that was started with an older number is stale
    std::set<std::string> votes_;
    i64 persisted_ = 0;                       // how much of the leader's own log is on its disk
    i64 round_ = 0;                           // heartbeat rounds sent
    std::map<i64, Command> pending_writes_;   // by log index: commands whose client waits for an answer
    std::vector<PendingRead> pending_reads_;  // reads that wait for a confirmed heartbeat round
    double last_heard_ = -INF;                // when a leader last wrote to us
    double vote_blocked_until_ = -INF;
};

inline void SafetyMonitor::on_leader(const RaftNode& node) {
    const i64 term = node.current_term;
    if (leaders.contains(term) && leaders.at(term) != node.id)
        violations.push_back(f("Election Safety: {} and {} both lead term {}", leaders.at(term), node.id, term));
    leaders[term] = node.id;
    elected_at[term] = node.sim.now;
    for (const auto& [index, c] : committed)
        if (c.term < term && index > node.snap_index && node.entry(index) != c.entry)
            violations.push_back(f("Leader Completeness: {} (term {}) lacks committed index {}", node.id, term, index));
}
inline void SafetyMonitor::on_commit(const RaftNode& node, i64 old_index, i64 new_index) {
    for (i64 i = std::max(old_index, node.snap_index) + 1; i <= new_index; ++i) {
        const Entry e = node.entry(i).value();
        const auto [it, is_new] = committed.try_emplace(i, Committed{e, node.current_term});
        if (it->second.entry != e) violations.push_back(f("Commit Safety: two different entries committed at {}", i));
        else it->second.term = std::min(it->second.term, node.current_term);
    }
}
inline void SafetyMonitor::on_truncate(const RaftNode& node, i64 index) {
    const auto it = committed.find(index);
    if (it != committed.end() && node.entry(index) == it->second.entry)
        violations.push_back(f("{} overwrote committed entry at index {}", node.id, index));
}
inline void SafetyMonitor::on_apply(const RaftNode& node, i64 index, const Entry& entry) {
    const auto it = applied.find(index);
    if (it != applied.end() && it->second != entry.command)
        violations.push_back(
            f("State Machine Safety: index {} applied as two different commands ({})", index, node.id));
    applied[index] = entry.command;
}

// ---------------------------------------------------------------- the cluster

struct ClusterConfig {
    int n = 5;
    i64 seed = 0;
    RaftConfig raft{};
    NetworkConfig net{};
};

/// N running Raft servers S1, S2, ... on one simulated network, with fault-injection helpers and
/// the history of what clients did.
class Cluster {
  public:
    explicit Cluster(const ClusterConfig& c = {}) : cfg(c.raft), rng(c.seed), net(sim, fork_rng(), c.net) {
        for (int i = 1; i <= c.n; ++i) ids.push_back("S" + std::to_string(i));
        for (const std::string& id : ids)
            net.connect(id, nodes.emplace_back(id, ids, sim, net, cfg, fork_rng(), monitor));
        for (RaftNode& nd : nodes) nd.start();
    }

    RaftConfig cfg;  ///< the servers read it all the time: a change takes effect at once
    Random rng;      ///< every other random stream is forked from this one
    Sim sim;
    Network net;
    SafetyMonitor monitor;
    Names ids;
    std::deque<RaftNode> nodes;  ///< a deque never moves its elements: timers hold their addresses
    std::vector<Op> history;
    int crashes = 0, partitions = 0;

    /// A stream of its own for each part, so that a change in one does not shift the draws of another.
    Random fork_rng() { return Random(rng.random()); }
    RaftNode& node(const std::string& id) {
        for (RaftNode& nd : nodes)
            if (nd.id == id) return nd;
        throw std::out_of_range("no server " + id);
    }

    // ---- faults

    void crash(const std::string& id) {
        ++crashes;
        node(id).crash();
    }
    void restart(const std::string& id) { node(id).restart(); }
    void partition(const std::vector<Names>& groups) {
        ++partitions;
        net.partition(groups);
    }
    void heal() { net.heal(); }

    // ---- observation

    bool run(double ms, const std::function<bool()>& stop = {}) { return sim.run_until(sim.now + ms, stop); }

    /// The live leader with the highest term, or nullptr.
    RaftNode* leader() {
        RaftNode* best = nullptr;
        for (RaftNode& nd : nodes)
            if (nd.state == State::Leader && !nd.crashed && (!best || nd.current_term > best->current_term)) best = &nd;
        return best;
    }
    /// A live leader that has committed an entry of its own term (so it can serve), or nullptr.
    RaftNode* stable_leader() {
        RaftNode* lead = leader();
        return lead && lead->term_at(lead->commit_index) == lead->current_term ? lead : nullptr;
    }
    /// Log Matching: if two logs contain an entry with the same index and term, the logs are
    /// identical in all entries up through that index.
    std::vector<std::string> log_matching_violations() const {
        std::vector<std::string> out;
        for (std::size_t i = 0; i < nodes.size(); ++i)
            for (std::size_t j = i + 1; j < nodes.size(); ++j) {
                const RaftNode &a = nodes[i], &b = nodes[j];
                const i64 lo = std::max(a.snap_index, b.snap_index) + 1;
                i64 same = std::min(a.last_index(), b.last_index());
                while (same >= lo && a.term_at(same) != b.term_at(same)) --same;
                for (i64 k = lo; k <= same; ++k)
                    if (a.entry(k) != b.entry(k)) {
                        out.push_back(f("Log Matching: {}/{} differ at {} but agree at {}", a.id, b.id, k, same));
                        break;
                    }
            }
        return out;
    }

    // ---- values for the clients

    i64 unique_value() { return ++values_; }
    /// One of the last three values that a client saw for this key: a CAS from it often succeeds.
    Value recent_value(const std::string& key, Random& client_rng) {
        const std::deque<Value>& seen = recent_[key];
        return seen.empty() ? Value{} : client_rng.choice(seen);
    }
    void on_client_done(const Op& op) {
        if (op.kind == Kind::Cas) return;
        std::deque<Value>& seen = recent_[op.key];
        seen.push_back(op.kind == Kind::Get ? op.result : op.a);
        if (seen.size() > 3) seen.pop_front();
    }

  private:
    i64 values_ = 0;
    std::map<std::string, std::deque<Value>> recent_;
};

// ---------------------------------------------------------------- clients

struct ClientConfig {
    Names keys = {"x", "y"};
    double retry = 60.0;            ///< ms without an answer before it asks another server
    double deadline = 1200.0;       ///< ms before it gives an operation up
    Range think = {0.0, 20.0};      ///< pause between two operations
    double stop_at = INF;           ///< no new operation after this time
    Names servers{};                ///< the servers it knows (empty: all)
    double gets = 0.4, puts = 0.4;  ///< fraction of the operations; the rest is CAS
};

/// A closed-loop client: one outstanding operation, retried (with the same session number) on other
/// servers until it succeeds or its deadline passes, then abandoned as indeterminate.
class Client : public Endpoint {
  public:
    Client(std::string id, Cluster& cluster, Random rng, ClientConfig cfg = {})
        : id(std::move(id)), cluster_(cluster), rng_(std::move(rng)), cfg_(std::move(cfg)) {
        if (cfg_.servers.empty()) cfg_.servers = cluster.ids;
        target_ = rng_.choice(cfg_.servers);
        cluster.net.connect(this->id, *this);
    }
    const std::string id;
    std::vector<Op> done;  ///< its answered operations

    void start(double delay = 0) { next_after(delay + cfg_.think.draw(rng_)); }

    void receive(const std::string& src, const Message& msg) override {
        const auto& m = std::get<ClientReply>(msg);
        if (!pending_ || m.seq != seq_) return;  // a late or duplicated reply to an older request
        ++gen_;
        if (m.ok) {
            Op& op = cluster_.history[*pending_];
            op.response = cluster_.sim.now, op.result = m.result;
            done.push_back(op);
            cluster_.on_client_done(op);
            pending_.reset();
            return next_after(cfg_.think.draw(rng_));
        }
        if (m.leader_hint) {
            target_ = *m.leader_hint;  // follow the redirect
        } else {
            Names others = cfg_.servers;
            std::erase(others, src);
            target_ = rng_.choice(others.empty() ? cfg_.servers : others);
        }
        cluster_.sim.after(5.0, [this, gen = gen_] {
            if (gen == gen_ && pending_) send();
        });
    }

  private:
    void next_after(double delay) {
        cluster_.sim.after(delay, [this] { next(); });
    }
    void next() {
        if (cluster_.sim.now >= cfg_.stop_at) return;
        action_ = {Kind::Get, rng_.choice(cfg_.keys)};
        const double r = rng_.random();
        if (r >= cfg_.gets + cfg_.puts) {
            action_.kind = Kind::Cas;
            action_.a = cluster_.recent_value(action_.key, rng_);
            action_.b = cluster_.unique_value();
        } else if (r >= cfg_.gets) {
            action_.kind = Kind::Put;
            action_.a = cluster_.unique_value();
        }
        ++seq_;
        pending_ = cluster_.history.size();
        cluster_.history.push_back({id, action_.kind, action_.key, action_.a, action_.b, cluster_.sim.now});
        send();
    }
    void send() {
        const int gen = ++gen_;
        cluster_.net.send(id, target_, ClientRequest{{id, seq_, action_}});
        cluster_.sim.after(cfg_.retry, [this, gen] {
            if (gen == gen_ && pending_) on_timeout();
        });
    }
    void on_timeout() {
        if (cluster_.sim.now - cluster_.history[*pending_].invoke > cfg_.deadline) {
            pending_.reset();  // give up: the operation stays open forever in the history
            return next_after(cfg_.think.draw(rng_));
        }
        target_ = rng_.choice(cfg_.servers);
        send();
    }

    Cluster& cluster_;
    Random rng_;
    ClientConfig cfg_;
    std::string target_;
    i64 seq_ = 0;
    Action action_;
    std::optional<std::size_t> pending_;  // position in the history of the operation it waits for
    int gen_ = 0;                         // a timer that was started with an older number is stale
};

// ---------------------------------------------------------------- fuzzing

struct FuzzOptions {
    int n = 5;
    RaftConfig raft{};
    double fault_ms = 2500.0;  ///< how long faults are injected
    int n_clients = 3;
    double heal_limit = 3000.0;  ///< how long a leader may take after everything heals
};
struct FuzzResult {
    std::vector<std::string> violations;
    std::optional<double> liveness_ms;  ///< from healing until a leader can commit; empty: over the limit
    bool converged = false;             ///< all servers ended with the same data
    i64 terms = 0, leaders = 0, committed = 0, snapshots = 0, crashes = 0, partitions = 0;
    std::vector<Op> history;
    Network::Stats net;
};
/// One randomized run: a fault phase (partitions, isolated leaders, crashes/restarts, message loss,
/// duplicates, stragglers that reorder), then everything heals and we measure how long until a
/// leader can commit again.
inline FuzzResult fuzz_run(i64 seed, const FuzzOptions& o = {}) {
    Random rng(seed * 7919 + 1);
    const double drop = rng.choice(std::vector{0.0, 0.02, 0.1});
    const NetworkConfig faulty{.delay = {1.0, 12.0}, .drop = drop, .duplicate = 0.02, .long_delay = 0.03};
    Cluster cl({.n = o.n, .seed = seed, .raft = o.raft, .net = faulty});
    std::deque<Client> clients;
    for (int i = 1; i <= o.n_clients; ++i)
        clients.emplace_back("c" + std::to_string(i), cl, cl.fork_rng(), ClientConfig{.stop_at = o.fault_ms});
    for (Client& c : clients) c.start(300.0);

    for (double t = 0; t < o.fault_ms;) {
        t += rng.uniform(60.0, 400.0);
        cl.sim.run_until(std::min(t, o.fault_ms));
        const double r = rng.random();
        Names up, down;
        for (const RaftNode& nd : cl.nodes) (nd.crashed ? down : up).push_back(nd.id);
        if (r < 0.25) {  // split the servers into two random groups
            Names ids = cl.ids;
            rng.shuffle(ids);
            const auto middle = ids.begin() + rng.randint(1, o.n / 2);
            cl.partition({Names(ids.begin(), middle), Names(middle, ids.end())});
        } else if (r < 0.35 && cl.leader()) {  // isolate the leader
            const std::string lead = cl.leader()->id;
            Names others = cl.ids;
            std::erase(others, lead);
            cl.partition({Names{lead}, others});
        } else if (r < 0.55) {
            cl.heal();
        } else if (r < 0.75 && static_cast<int>(down.size()) < o.n - 1) {
            cl.crash(rng.choice(up));
        } else if (!down.empty()) {
            cl.restart(rng.choice(down));
        }
    }
    cl.sim.run_until(o.fault_ms);

    for (RaftNode& nd : cl.nodes)  // heal: restart everyone, reconnect, stop losing messages
        if (nd.crashed) nd.restart();
    cl.heal();
    cl.net.cfg.drop = cl.net.cfg.duplicate = cl.net.cfg.long_delay = 0;
    const double healed_at = cl.sim.now;
    FuzzResult out;
    if (cl.run(o.heal_limit, [&] { return cl.stable_leader() != nullptr; })) out.liveness_ms = cl.sim.now - healed_at;
    const auto same_state = [&] {
        const RaftNode& first = cl.nodes.front();
        return std::all_of(cl.nodes.begin(), cl.nodes.end(), [&](const RaftNode& nd) {
            return nd.last_applied == first.last_applied && nd.kv.data == first.kv.data;
        });
    };
    cl.run(1000.0);                    // let every follower catch up, then compare state machines
    if (!same_state()) cl.run(100.0);  // what the leader committed just now reaches them with the next heartbeat
    out.converged = same_state();

    out.violations = cl.monitor.violations;
    for (const std::string& v : cl.log_matching_violations()) out.violations.push_back(v);
    for (const RaftNode& nd : cl.nodes) {
        out.terms = std::max(out.terms, nd.current_term);
        out.snapshots += nd.stats.snapshots_installed;
    }
    out.leaders = static_cast<i64>(cl.monitor.leaders.size());
    out.committed = static_cast<i64>(cl.monitor.committed.size());
    out.crashes = cl.crashes, out.partitions = cl.partitions;
    out.history = cl.history;
    out.net = cl.net.stats;
    return out;
}

// ---------------------------------------------------------------- scripted scenarios

/// A client for scripted scenarios: send a request, remember the replies.
class Probe : public Endpoint {
  public:
    explicit Probe(Cluster& cluster, std::string id = "probe") : id(std::move(id)), net_(cluster.net) {
        net_.connect(this->id, *this);
    }
    const std::string id;
    std::vector<std::pair<std::string, ClientReply>> replies;  ///< and which server sent them

    void submit(const std::string& server, const Action& action) {
        net_.send(id, server, ClientRequest{{id, ++seq_, action}});
    }
    void receive(const std::string& src, const Message& msg) override {
        replies.emplace_back(src, std::get<ClientReply>(msg));
    }

  private:
    Network& net_;
    i64 seq_ = 0;
};

/// No random elections (timeouts of ~11 days): the script decides who campaigns when.
inline ClusterConfig scripted(int n, RaftConfig raft) {
    raft.election_timeout = {1e9, 1e9};
    raft.heartbeat = 20.0;
    return {.n = n, .raft = raft, .net = {.delay = {1.0, 1.0}}};
}

/// Figure 8 of the paper, step by step. Returns the safety violations observed.
///
/// (a) S1 leads, replicates X at index 2 to S2 only.  (b) S1 crashes; S5 wins with votes from S3, S4
/// and appends Y at index 2 locally.  (c) S5 crashes; S1 restarts, wins a later term and copies X to
/// a majority. Counting replicas would now "commit" X ...  (d) ... but S1 crashes, S5 restarts and
/// wins (its last term beats theirs) and overwrites X with Y everywhere.
inline std::vector<std::string> figure8_scenario(bool commit_only_current_term = true,
                                                 std::vector<Network::Traced>* trace = nullptr) {
    Cluster cl(scripted(5, {.noop_on_elect = false, .commit_only_current_term = commit_only_current_term}));
    Probe probe(cl);
    cl.net.trace = trace;
    RaftNode &s1 = cl.node("S1"), &s5 = cl.node("S5");
    const auto put = [&](const char* leader, const char* value) { probe.submit(leader, {Kind::Put, "k", value}); };
    const auto campaign = [](RaftNode& nd) {
        if (nd.state != State::Leader) nd.start_election();
    };
    const std::vector<std::function<void()>> steps = {
        [&] { campaign(s1); },
        [&] { put("S1", "A"); },
        [&] { cl.partition({{"S1", "S2"}, {"S3", "S4", "S5"}}); },
        [&] { put("S1", "X"); },
        [&] { cl.crash("S1"), cl.heal(); },
        [&] { campaign(s5); },
        [&] { cl.partition({{"S5"}, {"S1", "S2", "S3", "S4"}}); },
        [&] { put("S5", "Y"); },
        [&] { cl.crash("S5"), cl.restart("S1"), cl.heal(); },
        [&] { campaign(s1); },  // fails: S3 and S4 gave their vote of this term to S5
        [&] { campaign(s1); },
        [&] { cl.crash("S1"), cl.restart("S5"); },
        [&] { campaign(s5); },
        [&] { campaign(s5); },
        [&] { put("S5", "Z"); },
    };
    for (const auto& step : steps) {
        step();
        cl.run(100.0);
    }
    return cl.monitor.violations;
}

/// Why votedFor must be on stable storage: S3 votes for S1 in term 1, crashes, restarts, and is
/// asked again by S2 in the same term. A server that forgot its vote votes twice.
inline std::vector<std::string> forgotten_vote_scenario(bool persist_vote = true) {
    Cluster cl(scripted(3, {.noop_on_elect = false, .persist_vote = persist_vote}));
    cl.net.cut("S1", "S2");
    cl.net.cut("S2", "S3");
    cl.node("S1").start_election();
    cl.run(50.0);
    cl.crash("S3");
    cl.restart("S3");
    cl.run(50.0);
    cl.net.mend("S2", "S3");
    cl.node("S2").start_election();
    cl.run(50.0);
    return cl.monitor.violations;
}

}  // namespace consensus
