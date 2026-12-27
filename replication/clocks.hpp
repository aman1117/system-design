#pragma once
/// @file
/// Clocks: physical clocks that lie, and the logical clocks that order events anyway.
///
/// Two servers' wall clocks disagree (skew: often milliseconds with NTP, sometimes seconds) and tick
/// at slightly different rates (drift: about 10-100 ppm for a quartz oscillator). So "which write
/// happened last?" cannot be answered by comparing wall-clock timestamps. This file builds:
///
///   SkewedClock      true time -> offset + (1 + drift) * true time, cut to whole milliseconds
///   LamportClock     one integer; a -> b implies L(a) < L(b) (but NOT the converse)
///   VectorClock      one integer per process; a -> b  if and only if  V(a) < V(b)
///   HLC              hybrid logical clock (l, c): l tracks the largest physical time seen, c breaks
///                    ties; a -> b implies HLC(a) < HLC(b), and l - pt <= the clock skew
///                    (Kulkarni et al. 2014; used by CockroachDB and MongoDB)
///   random_history   random message-passing executions, with happens_before_matrix: the relation
///                    a -> b by brute force, so that replication_check can test the clocks against
///                    the definition
///   lww_lost_writes  last-writer-wins with skewed clocks: how many causally later writes are
///                    silently discarded because an earlier write carried a larger timestamp
///
/// The key idea: happens-before (Lamport 1978) is a partial order defined by program order and
/// messages. Vector clocks capture it exactly at a cost of O(processes) per timestamp; Lamport
/// clocks compress it to one integer and lose the ability to detect concurrency; HLC keeps a
/// Lamport-style guarantee while staying within the clock skew of real time.
///
///     ./run replication/clocks

#include <algorithm>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace replication {

using namespace lab;
using lab::repr;  // the text form of our own types is added to the library's repr(), it does not hide it

/// A node's wall clock.
struct SkewedClock {
    double offset_ms = 0;
    double drift = 0;  ///< 1e-4 is 100 ppm: this clock gains 0.1 ms every second

    i64 read(double true_ms) const { return static_cast<i64>(offset_ms + (1.0 + drift) * true_ms); }
};

struct LamportClock {
    i64 time = 0;

    /// A local event or a send: advance, and return the timestamp to attach.
    i64 tick() { return ++time; }
    i64 receive(i64 msg_time) { return time = std::max(time, msg_time) + 1; }
};

// ---------------------------------------------------------------- vector clocks

/// How many events of each process this event has seen, itself included. A missing process means 0.
using VectorClock = std::map<std::string, i64>;

inline VectorClock vc_increment(VectorClock vc, const std::string& process) {
    ++vc[process];
    return vc;
}
inline VectorClock vc_merge(VectorClock a, const VectorClock& b) {
    for (const auto& [process, n] : b) a[process] = std::max(a[process], n);
    return a;
}
/// a <= b, entry by entry.
inline bool vc_leq(const VectorClock& a, const VectorClock& b) {
    return std::all_of(a.begin(), a.end(), [&](const auto& entry) {
        const auto it = b.find(entry.first);
        return entry.second <= (it == b.end() ? 0 : it->second);
    });
}

enum class Order { Equal, Before, After, Concurrent };

/// How event a relates to event b, from their vector clocks. a is Before b exactly when a <= b entry
/// by entry (a missing entry means 0) and a != b; After is the mirror image; if neither is <= the
/// other they are Concurrent. No side effects. README section 9; graded by check section 1
/// ("vector-clock comparison == brute-force happens-before") and, through merge_versions, by the
/// sibling lines of section 6.
inline Order vc_compare(const VectorClock& a, const VectorClock& b) {
    const bool ab = vc_leq(a, b), ba = vc_leq(b, a);
    if (ab && ba) return Order::Equal;
    if (ab) return Order::Before;
    if (ba) return Order::After;
    return Order::Concurrent;
}

// ---------------------------------------------------------------- hybrid logical clock

/// One process's hybrid logical clock. Every call gets `pt`, the process's own wall clock now (ms).
class HLC {
  public:
    /// Compared by l first, then by c.
    struct Time {
        i64 l = 0;  ///< the largest physical time seen so far
        i64 c = 0;  ///< a counter for events that share the same l
        auto operator<=>(const Time&) const = default;
    };

    /// A local event or a send.
    Time now(i64 pt) {
        if (pt > time_.l) time_ = {pt, 0};
        else ++time_.c;
        return time_;
    }

    /// Merge a received timestamp msg with this clock and the wall clock pt, and return the result.
    /// The new l is the largest of the three. The new c is 1 more than the largest counter among the
    /// timestamps that already have this l, or 0 if pt alone won (Kulkarni et al. 2014).
    /// Invariants: result > the old local time, result > msg, and l - pt <= the largest clock skew.
    /// README section 9; graded by check section 1 (HLC ordering, monotonicity and drift).
    Time receive(Time msg, i64 pt) {
        const i64 l = std::max({time_.l, msg.l, pt});
        i64 c = 0;
        if (l == time_.l && l == msg.l) c = std::max(time_.c, msg.c) + 1;
        else if (l == time_.l) c = time_.c + 1;
        else if (l == msg.l) c = msg.c + 1;
        return time_ = {l, c};
    }

  private:
    Time time_;
};
inline std::string repr(const HLC::Time& t) { return f("({}, {})", t.l, t.c); }

// ---------------------------------------------------------------- random executions

/// The name of process p in vector clocks and printed tables: "P0", "P1", ...
inline std::string process_name(i64 p) { return "P" + std::to_string(p); }

struct Event {
    enum Kind { Local, Send, Receive };

    int idx = 0;
    i64 proc = 0;
    Kind kind = Local;
    i64 lamport = 0;
    VectorClock vc = {};
    HLC::Time hlc = {};
    i64 pt = 0;          ///< the process's own wall clock at this moment
    double true_ms = 0;  ///< what no process can see
    int msg = -1;        ///< id of the message sent or received; -1 for a local event
};

struct History {
    std::vector<Event> events;
    std::vector<SkewedClock> clocks;  ///< of each process
};
struct HistoryOptions {
    double max_skew_ms = 20, max_drift = 1e-4;
    double step_ms = 2;  ///< events are up to this far apart
};

/// Simulate a random execution: at each step one process does a local event, sends a message to a
/// random peer, or receives one of its waiting messages (in any order). Every process keeps a
/// Lamport clock, a vector clock and an HLC over its own skewed wall clock.
inline History random_history(int n_procs, int n_events, int seed, const HistoryOptions& o = {}) {
    struct Message {
        int id;
        i64 lamport;
        VectorClock vc;
        HLC::Time hlc;
    };
    struct Process {
        LamportClock lamport;
        VectorClock vc;
        HLC hlc;
        std::vector<Message> inbox;
    };
    Random rng(seed);
    History h;
    for (int p = 0; p < n_procs; ++p) {
        const double offset = rng.uniform(-o.max_skew_ms / 2, o.max_skew_ms / 2);
        h.clocks.push_back({offset, rng.uniform(-o.max_drift, o.max_drift)});
    }
    std::vector<Process> procs(static_cast<std::size_t>(n_procs));
    double true_ms = 1000.0;
    int messages = 0;
    for (int i = 0; i < n_events; ++i) {
        true_ms += rng.uniform(0.0, o.step_ms);
        const i64 p = rng.randrange(n_procs);
        const double roll = rng.random();
        Process& me = procs[p];
        Event e{.idx = i, .proc = p, .pt = h.clocks[p].read(true_ms), .true_ms = true_ms};
        if (!me.inbox.empty() && roll < 0.4) {
            const auto next = me.inbox.begin() + rng.randrange(static_cast<i64>(me.inbox.size()));
            const Message m = *next;
            me.inbox.erase(next);
            e.kind = Event::Receive;
            e.msg = m.id;
            e.lamport = me.lamport.receive(m.lamport);
            e.hlc = me.hlc.receive(m.hlc, e.pt);
            me.vc = vc_merge(me.vc, m.vc);
        } else {
            e.kind = roll < 0.75 && n_procs > 1 ? Event::Send : Event::Local;
            e.lamport = me.lamport.tick();
            e.hlc = me.hlc.now(e.pt);
        }
        e.vc = me.vc = vc_increment(me.vc, process_name(p));
        if (e.kind == Event::Send) {
            i64 to = rng.randrange(n_procs - 1);
            if (to >= p) ++to;  // anyone but myself
            e.msg = messages++;
            procs[to].inbox.push_back({e.msg, e.lamport, e.vc, e.hlc});
        }
        h.events.push_back(e);
    }
    return h;
}

/// The definition of happens-before, by brute force: before[j][i] is true when i -> j. It is the
/// transitive closure of program order and of the edges from each send to its receive.
inline std::vector<std::vector<bool>> happens_before_matrix(const std::vector<Event>& events) {
    const std::size_t n = events.size();
    std::vector<std::vector<bool>> before(n, std::vector<bool>(n, false));
    std::map<i64, std::size_t> last_of_process, send_of_message;
    for (std::size_t j = 0; j < n; ++j) {
        const Event& e = events[j];
        const auto comes_after = [&](std::size_t i) {  // i -> j, and so does everything before i
            before[j][i] = true;
            for (std::size_t k = 0; k < i; ++k)
                if (before[i][k]) before[j][k] = true;
        };
        if (const auto it = last_of_process.find(e.proc); it != last_of_process.end()) comes_after(it->second);
        if (e.kind == Event::Receive) comes_after(send_of_message.at(e.msg));
        last_of_process[e.proc] = j;
        if (e.kind == Event::Send) send_of_message[e.msg] = j;
    }
    return before;
}

// ---------------------------------------------------------------- last-writer-wins with skewed clocks

/// Clients overwrite one key through random nodes, one write after another in real time (each client
/// read the previous value first, so the writes are causally ordered). Each write is stamped with
/// the receiving node's wall clock (offsets uniform in [-skew/2, +skew/2]; full precision, so that
/// only skew causes trouble, not rounding). Last-writer-wins keeps the largest timestamp, so a write
/// is silently discarded if an earlier one carries a larger timestamp. Returns the share of writes
/// lost.
inline double lww_lost_writes(double skew_ms, double gap_ms, int n_writes, int seed, int n_nodes = 5) {
    Random rng(seed);
    std::vector<double> offset(static_cast<std::size_t>(n_nodes));
    for (double& o : offset) o = rng.uniform(-skew_ms / 2, skew_ms / 2);
    using Stamp = std::pair<double, i64>;  // (timestamp, node): the node breaks ties
    Stamp kept{-std::numeric_limits<double>::infinity(), 0};
    double t = 0;
    int lost = 0;
    for (int i = 0; i < n_writes; ++i) {
        t += rng.expovariate(1.0 / gap_ms);
        const i64 node = rng.randrange(n_nodes);
        const Stamp stamp{t + offset[node], node};
        if (stamp < kept) ++lost;
        else kept = stamp;
    }
    return static_cast<double>(lost) / n_writes;
}

}  // namespace replication
