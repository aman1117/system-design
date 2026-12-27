#pragma once
/// @file
/// Every classic concurrency anomaly as a scripted interleaving, run under every isolation level.
///
/// What it builds: each anomaly is two or three tiny transactions (coroutines, see scheduler.hpp)
/// plus one exact interleaving of their statements. `matrix()` runs every anomaly on every engine:
/// READ UNCOMMITTED, READ COMMITTED, InnoDB-style REPEATABLE READ, snapshot isolation (PostgreSQL
/// REPEATABLE READ), SSI (PostgreSQL SERIALIZABLE) and strict two-phase locking (InnoDB SERIALIZABLE
/// and SQL Server SERIALIZABLE are lock-based like this). The verdict for each cell is decided by the
/// brute-force oracle, not by a rule of thumb: ANOMALY if no serial order of the committed
/// transactions reproduces what happened, otherwise *how* the engine prevented it:
///
///   wait   a lock made one transaction wait until the other finished
///   abort  the engine aborted a transaction (serialization failure or deadlock victim);
///          the application must retry it
///   ok     nothing was needed: the snapshot simply never showed the conflicting data
///
/// Key idea: isolation levels are defined by the anomalies they allow (Berenson et al. 1995,
/// "A Critique of ANSI SQL Isolation Levels"), and the ANSI names do not mean the same thing in every
/// database. Run the interleaving instead of trusting the name.
///
///     ./run databases/anomalies

#include "databases/mvcc.hpp"
#include "databases/twopl.hpp"

namespace databases {

// ---------------------------------------------------------------- the engines

/// Runs programs on a fresh store of one engine.
using Runner = std::function<Outcome(const State& initial, const Programs&, const Schedule&)>;

inline Runner on_mvcc(Level level, bool track_ranges = true) {
    return [=](const State& initial, const Programs& programs, const Schedule& schedule) {
        MVCCStore store(initial, level, track_ranges);
        return run(store, programs, schedule);
    };
}
inline Runner on_2pl(TwoPLOptions options = {}) {
    return [=](const State& initial, const Programs& programs, const Schedule& schedule) {
        TwoPLStore store(initial, options);
        return run(store, programs, schedule);
    };
}

struct EngineColumn {
    std::string label, description;
    Runner run;
};
inline const std::vector<EngineColumn> ENGINES = {
    {"RU", "READ UNCOMMITTED", on_mvcc(Level::ReadUncommitted)},
    {"RC", "READ COMMITTED", on_mvcc(Level::ReadCommitted)},
    {"MySQL RR", "InnoDB REPEATABLE READ", on_mvcc(Level::MySqlRepeatableRead)},
    {"SI", "snapshot isolation = PostgreSQL REPEATABLE READ", on_mvcc(Level::Snapshot)},
    {"SSI", "PostgreSQL SERIALIZABLE (SSI)", on_mvcc(Level::Serializable)},
    {"2PL", "strict two-phase locking with range locks", on_2pl()},
};

// ---------------------------------------------------------------- the transactions

/// Go off call (0) if the other doctor is still on call (1). `lock` reads with FOR UPDATE.
inline Transaction doctor(std::string me, std::string other, bool lock = false) {
    const auto get = lock ? read_for_update : read;
    const Value a = co_await get(me);
    const Value b = co_await get(other);
    if (a.number() + b.number() >= 2) co_await write(me, 0);
}

enum class RoomRow { Ignore, Lock, LockAndUpdate };
/// Book `slot` if nothing is booked in room r1 between 09:00 and 11:00.
inline Transaction booking(std::string slot, RoomRow room = RoomRow::Ignore) {
    if (room != RoomRow::Ignore) co_await read_for_update("room1");
    if (room == RoomRow::LockAndUpdate) co_await increment("room1", 1);
    const Rows taken = co_await scan("r1:0900", "r1:1100");
    if (taken.empty()) co_await write(slot, "booked");
}

inline Transaction read_then_add(std::string key, i64 delta) {
    const Value v = co_await read(key);
    co_await write(key, v.number() + delta);
}
inline Transaction transfer() {
    const Value x = co_await read("x");
    const Value y = co_await read("y");
    co_await write("x", x.number() - 10);
    co_await write("y", y.number() + 10);
}
inline Transaction read_both(std::string first, std::string second) {
    co_await read(first);
    co_await read(second);
}
inline Transaction write_both(i64 value) {
    co_await write("x", value);
    co_await write("y", value);
}
inline Transaction write_then_abort() {
    co_await write("x", 100);
    co_await rollback();
}
inline Transaction read_one(std::string key) { co_await read(key); }
inline Transaction write_one(std::string key, i64 value) { co_await write(key, value); }
inline Transaction add_one(std::string key) { co_await increment(key, 1); }
inline Transaction scan_twice(std::string lo, std::string hi) {
    co_await scan(lo, hi);
    co_await scan(lo, hi);
}
/// Take 10 from checking account X; a fee of 1 if the two accounts together do not cover it.
inline Transaction withdraw() {
    const Value x = co_await read("X");
    const Value y = co_await read("Y");
    co_await write("X", x.number() - (x.number() + y.number() < 10 ? 11 : 10));
}

// ---------------------------------------------------------------- the interleavings

struct Anomaly {
    std::string key, title, story;
    State initial;
    Programs programs;
    Schedule schedule;              ///< one name per statement, the commit included
    std::set<std::string> allowed;  ///< the engines documented to let it through
};

inline const State ROOM = {{"r1:1400", "carol"}, {"room1", 0}};

inline const std::vector<Anomaly> ANOMALIES = {
    {.key = "dirty_write",
     .title = "Dirty write (P0)",
     .story = "T2 overwrites x while T1's write of x is uncommitted; final x, y disagree",
     .initial = {{"x", 0}, {"y", 0}},
     .programs = {{"T1", [] { return write_both(1); }}, {"T2", [] { return write_both(2); }}},
     .schedule = {"T1", "T2", "T2", "T2", "T1", "T1"},
     .allowed = {}},
    {.key = "dirty_read",
     .title = "Dirty read (P1)",
     .story = "T2 reads x=100 written by T1, which then aborts",
     .initial = {{"x", 0}},
     .programs = {{"T1", write_then_abort}, {"T2", [] { return read_one("x"); }}},
     .schedule = {"T1", "T2", "T2", "T1"},
     .allowed = {"RU"}},
    {.key = "non_repeatable",
     .title = "Non-repeatable read (P2)",
     .story = "T1 reads x twice; T2 commits a new x in between",
     .initial = {{"x", 0}},
     .programs = {{"T1", [] { return read_both("x", "x"); }}, {"T2", [] { return write_one("x", 1); }}},
     .schedule = {"T1", "T2", "T2", "T1", "T1"},
     .allowed = {"RU", "RC"}},
    {.key = "phantom",
     .title = "Phantom read (P3)",
     .story = "T1 scans keys in [b, c) twice; T2 inserts b5 in between",
     .initial = {{"a", 1}, {"b1", 1}},
     .programs = {{"T1", [] { return scan_twice("b", "c"); }}, {"T2", [] { return write_one("b5", 1); }}},
     .schedule = {"T1", "T2", "T2", "T1", "T1"},
     .allowed = {"RU", "RC"}},
    {.key = "lost_update",
     .title = "Lost update (P4)",
     .story = "both read x=0 and write x+1; one increment disappears",
     .initial = {{"x", 0}},
     .programs = {{"T1", [] { return read_then_add("x", 1); }}, {"T2", [] { return read_then_add("x", 1); }}},
     .schedule = {"T1", "T2", "T1", "T1", "T2", "T2"},
     .allowed = {"RU", "RC", "MySQL RR"}},
    {.key = "atomic_increment",
     .title = "Lost update, fixed: UPDATE x = x + 1",
     .story = "the same two increments as one atomic statement each",
     .initial = {{"x", 0}},
     .programs = {{"T1", [] { return add_one("x"); }}, {"T2", [] { return add_one("x"); }}},
     .schedule = {"T1", "T2", "T1", "T2"},
     .allowed = {}},
    {.key = "read_skew",
     .title = "Read skew (A5A)",
     .story = "T1 reads x before and y after T2 moves 10 from x to y: sees 110",
     .initial = {{"x", 50}, {"y", 50}},
     .programs = {{"T1", [] { return read_both("x", "y"); }}, {"T2", transfer}},
     .schedule = {"T1", "T2", "T2", "T2", "T2", "T2", "T1", "T1"},
     .allowed = {"RU", "RC"}},
    {.key = "write_skew",
     .title = "Write skew (A5B)",
     .story = "two doctors both see 2 on call and both go off call",
     .initial = {{"alice", 1}, {"bob", 1}},
     .programs = {{"T1", [] { return doctor("alice", "bob"); }}, {"T2", [] { return doctor("bob", "alice"); }}},
     .schedule = {"T1", "T1", "T2", "T2", "T1", "T2", "T1", "T2"},
     .allowed = {"RU", "RC", "MySQL RR", "SI"}},
    {.key = "phantom_skew",
     .title = "Write skew via phantom (double booking)",
     .story = "both scan 09:00-11:00, see it free, insert different rows",
     .initial = ROOM,
     .programs = {{"T1", [] { return booking("r1:0900"); }}, {"T2", [] { return booking("r1:0930"); }}},
     .schedule = {"T1", "T2", "T1", "T2", "T1", "T2"},
     .allowed = {"RU", "RC", "MySQL RR", "SI"}},
    {.key = "read_only",
     .title = "Read-only anomaly (Fekete 2004)",
     .story = "a read-only report sees a deposit whose effect the withdrawal did not",
     .initial = {{"X", 0}, {"Y", 0}},
     .programs = {{"T1", [] { return read_then_add("Y", 20); }},
                  {"T2", withdraw},
                  {"T3", [] { return read_both("X", "Y"); }}},
     .schedule = {"T2", "T2", "T1", "T1", "T1", "T3", "T3", "T3", "T2", "T2"},
     .allowed = {"RU", "RC", "MySQL RR", "SI"}},
    {.key = "skew_for_update",
     .title = "Write skew, fixed: SELECT ... FOR UPDATE",
     .story = "the doctors lock both rows before reading them",
     .initial = {{"alice", 1}, {"bob", 1}},
     .programs = {{"T1", [] { return doctor("alice", "bob", true); }},
                  {"T2", [] { return doctor("bob", "alice", true); }}},
     .schedule = {"T1", "T1", "T2", "T2", "T1", "T2", "T1", "T2"},
     .allowed = {}},
    {.key = "booking_lock_row",
     .title = "Double booking + FOR UPDATE on the room row",
     .story = "materialize the conflict: lock room1 first, then scan and insert",
     .initial = ROOM,
     .programs = {{"T1", [] { return booking("r1:0900", RoomRow::Lock); }},
                  {"T2", [] { return booking("r1:0930", RoomRow::Lock); }}},
     .schedule = {"T1", "T2", "T1", "T2", "T1", "T2", "T1", "T2"},
     .allowed = {"SI"}},
    {.key = "booking_bump_row",
     .title = "... + FOR UPDATE and UPDATE the room row",
     .story = "lock room1 and also write it, so snapshot levels see a write-write conflict",
     .initial = ROOM,
     .programs = {{"T1", [] { return booking("r1:0900", RoomRow::LockAndUpdate); }},
                  {"T2", [] { return booking("r1:0930", RoomRow::LockAndUpdate); }}},
     .schedule = {"T1", "T2", "T1", "T2", "T1", "T2", "T1", "T2", "T1", "T2"},
     .allowed = {}},
};

inline const Anomaly& anomaly(const std::string& key) {
    for (const Anomaly& a : ANOMALIES)
        if (a.key == key) return a;
    throw std::invalid_argument("no anomaly called " + key);
}

// ---------------------------------------------------------------- the verdicts

struct Case {
    std::string verdict;  ///< "ANOMALY", "abort", "wait" or "ok"
    Outcome outcome;
};
/// Run one anomaly script on a fresh engine and let the oracle judge it.
inline Case run_case(const Anomaly& a, const Runner& engine) {
    const Outcome out = engine(a.initial, a.programs, a.schedule);
    if (!find_serial_order(a.programs, a.initial, out)) return {"ANOMALY", out};
    for (const auto& [txn, reason] : out.aborted)
        if (reason != "user abort") return {"abort", out};
    for (const Event& e : out.trace)
        if (e.kind == "blocked") return {"wait", out};
    return {"ok", out};
}

/// cells[anomaly key][engine label]
template <class Cell>
using Matrix = std::map<std::string, std::map<std::string, Cell>>;

/// The measured verdict of every anomaly on every engine.
inline Matrix<std::string> matrix() {
    Matrix<std::string> out;
    for (const Anomaly& a : ANOMALIES)
        for (const EngineColumn& e : ENGINES) out[a.key][e.label] = run_case(a, e.run).verdict;
    return out;
}
/// The expected table: true where the level is documented to allow the anomaly.
inline Matrix<bool> documented() {
    Matrix<bool> out;
    for (const Anomaly& a : ANOMALIES)
        for (const EngineColumn& e : ENGINES) out[a.key][e.label] = a.allowed.count(e.label) > 0;
    return out;
}

}  // namespace databases
