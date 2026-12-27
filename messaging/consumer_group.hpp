#pragma once
/// @file
/// Consumer groups, built from scratch: a group coordinator that tracks members by heartbeat,
/// bumps a generation id on every membership change and hands out partitions with one of three
/// assignors (range, round-robin, sticky); offset commits fenced by generation; and two
/// simulations: at-least-once consumption with random consumer crashes (count the duplicates and
/// check nothing is lost and per-key order holds), and consumer lag vs the number of consumers.
///
/// The key idea: a partition is consumed by exactly one member of a group at a time, so the
/// partition is the unit of parallelism AND of ordering. A crash moves the partition to another
/// member, which resumes from the last *committed* offset: everything processed after that commit
/// is processed again. That is at-least-once, and the commit interval sets how many duplicates.
///
///     ./run messaging/consumer_group

#include <algorithm>
#include <bit>
#include <compare>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/stats.hpp"
#include "common/text.hpp"
#include "messaging/log_broker.hpp"

namespace messaging {

struct TopicPartition {
    std::string topic;
    int partition = 0;
    auto operator<=>(const TopicPartition&) const = default;
};
using Partitions = std::vector<TopicPartition>;
using Members = std::vector<std::string>;
using Assignment = std::map<std::string, Partitions>;  ///< member -> what it reads

/// The partitions 0 .. n-1 of one topic.
inline Partitions partitions_of(const std::string& topic, int n) {
    Partitions out;
    for (int p = 0; p < n; ++p) out.push_back({topic, p});
    return out;
}

// ---------------------------------------------------------------- assignors: who reads which partition

/// Kafka's RangeAssignor: per topic, the sorted members get contiguous ranges and the first (n % m)
/// members get one extra partition. Balanced per topic, but lopsided across many topics: the first
/// member gets the extra partition of *every* topic.
inline Assignment range_assign(Members members, Partitions partitions, const Assignment& /*previous*/ = {}) {
    std::sort(members.begin(), members.end());
    std::sort(partitions.begin(), partitions.end());
    std::map<std::string, Partitions> by_topic;
    for (const TopicPartition& tp : partitions) by_topic[tp.topic].push_back(tp);
    Assignment out;
    for (const std::string& m : members) out[m] = {};  // every member is listed, even without work
    for (const auto& [topic, parts] : by_topic) {
        const std::size_t base = parts.size() / members.size(), extra = parts.size() % members.size();
        auto next = parts.begin();
        for (std::size_t i = 0; i < members.size(); ++i) {
            const auto end = next + static_cast<std::ptrdiff_t>(base + (i < extra ? 1 : 0));
            out[members[i]].insert(out[members[i]].end(), next, end);
            next = end;
        }
    }
    return out;
}

/// RoundRobinAssignor: all partitions of all topics, dealt like cards to the sorted members.
inline Assignment round_robin_assign(Members members, Partitions partitions, const Assignment& /*previous*/ = {}) {
    std::sort(members.begin(), members.end());
    std::sort(partitions.begin(), partitions.end());
    Assignment out;
    for (const std::string& m : members) out[m] = {};
    for (std::size_t i = 0; i < partitions.size(); ++i) out[members[i % members.size()]].push_back(partitions[i]);
    return out;
}

/// Sticky assignor: perfectly balanced (everyone gets floor or ceil of P/m partitions) AND moves as
/// few partitions as possible. Each surviving member keeps what it had in `previous`, up to its
/// quota; the ceil quotas go to the members that already own the most; partitions without an owner
/// fill the gaps. A partition that no longer exists, or that two members claim, is not kept twice.
/// Graded by messaging_check.cpp section 5 against min_moves_bruteforce (README section 6).
inline Assignment sticky_assign(Members members, Partitions partitions, const Assignment& previous = {}) {
    std::sort(members.begin(), members.end());
    std::sort(partitions.begin(), partitions.end());
    std::set<TopicPartition> free(partitions.begin(), partitions.end());
    Assignment out;
    for (const std::string& m : members) {  // everyone first claims what it had
        Partitions& mine = out[m];
        if (const auto had = previous.find(m); had != previous.end())
            for (const TopicPartition& tp : had->second)
                if (free.erase(tp)) mine.push_back(tp);
        std::sort(mine.begin(), mine.end());
    }
    const std::size_t base = partitions.size() / members.size(), extra = partitions.size() % members.size();
    Members by_owned = members;
    std::stable_sort(by_owned.begin(), by_owned.end(),
                     [&](const std::string& a, const std::string& b) { return out[a].size() > out[b].size(); });
    std::map<std::string, std::size_t> quota;
    for (std::size_t i = 0; i < by_owned.size(); ++i) quota[by_owned[i]] = base + (i < extra ? 1 : 0);
    for (auto& [m, mine] : out)  // then gives back what exceeds its quota
        while (mine.size() > quota[m]) {
            free.insert(mine.back());
            mine.pop_back();
        }
    for (auto& [m, mine] : out)  // and whoever is short takes the free ones, lowest first
        while (mine.size() < quota[m]) {
            mine.push_back(*free.begin());
            free.erase(free.begin());
        }
    return out;
}

using Assignor = Assignment (*)(Members, Partitions, const Assignment& previous);
struct NamedAssignor {
    std::string name;
    Assignor assign;
};
inline const std::vector<NamedAssignor>& assignors() {
    static const std::vector<NamedAssignor> all = {
        {"range", range_assign}, {"roundrobin", round_robin_assign}, {"sticky", sticky_assign}};
    return all;
}

inline std::map<TopicPartition, std::string> owner_map(const Assignment& a) {
    std::map<TopicPartition, std::string> owner;
    for (const auto& [member, parts] : a)
        for (const TopicPartition& tp : parts) owner[tp] = member;
    return owner;
}

/// Partitions whose owner changed (each one is a pause + a cache or state reload).
inline int moved(const Assignment& before, const Assignment& after) {
    const auto old_owner = owner_map(before);
    int n = 0;
    for (const auto& [tp, member] : owner_map(after)) {
        const auto it = old_owner.find(tp);
        n += it == old_owner.end() || it->second != member;
    }
    return n;
}

/// Reference for the sticky assignor: try every way to hand out the ceil quotas and keep as much of
/// each member's previous ownership as its quota allows.
inline int min_moves_bruteforce(const Members& members, const Partitions& partitions, const Assignment& previous) {
    const auto old_owner = owner_map(previous);
    std::map<std::string, int> had;  // member -> how many of today's partitions it owned before
    for (const TopicPartition& tp : partitions)
        if (const auto it = old_owner.find(tp); it != old_owner.end()) ++had[it->second];
    const int n = static_cast<int>(partitions.size()), m = static_cast<int>(members.size());
    int best = 0;
    for (u32 lucky = 0; lucky < (u32{1} << m); ++lucky) {  // bit i set: member i gets the ceil quota
        if (std::popcount(lucky) != n % m) continue;
        int kept = 0;
        for (int i = 0; i < m; ++i) kept += std::min(had[members[i]], n / m + static_cast<int>((lucky >> i) & 1));
        best = std::max(best, kept);
    }
    return n - best;
}

// ---------------------------------------------------------------- the group coordinator

/// Membership by heartbeat, a generation id per rebalance, assignments, committed offsets. A commit
/// from an old generation is rejected (ILLEGAL_GENERATION): a consumer that was kicked out (for
/// example by a long GC pause) cannot overwrite the new owner's progress.
class GroupCoordinator {
  public:
    explicit GroupCoordinator(Partitions partitions, const std::string& assignor = "range", double session_timeout = 10)
        : partitions(std::move(partitions)), session_timeout(session_timeout) {
        for (const NamedAssignor& a : assignors())
            if (a.name == assignor) assign_ = a.assign;
        if (!assign_) throw std::invalid_argument("unknown assignor " + assignor);
    }

    void join(const std::string& member, double now = 0) {
        last_heartbeat[member] = now;
        rebalance();
    }
    void leave(const std::string& member) {
        if (last_heartbeat.erase(member)) rebalance();
    }
    /// False = REBALANCE_IN_PROGRESS / UNKNOWN_MEMBER: the consumer must join again.
    bool heartbeat(const std::string& member, double now) {
        if (!last_heartbeat.contains(member)) return false;
        last_heartbeat[member] = now;
        return true;
    }
    /// Remove the members that were silent for longer than the session timeout, and return them.
    Members expire(double now) {
        Members dead;
        for (const auto& [member, t] : last_heartbeat)
            if (now - t > session_timeout) dead.push_back(member);
        for (const std::string& m : dead) last_heartbeat.erase(m);
        if (!dead.empty()) rebalance();
        return dead;
    }

    /// False = ILLEGAL_GENERATION: the member is not (or no longer) part of the current generation.
    bool commit(const std::string& member, int member_generation, const TopicPartition& tp, i64 offset) {
        if (member_generation != generation || !last_heartbeat.contains(member)) return false;
        committed[tp] = offset;
        return true;
    }
    /// The next record to read for whoever owns `tp`; 0 if nothing was committed yet.
    i64 committed_offset(const TopicPartition& tp) const {
        const auto it = committed.find(tp);
        return it == committed.end() ? 0 : it->second;
    }

    Partitions partitions;
    double session_timeout;
    Dict<std::string, double> last_heartbeat;  ///< the members, in the order they joined
    int generation = 0;
    Assignment assignment;
    std::map<TopicPartition, i64> committed;
    int rebalances = 0, total_moved = 0;

  private:
    void rebalance() {
        ++generation, ++rebalances;
        const Members members = last_heartbeat.keys();
        const Assignment next = members.empty() ? Assignment{} : assign_(members, partitions, assignment);
        total_moved += moved(assignment, next);
        assignment = next;
    }
    Assignor assign_ = nullptr;
};

// ---------------------------------------------------------------- simulation 1: consumption with crashes

struct Consumer {
    struct Owned {
        TopicPartition tp;
        i64 position = 0;     ///< next record to process
        int uncommitted = 0;  ///< records processed since the last commit
    };
    std::string name;
    int generation = -1;
    std::vector<Owned> owned = {};
};

/// Messages "key:seq" where seq counts per key. keyed = true uses partition_for(key); false sprays
/// them over random partitions (no per-key order possible).
inline std::vector<PartitionLog> produce_keyed(int n_messages, int n_partitions, int n_keys, bool keyed, Random& rng) {
    std::vector<PartitionLog> logs(static_cast<std::size_t>(n_partitions), PartitionLog({.segment_bytes = 1 << 16}));
    std::map<std::string, int> next_seq;
    for (int i = 0; i < n_messages; ++i) {
        const std::string key = "k" + std::to_string(rng.randrange(n_keys));
        const std::string value = key + ":" + std::to_string(next_seq[key]++);
        const i64 p = keyed ? partition_for(key, n_partitions) : rng.randrange(n_partitions);
        logs[p].append(key, value);
    }
    return logs;
}

enum class Semantics {
    AtLeastOnce,  ///< process, then commit every `commit_every` records
    AtMostOnce    ///< commit the end of the batch, then process it
};
inline std::string name(Semantics s) { return s == Semantics::AtLeastOnce ? "at_least_once" : "at_most_once"; }

struct ConsumptionOptions {
    int n_messages = 2000, n_partitions = 6, n_consumers = 3;
    int commit_every = 10;
    double p_crash = 0.002;  ///< after each processed record
    Semantics mode = Semantics::AtLeastOnce;
    bool keyed = true;
    int n_keys = 40;
    int batch = 5;          ///< records per poll and partition
    int restart_after = 3;  ///< rounds until a crashed consumer rejoins
    std::string assignor = "sticky";
    int seed = 0;
};
/// One processed record, in processing order.
struct Processed {
    int partition;
    i64 offset;
    std::string value;
};
struct Consumption {
    std::vector<Processed> processed = {};
    int total = 0;  ///< messages produced
    int crashes = 0, rebalances = 0;
    int lost = 0;        ///< messages that were never processed
    int duplicates = 0;  ///< processed again after a crash
};

/// Round-based simulation. Each round every live consumer (in random order) polls a batch from each
/// of its partitions and processes it. A crash kills the consumer before it commits; the group
/// rebalances (the live members commit what they have first, as a well-behaved onPartitionsRevoked
/// does) and the new owner resumes from the committed offset.
inline Consumption simulate_consumption(const ConsumptionOptions& o = {}) {
    Random rng(o.seed);
    const std::vector<PartitionLog> logs = produce_keyed(o.n_messages, o.n_partitions, o.n_keys, o.keyed, rng);
    const Partitions tps = partitions_of("orders", o.n_partitions);
    GroupCoordinator coord(tps, o.assignor);
    std::map<std::string, Consumer> consumers;
    for (int i = 0; i < o.n_consumers; ++i) {
        const std::string name = "c" + std::to_string(i);
        consumers[name] = {name};
        coord.join(name);
    }
    Consumption result;
    std::map<std::string, int> down;  // crashed consumer -> the round in which it rejoins

    const auto commit = [&](const Consumer& c, Consumer::Owned& p) {
        coord.commit(c.name, c.generation, p.tp, p.position);
        p.uncommitted = 0;
    };
    const auto commit_all = [&] {
        for (auto& [name, c] : consumers)
            if (!down.count(name) && c.generation == coord.generation)
                for (Consumer::Owned& p : c.owned) commit(c, p);
    };
    const auto sync = [&](Consumer& c) {
        if (c.generation == coord.generation) return;
        c = {c.name, coord.generation};  // new assignment: resume from the commits
        for (const TopicPartition& tp : coord.assignment.at(c.name))
            c.owned.push_back({tp, coord.committed_offset(tp)});
    };
    // Poll and process one batch. Returns false if the consumer crashed.
    const auto poll = [&](const Consumer& c, Consumer::Owned& p) {
        const std::vector<Record> records = logs[p.tp.partition].read(p.position, o.batch);
        if (records.empty() && p.uncommitted) commit(c, p);  // idle: flush
        if (o.mode == Semantics::AtMostOnce && !records.empty())
            coord.commit(c.name, c.generation, p.tp, records.back().offset + 1);
        for (const Record& r : records) {
            result.processed.push_back({p.tp.partition, r.offset, *r.value});
            p.position = r.offset + 1;
            ++p.uncommitted;
            if (rng.random() < o.p_crash) return false;
            if (o.mode == Semantics::AtLeastOnce && p.uncommitted >= o.commit_every) commit(c, p);
        }
        return true;
    };

    for (int round = 0; round < 100'000; ++round) {
        for (const auto& [name, back_at] : std::map(down))  // a copy: the loop erases entries
            if (round >= back_at) {
                down.erase(name);
                commit_all();
                coord.join(name);
            }
        std::vector<Consumer*> live;
        for (auto& [name, c] : consumers)
            if (!down.count(name)) live.push_back(&c);
        rng.shuffle(live);
        for (Consumer* c : live) {
            sync(*c);
            for (Consumer::Owned& p : c->owned) {
                if (poll(*c, p)) continue;
                ++result.crashes;
                down[c->name] = round + o.restart_after;
                commit_all();
                coord.leave(c->name);
                break;
            }
        }
        const bool done = std::all_of(tps.begin(), tps.end(), [&](const TopicPartition& tp) {
            return coord.committed_offset(tp) == logs[tp.partition].log_end_offset();
        });
        if (done && down.empty()) break;
    }

    std::set<std::pair<int, i64>> unique;
    for (const Processed& p : result.processed) unique.insert({p.partition, p.offset});
    result.total = o.n_messages;
    result.rebalances = coord.rebalances;
    result.lost = result.total - static_cast<int>(unique.size());
    result.duplicates = static_cast<int>(result.processed.size() - unique.size());
    return result;
}

/// Per key, the FIRST time each message is processed must be in sequence order (replays after a
/// crash may repeat a suffix, but never jump ahead). Returns the number of violations.
inline int per_key_order_violations(const std::vector<Processed>& processed) {
    std::set<std::pair<int, i64>> seen;
    std::map<std::string, int> highest;  // per key, the largest sequence number so far
    int violations = 0;
    for (const Processed& p : processed) {
        if (!seen.insert({p.partition, p.offset}).second) continue;
        const auto parts = split(p.value, ":");
        const int seq = std::stoi(parts[1]);
        int& last = highest.try_emplace(parts[0], -1).first->second;
        violations += seq < last;
        last = std::max(last, seq);
    }
    return violations;
}

// ---------------------------------------------------------------- simulation 2: lag vs group size

struct LagOptions {
    int n_partitions = 12;
    double rate_per_partition = 1000;     ///< messages/s that arrive in each partition
    double consumer_capacity = 2500;      ///< messages/s that one consumer can process
    double duration = 60, dt = 0.1;       ///< seconds
    std::optional<double> crash_at = {};  ///< one consumer dies at this time
    double session_timeout = 10;
};
struct LagCurve {
    std::vector<double> time, lag;  ///< total lag in messages
};

/// Work off up to `budget` messages from the given partitions: an equal share each, and what one
/// partition does not need goes to the others.
inline void serve(std::vector<double>& lag, const Partitions& assigned, double budget) {
    std::vector<int> active;
    for (const TopicPartition& tp : assigned) active.push_back(tp.partition);
    while (budget > 1e-9 && !active.empty()) {
        const double share = budget / static_cast<double>(active.size());
        std::vector<int> behind;
        for (const int p : active) {
            const double take = std::min(share, lag[p]);
            lag[p] -= take;
            budget -= take;
            if (lag[p] > 1e-9) behind.push_back(p);
        }
        if (behind.size() == active.size()) break;  // everyone took a full share
        active = behind;
    }
}

/// Fluid model: messages arrive and are processed as smooth flows. One partition goes to at most
/// one consumer, so consumers beyond the partition count sit idle. If a consumer dies, its
/// partitions stall until the session timeout expires and the group rebalances.
inline LagCurve simulate_lag(int n_consumers, const LagOptions& o = {}) {
    GroupCoordinator coord(partitions_of("t", o.n_partitions), "range", o.session_timeout);
    for (int i = 0; i < n_consumers; ++i) coord.join(f("c{:02d}", i));
    std::vector<double> lag(static_cast<std::size_t>(o.n_partitions), 0.0);
    LagCurve curve;
    std::string dead;
    const i64 steps = round_even(o.duration / o.dt);
    for (i64 k = 0; k <= steps; ++k) {
        const double now = static_cast<double>(k) * o.dt;
        if (o.crash_at && dead.empty() && now >= *o.crash_at) dead = coord.assignment.begin()->first;
        for (const std::string& m : coord.last_heartbeat.keys())
            if (m != dead) coord.heartbeat(m, now);
        coord.expire(now);
        for (double& x : lag) x += o.rate_per_partition * o.dt;
        for (const auto& [m, parts] : coord.assignment)
            if (m != dead) serve(lag, parts, o.consumer_capacity * o.dt);
        curve.time.push_back(now);
        curve.lag.push_back(total(lag));
    }
    return curve;
}

}  // namespace messaging
