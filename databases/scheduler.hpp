#pragma once
/// @file
/// The interleaving executor and the serializability oracle shared by every engine in this folder.
///
/// What it builds:
///   - A transaction is a coroutine. It sends statements such as `co_await read("x")` or
///     `co_await write("x", 5)` and gets each answer back, exactly like application code that sends
///     one SQL statement at a time and looks at the answer before deciding the next one.
///   - `run(engine, programs, schedule)` interleaves several such transactions in the order given by
///     `schedule` (a list of transaction names, one name = "this transaction does its next
///     statement"). If a statement has to wait for a lock, the engine throws `Blocked` and the
///     transaction simply waits, like a real session stuck on a row lock; if two transactions wait
///     for each other, `run` finds the cycle in the wait-for graph and aborts the youngest.
///   - `find_serial_order(...)` is the brute-force oracle: it re-runs the committed transactions one
///     after another in every possible order and asks "does some serial order produce exactly the
///     reads every transaction saw and the final state the database ended in?". If none does, the
///     interleaving had an anomaly. That one question is the definition of serializability.
///
/// Key idea: an isolation level is a promise about which interleavings can produce results that no
/// serial execution could. Instead of memorizing tables, run the interleaving and ask the oracle.
///
///     ./run databases/scheduler

#include <algorithm>
#include <concepts>
#include <coroutine>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"

namespace databases {

using namespace lab;
using lab::repr;

// ---------------------------------------------------------------- statements and their answers

/// What a row holds: NULL, a number or a text. Writing NULL deletes the row.
class Value {
  public:
    Value() = default;  // NULL
    template <std::integral I>
    Value(I n) : v_(static_cast<i64>(n)) {}
    Value(const char* text) : v_(std::string(text)) {}

    bool is_null() const { return std::holds_alternative<std::monostate>(v_); }
    bool is_text() const { return std::holds_alternative<std::string>(v_); }
    i64 number() const { return std::get<i64>(v_); }  ///< throws if it is not a number
    i64 number_or(i64 other) const { return is_null() ? other : number(); }
    std::string text() const {
        if (is_null()) return "NULL";
        return is_text() ? std::get<std::string>(v_) : std::to_string(number());
    }
    friend bool operator==(const Value&, const Value&) = default;

  private:
    std::variant<std::monostate, i64, std::string> v_;
};
inline std::string repr(const Value& v) { return v.is_text() ? repr(v.text()) : v.text(); }

using State = Dict<std::string, Value>;                   ///< the whole database: key -> value
using Rows = std::vector<std::pair<std::string, Value>>;  ///< what a scan returns, in key order
using Answer = std::variant<Value, Rows>;                 ///< what any statement returns
inline std::string repr(const Answer& a) {
    return std::visit([](const auto& x) { return repr(x); }, a);
}

/// One statement of a transaction.
struct Op {
    enum Kind { Read, Write, Scan, Increment, ReadForUpdate, Commit, Abort };
    Kind kind = Commit;
    std::string key{};  ///< the row; for a scan, the start of its range
    std::string end{};  ///< scan only: the range is key <= k < end
    Value value{};      ///< Write: the new value; Increment: how much to add

    /// Does the answer tell the transaction something about the data?
    bool returns_data() const { return kind == Read || kind == Scan || kind == Increment || kind == ReadForUpdate; }
};
inline std::string repr(const Op& op) {
    static const std::vector<std::string> names = {"read",   "write", "scan", "increment", "read_for_update",
                                                   "commit", "abort"};
    std::string s = "(" + repr(names[op.kind]) + ",";
    if (op.kind == Op::Commit || op.kind == Op::Abort) return s + ")";
    s += " " + repr(op.key);
    if (op.kind == Op::Scan) s += ", " + repr(op.end);
    if (op.kind == Op::Write || op.kind == Op::Increment) s += ", " + repr(op.value);
    return s + ")";
}

/// A statement that knows the type of its answer: `const Value x = co_await read("x");`
template <class A>
struct Statement : Op {};

inline Statement<Value> read(std::string key) { return {{Op::Read, std::move(key)}}; }
inline Statement<Value> write(std::string key, Value v) { return {{Op::Write, std::move(key), "", std::move(v)}}; }
/// Every row with lo <= key < hi.
inline Statement<Rows> scan(std::string lo, std::string hi) { return {{Op::Scan, std::move(lo), std::move(hi)}}; }
/// UPDATE ... SET v = v + d as one atomic statement; the answer is the new value.
inline Statement<Value> increment(std::string key, i64 d) { return {{Op::Increment, std::move(key), "", d}}; }
/// SELECT ... FOR UPDATE: read a row and take its write lock.
inline Statement<Value> read_for_update(std::string key) { return {{Op::ReadForUpdate, std::move(key)}}; }
inline Statement<Value> rollback() { return {{Op::Abort}}; }
/// A statement whose kind is only known when the program runs.
inline Statement<Answer> any_statement(Op op) { return {std::move(op)}; }

/// The application's side of a transaction: ordinary code that sends one statement at a time.
///
///     Transaction withdraw(std::string account, i64 amount) {
///         const Value balance = co_await read(account);
///         if (balance.number() >= amount) co_await write(account, balance.number() - amount);
///     }
///
/// It is a C++20 coroutine: `co_await` pauses the function and hands the statement to whoever runs
/// the transaction; next(answer) continues it with the answer, up to the following statement. A
/// paused transaction keeps its local variables, so one thread can interleave many of them.
/// (Pass parameters by value: the code still runs after the call that started it has returned.)
class Transaction {
  public:
    struct promise_type {
        Op op;          // the statement the code is paused at
        Answer answer;  // what the engine replied to it

        Transaction get_return_object() {
            return Transaction(std::coroutine_handle<promise_type>::from_promise(*this));
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() { throw; }
        template <class A>
        auto await_transform(Statement<A> statement) {
            op = std::move(statement);
            struct Pause {
                promise_type& p;
                bool await_ready() const noexcept { return false; }
                void await_suspend(std::coroutine_handle<>) const noexcept {}
                A await_resume() const {
                    if constexpr (std::is_same_v<A, Answer>) return p.answer;
                    else return std::get<A>(p.answer);
                }
            };
            return Pause{*this};
        }
    };

    Transaction(Transaction&& o) noexcept : code_(std::exchange(o.code_, {})) {}
    Transaction& operator=(Transaction&& o) noexcept {
        std::swap(code_, o.code_);
        return *this;
    }
    ~Transaction() {
        if (code_) code_.destroy();
    }

    /// Run up to the next statement; `answer` replies to the previous one. Empty at the end of the
    /// code, which means COMMIT.
    std::optional<Op> next(Answer answer = {}) {
        code_.promise().answer = std::move(answer);
        code_.resume();
        if (code_.done()) return std::nullopt;
        return code_.promise().op;
    }

  private:
    explicit Transaction(std::coroutine_handle<promise_type> code) : code_(code) {}
    std::coroutine_handle<promise_type> code_;
};

/// Starts a transaction from its first line. The oracle runs the same code many times.
using Program = std::function<Transaction()>;
using Programs = Dict<std::string, Program>;
using Schedule = std::vector<std::string>;

// ---------------------------------------------------------------- waiting, aborting, deadlocks

/// Thrown by an engine: the statement must wait until the transactions in `holders` finish.
struct Blocked : std::runtime_error {
    explicit Blocked(std::set<std::string> who)
        : std::runtime_error("waiting for " + repr(who)), holders(std::move(who)) {}
    std::set<std::string> holders;
};
/// Thrown by an engine: it aborted the transaction (serialization failure, deadlock victim, ...),
/// what() says why. The application must start the transaction again.
struct Aborted : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Who waits for whom: waits["T2"] == {"T1"} is the edge T2 -> T1, "T2 waits for T1".
using WaitGraph = std::map<std::string, std::set<std::string>>;

/// One cycle of the directed graph `waits`, as a list of nodes in edge order, or an empty list if
/// there is none. Recursive depth-first search with white/grey/black colouring that visits nodes
/// and successors in alphabetical order, so the result is deterministic; nodes that lead into the
/// cycle but are not on it are left out. README section 7 (deadlock detection); graded by
/// transactions_check "3-transaction wait-for cycle detected", "deadlock broken by aborting the
/// youngest" and "find_cycle ignores a waiter that is not on the cycle".
inline std::vector<std::string> find_cycle(const WaitGraph& waits) {
    enum Color { White, Grey, Black };  // not visited, on the current path, finished without a cycle
    std::map<std::string, Color> color;
    std::vector<std::string> path;
    const std::function<bool(const std::string&)> visit = [&](const std::string& node) {
        color[node] = Grey;
        path.push_back(node);
        for (const std::string& next : waits.at(node)) {
            if (color[next] == Grey) {  // back on the current path: the cycle starts at `next`
                path.erase(path.begin(), std::find(path.begin(), path.end(), next));
                return true;
            }
            if (color[next] == White && waits.count(next) && visit(next)) return true;
        }
        color[node] = Black;
        path.pop_back();
        return false;
    };
    for (const auto& [node, holders] : waits)
        if (color[node] == White && visit(node)) return path;
    return {};
}

// ---------------------------------------------------------------- the executor

enum class Status { New, Active, Committed, Aborted };

/// What `run` needs from an engine. `Txn` is the engine's own record of a running transaction.
template <class E>
concept Engine = requires(E engine, const std::string& name, typename E::Txn& tx, const Op& op) {
    { engine.begin(name) } -> std::same_as<typename E::Txn&>;
    { engine.execute(tx, op) } -> std::same_as<Answer>;  // throws Blocked or Aborted
    engine.commit(tx);                                   // throws Aborted
    engine.abort(tx);                                    // undo its writes, release its locks
    { engine.committed_state() } -> std::same_as<State>;
};

/// One line of the trace: what happened to a statement.
struct Event {
    std::string txn;
    Op op;
    std::string kind;                  ///< "ok", "blocked", "aborted" or "commit"
    Answer answer{};                   ///< ok: what the statement returned
    std::vector<std::string> waits{};  ///< blocked: the transactions it waits for
    std::string reason{};              ///< aborted: why
};

/// What happened: who committed (in commit order), who aborted and why, what each transaction read,
/// the final committed state, and a step-by-step trace.
struct Outcome {
    std::vector<std::string> committed;
    Dict<std::string, std::string> aborted;
    Dict<std::string, std::vector<Answer>> reads;
    State final_state;
    std::vector<Event> trace;
};

/// The work of `run`, below.
template <Engine E>
class Interleaver {
  public:
    using OnStep = std::function<void(const Event&)>;

    Interleaver(E& engine, const Programs& programs, OnStep on_step) : engine_(engine), on_step_(std::move(on_step)) {
        for (const auto& [name, program] : programs) sessions_.emplace(name, Session{name, program()});
    }

    Outcome run(const Schedule& schedule) {
        for (const std::string& name : schedule) {
            Session& s = sessions_.at(name);
            if (s.finished()) continue;
            ++s.turns;
            drain(&s);
        }
        for (Session* s : begun_) s->turns = 1'000'000'000;  // the schedule is over: let everybody finish
        drain();
        for (const Session* s : begun_) {
            if (!s->finished()) throw std::runtime_error(s->name + " is stuck without a deadlock cycle");
            out_.reads[s->name] = s->reads;
        }
        out_.final_state = engine_.committed_state();
        return out_;
    }

  private:
    struct Session {
        std::string name;
        Transaction code;
        typename E::Txn* tx = nullptr;
        std::optional<Op> op{};  // sent but not answered yet: a blocked statement is sent again
        Answer answer{};
        int turns = 0;  // statements the schedule still allows it to run
        Status status = Status::New;
        std::set<std::string> waits_for{};
        std::vector<Answer> reads{};
        std::size_t begin_order = 0;  // 0 for the first one to start; the largest is the youngest

        bool finished() const { return status == Status::Committed || status == Status::Aborted; }
    };

    void emit(Event e) {
        out_.trace.push_back(std::move(e));
        if (on_step_) on_step_(out_.trace.back());
    }
    void finish_abort(Session& s, const std::string& event_text, const std::string& reason) {
        emit({.txn = s.name, .op = *s.op, .kind = "aborted", .reason = event_text});
        s.status = Status::Aborted;
        out_.aborted[s.name] = reason;
    }

    /// Let `s` send its next statement. False if it has to wait.
    bool step(Session& s) {
        if (s.status == Status::New) {
            s.tx = &engine_.begin(s.name);
            s.status = Status::Active;
            s.begin_order = begun_.size();
            begun_.push_back(&s);
        }
        if (!s.op) s.op = s.code.next(s.answer).value_or(Op{Op::Commit});
        s.answer = {};
        try {
            if (s.op->kind == Op::Commit) {
                engine_.commit(*s.tx);
            } else if (s.op->kind == Op::Abort) {
                engine_.abort(*s.tx);
                finish_abort(s, "user abort", "user abort");
                return true;
            } else {
                s.answer = engine_.execute(*s.tx, *s.op);
            }
        } catch (const Blocked& b) {
            if (s.waits_for != b.holders) {  // report it once, not at every new attempt
                s.waits_for = b.holders;
                emit({.txn = s.name, .op = *s.op, .kind = "blocked", .waits = {b.holders.begin(), b.holders.end()}});
            }
            return false;
        } catch (const Aborted& a) {
            finish_abort(s, a.what(), a.what());
            return true;
        }
        s.waits_for.clear();
        if (s.op->kind == Op::Commit) {
            s.status = Status::Committed;
            out_.committed.push_back(s.name);
            emit({.txn = s.name, .op = *s.op, .kind = "commit"});
        } else {
            if (s.op->returns_data()) s.reads.push_back(s.answer);
            emit({.txn = s.name, .op = *s.op, .kind = "ok", .answer = s.answer});
        }
        s.op.reset();
        --s.turns;
        return true;
    }

    /// Let everybody who has turns left run until nobody can move; break a deadlock and go on.
    /// `first` is the session whose turn it is: it goes first in every round.
    void drain(Session* first = nullptr) {
        for (;;) {
            std::vector<Session*> order = begun_;
            if (first) {
                std::erase(order, first);
                order.insert(order.begin(), first);
            }
            bool progress = false;
            for (Session* s : order)
                if (!s->finished() && s->turns > 0 && step(*s)) progress = true;
            if (progress) continue;

            WaitGraph waits;
            for (const Session* s : begun_)
                if (!s->finished() && !s->waits_for.empty()) waits[s->name] = s->waits_for;
            const std::vector<std::string> cycle = find_cycle(waits);
            if (cycle.empty()) return;
            // The youngest transaction of the cycle has done the least work: abort it.
            const auto older = [&](const std::string& a, const std::string& b) {
                return sessions_.at(a).begin_order < sessions_.at(b).begin_order;
            };
            Session& victim = sessions_.at(*std::max_element(cycle.begin(), cycle.end(), older));
            engine_.abort(*victim.tx);
            finish_abort(victim, "deadlock victim", "deadlock");
        }
    }

    E& engine_;
    OnStep on_step_;
    std::map<std::string, Session> sessions_;
    std::vector<Session*> begun_;  // in the order of their first statement
    Outcome out_;
};

/// Interleave `programs` on `engine`. `schedule` lists transaction names; each occurrence lets that
/// transaction run its next statement (the commit counts as one). Transactions still unfinished when
/// the schedule runs out are driven to completion in turns. `on_step` is called after every event.
template <Engine E>
Outcome run(E& engine, const Programs& programs, const Schedule& schedule,
            std::function<void(const Event&)> on_step = {}) {
    return Interleaver<E>(engine, programs, std::move(on_step)).run(schedule);
}

// ---------------------------------------------------------------- the oracle

/// The meaning of every statement when transactions run one at a time.
inline Answer serial_apply(State& state, const Op& op) {
    switch (op.kind) {
        case Op::Read:
        case Op::ReadForUpdate:
            return state.get(op.key);
        case Op::Write:
            state[op.key] = op.value;
            return Value();
        case Op::Increment:
            return state[op.key] = state.get(op.key).number_or(0) + op.value.number();
        case Op::Scan: {
            Rows rows;
            for (const auto& [key, value] : state)
                if (op.key <= key && key < op.end && !value.is_null()) rows.emplace_back(key, value);
            std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            return rows;
        }
        default:
            throw std::invalid_argument("not a statement: " + repr(op));
    }
}

/// One transaction running alone.
struct Solo {
    std::vector<Answer> reads;
    int statements = 0;
    bool committed = true;  ///< false: the code rolled back
};
inline Solo run_alone(const Program& program, State& state) {
    Solo out;
    Transaction code = program();
    for (std::optional<Op> op = code.next(); op;) {
        if (op->kind == Op::Abort) {
            out.committed = false;
            return out;
        }
        ++out.statements;
        const Answer answer = serial_apply(state, *op);
        if (op->returns_data()) out.reads.push_back(answer);
        op = code.next(answer);
    }
    return out;
}

struct SerialRun {
    Dict<std::string, std::vector<Answer>> reads;
    State state;
    bool all_committed = true;
};
/// Run the programs one after another, in the given order.
inline SerialRun run_serial(const Programs& programs, const std::vector<std::string>& order, const State& initial) {
    SerialRun out;
    out.state = initial;
    for (const std::string& name : order) {
        const Solo solo = run_alone(programs.at(name), out.state);
        if (!solo.committed) {
            out.all_committed = false;
            return out;
        }
        out.reads[name] = solo.reads;
    }
    return out;
}

inline State without_nulls(const State& state) {
    State out;
    for (const auto& [key, value] : state)
        if (!value.is_null()) out[key] = value;
    return out;
}

/// Brute force: the first order of the committed transactions whose serial execution reproduces
/// every read and the final state, or nothing (the history was not serializable).
inline std::optional<std::vector<std::string>> find_serial_order(const Programs& programs, const State& initial,
                                                                 const Outcome& outcome) {
    const std::vector<std::string>& names = outcome.committed;
    const State final_state = without_nulls(outcome.final_state);
    const auto same_reads = [&](const SerialRun& serial) {
        return std::all_of(names.begin(), names.end(),
                           [&](const auto& n) { return serial.reads.at(n) == outcome.reads.at(n); });
    };
    std::vector<std::size_t> perm(names.size());
    std::iota(perm.begin(), perm.end(), 0);
    do {  // n transactions have n! orders: 6 for 3, 24 for 4
        std::vector<std::string> order;
        for (const std::size_t i : perm) order.push_back(names[i]);
        const SerialRun serial = run_serial(programs, order, initial);
        if (serial.all_committed && without_nulls(serial.state) == final_state && same_reads(serial)) return order;
    } while (std::next_permutation(perm.begin(), perm.end()));
    return std::nullopt;
}

// ---------------------------------------------------------------- random transactions for property tests

inline const std::vector<std::string> KEYS = {"a", "b", "c", "d"};
inline const State INITIAL = {{"a", 1}, {"b", 2}, {"c", 3}, {"d", 4}};

/// Send `ops` in order. Every written value depends on what was read before it, so a wrong read
/// also shows up in the final state.
inline Transaction replay(std::vector<Op> ops) {
    i64 seen = 0;
    for (const Op& op : ops) {
        if (op.kind == Op::Write) {
            co_await write(op.key, op.value.number() + seen);
            continue;
        }
        const Answer answer = co_await any_statement(op);
        if (const Rows* rows = std::get_if<Rows>(&answer)) {
            for (const auto& [key, value] : *rows) seen += value.number();
        } else {
            seen += std::get<Value>(answer).number_or(0);
        }
    }
}

/// A random transaction of 2-4 statements over a handful of keys.
inline Program random_program(Random& rng, int tid) {
    // Writing b2 inserts a row into the range that the scans read.
    static const std::vector<std::string> writable = {"a", "b", "c", "d", "b2"};
    std::vector<Op> ops;
    const i64 n = rng.randint(2, 4);
    for (i64 i = 0; i < n; ++i) {
        const double r = rng.random();
        if (r < 0.40) ops.push_back(read(rng.choice(KEYS)));
        else if (r < 0.70) ops.push_back(write(rng.choice(writable), 100 * tid + i));
        else if (r < 0.85) ops.push_back(scan("a", "c"));
        else ops.push_back(increment(rng.choice(KEYS), tid));
    }
    return [ops] { return replay(ops); };
}

/// The statements of a random program, plus 1 for the commit (its list of statements has no branches).
inline int count_statements(const Program& program) {
    State state = INITIAL;
    return run_alone(program, state).statements + 1;
}

/// The serial schedule: all turns of the first transaction, then all turns of the second one, ...
inline Schedule one_after_another(const Programs& programs) {
    Schedule turns;
    for (const auto& [name, program] : programs)
        for (int i = count_statements(program); i > 0; --i) turns.push_back(name);
    return turns;
}

struct History {
    Programs programs;
    Schedule schedule;
};
/// n_txn random programs and a random interleaving of all their statements.
inline History random_history(Random& rng, int n_txn) {
    History h;
    for (int i = 1; i <= n_txn; ++i) h.programs["T" + std::to_string(i)] = random_program(rng, i);
    h.schedule = one_after_another(h.programs);
    rng.shuffle(h.schedule);
    return h;
}

}  // namespace databases
