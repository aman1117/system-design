#pragma once
/// @file
/// Single-leader replication: a log, followers that lag, failover that loses writes, and the
/// client-side fixes for replication-lag anomalies.
///
/// One leader orders all writes into a log (log sequence numbers, LSNs: 1, 2, 3, ...). Followers
/// receive the log over the network and apply it in order. Everything below runs on simulated time
/// (in ms; nothing sleeps):
///
///   simulate()          Poisson writes on the leader; each follower receives entry i at
///                       max(previous receive, commit + network delay) and applies it at
///                       max(previous apply, receive) + apply cost (one apply thread, so lag queues
///                       up when the write rate approaches the apply rate). When the client gets its
///                       "OK" depends on the mode: async (leader commit), semi-sync (the first
///                       follower has received the entry, as in MySQL semi-sync), sync (all have).
///   failover()          the leader crashes and a follower is promoted; counts ACKNOWLEDGED writes
///                       the new leader never received (lost for good unless the old disk returns)
///   read_your_writes()  write, then read from a random follower: stale-read rate, and the fix: the
///                       client remembers the LSN of its write and only reads from a replica that
///                       has applied it (else from the leader)
///   monotonic_reads()   two reads hit different followers and the second sees an older state; fix:
///                       pin each user to one replica
///   consistent_prefix() a question and its answer live in two partitions with independent lag, and
///                       an observer sees the answer first; fix: same partition (one log)
///   statement vs row    statement-based replication runs NOW() and RAND() again and diverges;
///                       row-based (logical) replication ships the resulting values
///   bootstrap_follower  a new follower from a snapshot taken at LSN s plus the log after s
///
///     ./run replication/leader_follower

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace replication {

using namespace lab;

/// Which copies must have a write before the client gets its "OK".
enum class Mode { Async, SemiSync, Sync };

/// When everything happened to every log entry. Entry i has LSN i + 1.
struct Run {
    std::vector<double> commit;              ///< the leader wrote it to its own log
    std::vector<double> ack;                 ///< the client got "OK"
    std::vector<std::vector<double>> recv;   ///< recv[f][i]: follower f has it in its log
    std::vector<std::vector<double>> apply;  ///< apply[f][i]: follower f has applied it: readable

    i64 n_followers() const { return static_cast<i64>(recv.size()); }
    /// The highest LSN follower f has applied at time t (0 = nothing).
    i64 applied_lsn(i64 f, double t) const { return count_until(apply[f], t); }
    i64 received_lsn(i64 f, double t) const { return count_until(recv[f], t); }

  private:
    static i64 count_until(const std::vector<double>& times, double t) {
        return std::upper_bound(times.begin(), times.end(), t) - times.begin();
    }
};

/// The network from the leader to some followers is down between two moments: entries that would
/// arrive in this window arrive after it.
struct Stall {
    double from, to;
    std::vector<i64> followers = {};  ///< e.g. those in a remote data center; none listed = all of them

    bool holds_back(i64 f, double t) const {
        const bool hit = followers.empty() || std::find(followers.begin(), followers.end(), f) != followers.end();
        return hit && from <= t && t < to;
    }
};

struct SimulateOptions {
    int n_writes = 5000;
    double rate_per_ms = 1.0;
    int n_followers = 3;
    Mode mode = Mode::Async;
    double net_ms = 0.5, net_tail_ms = 1.0;  ///< network delay = net_ms + Exp(mean net_tail_ms)
    double apply_ms = 0.3;
    double slow_follower = 1.0;  ///< multiplies follower 0's apply cost: one weak or busy replica is common
    int seed = 0;
    std::optional<Stall> stall = {};
    /// If no follower has the entry by then, the leader stops waiting and answers "OK" anyway: MySQL's
    /// semi-sync turns into async after rpl_semi_sync_master_timeout.
    double semisync_timeout_ms = std::numeric_limits<double>::infinity();
};

inline Run simulate(const SimulateOptions& o = {}) {
    Random rng(o.seed);
    const auto network_delay = [&] { return o.net_ms + rng.expovariate(1.0 / o.net_tail_ms); };
    Run run;
    double t = 0;
    for (int i = 0; i < o.n_writes; ++i) run.commit.push_back(t += rng.expovariate(o.rate_per_ms));

    for (int f = 0; f < o.n_followers; ++f) {
        const double cost = o.apply_ms * (f == 0 ? o.slow_follower : 1.0);
        std::vector<double> recv, apply;
        double last_recv = 0, last_apply = 0;
        for (const double commit : run.commit) {
            double arrive = commit + network_delay();
            if (o.stall && o.stall->holds_back(f, arrive)) arrive = o.stall->to + network_delay();
            last_recv = std::max(last_recv, arrive);                                      // the log arrives in order
            last_apply = std::max(last_apply, last_recv) + cost * rng.uniform(0.5, 1.5);  // one apply thread
            recv.push_back(last_recv);
            apply.push_back(last_apply);
        }
        run.recv.push_back(recv);
        run.apply.push_back(apply);
    }

    for (int i = 0; i < o.n_writes; ++i) {
        const double back = network_delay(), commit = run.commit[i];
        double first = std::numeric_limits<double>::infinity(), last = 0;  // follower to receive entry i
        for (const auto& recv : run.recv) first = std::min(first, recv[i]), last = std::max(last, recv[i]);
        if (o.mode == Mode::Async) run.ack.push_back(commit);
        else if (o.mode == Mode::SemiSync) run.ack.push_back(std::min(first + back, commit + o.semisync_timeout_ms));
        else run.ack.push_back(last + back);
    }
    return run;
}

enum class Promote { MostUpToDate, Random };
struct Failover {
    i64 lost = 0;   ///< acknowledged writes that the new leader does not have
    i64 acked = 0;  ///< all writes acknowledged before the crash
};
/// The leader dies at crash_ms and a follower is promoted. Every write acknowledged before the crash
/// whose LSN the new leader has not received is lost.
inline Failover failover(const Run& run, double crash_ms, Promote promote = Promote::MostUpToDate, int seed = 0) {
    std::vector<i64> have;
    for (i64 f = 0; f < run.n_followers(); ++f) have.push_back(run.received_lsn(f, crash_ms));
    i64 new_leader_lsn = *std::max_element(have.begin(), have.end());
    if (promote == Promote::Random) new_leader_lsn = Random(seed).choice(have);
    Failover out;
    for (std::size_t i = 0; i < run.ack.size(); ++i)
        if (run.ack[i] <= crash_ms) {
            ++out.acked;
            out.lost += static_cast<i64>(i) + 1 > new_leader_lsn;
        }
    return out;
}

/// Replication lag of follower f, per entry: apply time - commit time (ms).
inline std::vector<double> lag_samples(const Run& run, i64 f) {
    std::vector<double> lag;
    for (std::size_t i = 0; i < run.commit.size(); ++i) lag.push_back(run.apply[f][i] - run.commit[i]);
    return lag;
}

// ---------------------------------------------------------------- anomalies and fixes

struct StaleReads {
    double stale = 0, to_leader = 0;  ///< shares of all reads
};
/// After each write, the same user reads read_after_ms after the ack. Without a token the read goes
/// to a random follower; with lsn_token it goes to a random follower that has applied the user's
/// LSN, or to the leader if none has.
inline StaleReads read_your_writes(const Run& run, double read_after_ms, bool lsn_token = false, int seed = 0) {
    Random rng(seed);
    i64 stale = 0, to_leader = 0;
    for (std::size_t i = 0; i < run.ack.size(); ++i) {
        const double t = run.ack[i] + read_after_ms;
        const i64 lsn = static_cast<i64>(i) + 1;
        i64 f;
        if (lsn_token) {
            std::vector<i64> fresh;
            for (i64 g = 0; g < run.n_followers(); ++g)
                if (run.applied_lsn(g, t) >= lsn) fresh.push_back(g);
            if (fresh.empty()) {  // nobody has my write yet: read from the leader
                ++to_leader;
                continue;
            }
            f = rng.choice(fresh);
        } else {
            f = rng.randrange(run.n_followers());
        }
        stale += run.applied_lsn(f, t) < lsn;
    }
    const auto n = static_cast<double>(run.ack.size());
    return {static_cast<double>(stale) / n, static_cast<double>(to_leader) / n};
}

/// A user reads twice, gap_ms apart, at a random time. Violation: the second read shows an older LSN
/// than the first (time went backwards). sticky = the user is pinned to replica hash(user) % n.
/// Returns the share of violations.
inline double monotonic_reads(const Run& run, double gap_ms, bool sticky = false, int n_reads = 5000, int seed = 0) {
    Random rng(seed);
    const double end = run.commit.back() - gap_ms;
    int bad = 0;
    for (int user = 0; user < n_reads; ++user) {
        const double t = rng.uniform(run.commit[0], end);
        i64 first = user % run.n_followers(), second = first;
        if (!sticky) {
            first = rng.randrange(run.n_followers());
            second = rng.randrange(run.n_followers());
        }
        bad += run.applied_lsn(second, t + gap_ms) < run.applied_lsn(first, t);
    }
    return static_cast<double>(bad) / n_reads;
}

/// A question is written to partition A; answer_after_ms later its answer is written to partition B
/// (or to A as well, when same_partition). The follower of each partition applies with its own
/// random lag, in log order. An observer reads both followers at a random moment shortly after the
/// answer. Violation: the answer is visible but the question is not. Returns the share of violations.
inline double consistent_prefix(double answer_after_ms, bool same_partition = false, int n_pairs = 5000, int seed = 0,
                                double mean_lag_ms = 5.0) {
    Random rng(seed);
    int bad = 0;
    for (int i = 0; i < n_pairs; ++i) {
        const double question_visible = rng.expovariate(1.0 / mean_lag_ms);
        double answer_visible = answer_after_ms + rng.expovariate(1.0 / mean_lag_ms);
        if (same_partition) answer_visible = std::max(answer_visible, question_visible);  // one log, in order
        const double t = answer_after_ms + rng.uniform(0.0, 4 * mean_lag_ms);
        bad += t >= answer_visible && t < question_visible;
    }
    return static_cast<double>(bad) / n_pairs;
}

// ---------------------------------------------------------------- log formats

/// One SQL-like write: x = 5, x = RAND() or x = NOW().
struct Statement {
    enum Kind { Set, SetRandom, SetNow } kind;
    std::string key;
    i64 value = 0;  ///< Set only
};
using State = std::map<std::string, i64>;
using RowLog = std::vector<std::pair<std::string, i64>>;  ///< the value each statement produced

struct Executed {
    State state;
    RowLog log;
};
/// Run statements on one machine: the seed stands for its own rand() and its own clock.
inline Executed leader_execute(const std::vector<Statement>& statements, int seed) {
    Random rng(seed);
    i64 clock = 1'700'000'000'000 + seed;
    Executed out;
    for (const Statement& s : statements) {
        ++clock;
        i64 value = s.value;
        if (s.kind == Statement::SetRandom) value = rng.randrange(1'000'000);
        if (s.kind == Statement::SetNow) value = clock;
        out.state[s.key] = value;
        out.log.push_back({s.key, value});
    }
    return out;
}
/// Statement-based follower: runs the SQL text again, with ITS OWN rand() and now().
inline State statement_replica(const std::vector<Statement>& statements, int seed) {
    return leader_execute(statements, seed).state;
}

/// Row-based follower: writes down the resulting values; deterministic by construction.
inline State row_replica(const RowLog& log) {
    State state;
    for (const auto& [key, value] : log) state[key] = value;
    return state;
}
/// New follower: copy a consistent snapshot of the leader as of snapshot_lsn, then replay the log
/// from snapshot_lsn + 1 onwards (MySQL: binlog coordinates or GTID set; PostgreSQL: pg_basebackup
/// plus the WAL from the backup's start LSN).
inline State bootstrap_follower(const RowLog& log, i64 snapshot_lsn) {
    State state = row_replica({log.begin(), log.begin() + snapshot_lsn});
    for (auto entry = log.begin() + snapshot_lsn; entry != log.end(); ++entry) state[entry->first] = entry->second;
    return state;
}

}  // namespace replication
