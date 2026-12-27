#pragma once
/// @file
/// A linearizability checker for key-value register histories (Wing & Gong 1993, with the
/// memoization of Lowe 2017 and the per-key decomposition used by Knossos and Porcupine).
///
/// A history is a set of operations, each with an invocation time, a response time (or none: the
/// client gave up, so the operation may or may not have taken effect) and a result. The history is
/// linearizable if you can pick one instant inside each operation's interval (its linearization
/// point) so that executing the operations one at a time in that order on a single register gives
/// exactly the observed results. Operations whose response never came are optional: they may be
/// placed anywhere after their invocation, or nowhere.
///
/// The search: repeatedly pick an operation that may go next (no other pending operation finished
/// before it started), apply it to the model, recurse; backtrack on a wrong result. Memoizing
/// (set of placed operations, register value) turns the exponential search into something fast for
/// the histories real systems produce. Linearizability is *local* (Herlihy & Wing 1990): a history
/// is linearizable if and only if each key's sub-history is, so keys are checked separately.
///
/// linearizability.cpp checks a few hand-made histories and explains the verdicts.

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace consensus {

using namespace lab;

inline constexpr double INF = std::numeric_limits<double>::infinity();

// ---------------------------------------------------------------- histories

/// What a register holds, and what an operation answers: nothing, yes/no, a number or a word.
using Value = std::variant<std::monostate, bool, i64, std::string>;

inline std::string show(const Value& v) {
    if (const auto* b = std::get_if<bool>(&v)) return repr(*b);
    if (const auto* i = std::get_if<i64>(&v)) return repr(*i);
    if (const auto* s = std::get_if<std::string>(&v)) return *s;
    return "None";
}

enum class Kind { Put, Get, Cas };
inline std::string name(Kind k) { return k == Kind::Put ? "put" : k == Kind::Get ? "get" : "cas"; }

/// One client operation on a register, with the interval in which it happened.
struct Op {
    std::string process;
    Kind kind = Kind::Get;
    std::string key;
    Value a{}, b{};  ///< put: a is the new value; cas (compare and set): b is written if the value is a
    double invoke = 0;
    std::optional<double> response{};  ///< empty: never answered (indeterminate)
    Value result{};
};

/// For example "C cas(x, 0->2) = True [2, 5]": who, what, the answer, and when.
inline std::string describe(const Op& o) {
    std::string args = o.key;
    if (o.kind == Kind::Put) args += ", " + show(o.a);
    if (o.kind == Kind::Cas) args += ", " + show(o.a) + "->" + show(o.b);
    const std::string answer = o.kind == Kind::Put ? "" : " = " + show(o.result);
    const std::string end = o.response ? f("{:.0f}", *o.response) : "?";
    return f("{} {}({}){} [{:.0f}, {}]", o.process, name(o.kind), args, answer, o.invoke, end);
}

struct Step {
    bool fits;    ///< the recorded result is what a register holding `state` would answer
    Value state;  ///< what the register holds afterwards
};
/// Apply op to a register that holds `state`.
inline Step step(const Value& state, const Op& op) {
    switch (op.kind) {
        case Kind::Put: return {true, op.a};
        case Kind::Get: return {op.result == state, state};
        case Kind::Cas:
            // With an unknown result it is placed only if it took effect, so it counts as a success.
            if (!op.response || op.result == Value(true)) return {state == op.a, op.b};
            return {state != op.a, state};
    }
    return {false, state};
}

// ---------------------------------------------------------------- the checker

struct Verdict {
    bool ok = true;
    i64 states_explored = 0;
    std::string explanation{};
    std::vector<Op> culprits{};  ///< operations that could not be placed
};

namespace detail {

/// Hash of one search state: which operations are placed, and what the register holds. (KeyHash would
/// read the bits one by one; std::hash takes whole words, which matters for long histories.)
struct StateHash {
    std::size_t operator()(const std::pair<std::vector<bool>, Value>& s) const {
        return KeyHash::mix(std::hash<std::vector<bool>>{}(s.first), std::hash<Value>{}(s.second));
    }
};

/// The earliest response among the operations not placed yet. An operation that started later than
/// this cannot go next: somebody else had already finished.
inline double horizon(const std::vector<Op>& ops, const std::vector<bool>& done) {
    double h = INF;
    for (std::size_t i = 0; i < ops.size(); ++i)
        if (!done[i]) h = std::min(h, ops[i].response.value_or(INF));
    return h;
}

/// The answered operations that were allowed to go next when the search got stuck.
inline std::vector<Op> stuck(const std::vector<Op>& ops, const std::vector<bool>& done) {
    const double h = horizon(ops, done);
    std::vector<Op> out;
    for (std::size_t i = 0; i < ops.size(); ++i)
        if (!done[i] && ops[i].invoke <= h && ops[i].response) out.push_back(ops[i]);
    return out;
}

inline std::map<std::string, std::vector<Op>> by_key(const std::vector<Op>& ops) {
    std::map<std::string, std::vector<Op>> groups;
    for (const Op& o : ops) groups[o.key].push_back(o);
    return groups;
}

}  // namespace detail

/// Is this single-key history linearizable? Depth-first search over (placed operations, register
/// value) with a memo. Input: one key's operations (unanswered gets are dropped, unanswered puts and
/// CAS are optional) and the initial value. Returns the verdict, the number of states explored, and
/// for a failure the operations stuck at the deepest point reached. This is the Wing & Gong search
/// with Lowe's memo; an operation may go next only if it was invoked before every pending
/// operation's response. README section 3; graded by check section 5 (against brute force, and the
/// anomaly lines) and by the "client histories through Raft are linearizable" line.
inline Verdict check_key(std::vector<Op> ops, const Value& init = {}) {
    std::erase_if(ops, [](const Op& o) { return o.kind == Kind::Get && !o.response; });  // tells us nothing
    std::stable_sort(ops.begin(), ops.end(), [](const Op& x, const Op& y) { return x.invoke < y.invoke; });
    std::vector<bool> done(ops.size());  // done[i]: operation i has its place
    auto left = std::count_if(ops.begin(), ops.end(), [](const Op& o) { return o.response.has_value(); });

    std::unordered_set<std::pair<std::vector<bool>, Value>, detail::StateHash> seen;
    std::vector<bool> deepest = done;
    auto fewest_left = left;

    const std::function<bool(const Value&)> search = [&](const Value& state) {
        if (left == 0) return true;                            // every answered operation has its place
        if (!seen.insert({done, state}).second) return false;  // been here before: the same future
        if (left < fewest_left) fewest_left = left, deepest = done;
        const double limit = detail::horizon(ops, done);       // the earliest response among those not done
        for (std::size_t i = 0; i < ops.size(); ++i) {
            if (ops[i].invoke > limit) break;  // someone else finished before this operation started
            if (done[i]) continue;
            const auto [fits, next] = step(state, ops[i]);
            if (!fits) continue;
            const int answered = ops[i].response.has_value();
            done[i] = true, left -= answered;
            if (search(next)) return true;
            done[i] = false, left += answered;  // backtrack
        }
        return false;
    };

    if (search(init)) return {true, static_cast<i64>(seen.size())};
    const std::vector<Op> culprits = detail::stuck(ops, deepest);
    std::vector<std::string> names;
    for (std::size_t i = 0; i < std::min<std::size_t>(culprits.size(), 4); ++i) names.push_back(describe(culprits[i]));
    return {false, static_cast<i64>(seen.size()), "no valid next operation among: " + join(names, "; "), culprits};
}

/// Linearizability is local: check every key's sub-history on its own.
inline Verdict check_history(const std::vector<Op>& ops, const Value& init = {}) {
    Verdict all;
    for (const auto& [key, history] : detail::by_key(ops)) {
        const Verdict v = check_key(history, init);
        all.states_explored += v.states_explored;
        if (!v.ok) return {false, all.states_explored, "key " + key + ": " + v.explanation, v.culprits};
    }
    return all;
}

// ---------------------------------------------------------------- reference

namespace detail {

/// Does the order respect real time: no operation comes before one that had finished when it started?
inline bool respects_real_time(const std::vector<const Op*>& order) {
    for (std::size_t i = 0; i < order.size(); ++i)
        for (std::size_t j = i + 1; j < order.size(); ++j)
            if (order[j]->response && *order[j]->response < order[i]->invoke) return false;
    return true;
}
/// Does running the operations one at a time in this order give the recorded results?
inline bool legal(const std::vector<const Op*>& order, Value state) {
    for (const Op* o : order) {
        const auto [fits, next] = step(state, *o);
        if (!fits) return false;
        state = next;
    }
    return true;
}

inline bool brute_key(const std::vector<Op>& ops, const Value& init) {
    std::vector<const Op*> answered, optional;
    for (const Op& o : ops) (o.response ? answered : optional).push_back(&o);
    for (unsigned subset = 0; subset < 1u << optional.size(); ++subset) {  // bit i: optional[i] took effect
        std::vector<const Op*> order = answered;
        for (std::size_t i = 0; i < optional.size(); ++i)
            if (subset >> i & 1) order.push_back(optional[i]);
        std::sort(order.begin(), order.end());
        do {
            if (respects_real_time(order) && legal(order, init)) return true;
        } while (std::next_permutation(order.begin(), order.end()));
    }
    return false;
}

}  // namespace detail

/// The definition, literally: try every subset of the unanswered operations and every order that
/// respects real time. Exponential; only for tiny histories (it is the check's oracle).
inline bool brute_force(const std::vector<Op>& ops, const Value& init = {}) {
    for (const auto& [key, history] : detail::by_key(ops))
        if (!detail::brute_key(history, init)) return false;
    return true;
}

// ---------------------------------------------------------------- generators

struct HistoryOptions {
    int n_ops = 6, n_procs = 3;
    double linearizable_bias = 0.5;  ///< how often the results come from a real execution
    double unanswered = 0.15;        ///< probability that a client never hears back
};
/// Random single-key history. With probability `linearizable_bias` the results come from executing
/// the operations at hidden random points inside their intervals (so it is linearizable); otherwise
/// the results are random (usually, not always, non-linearizable).
inline std::vector<Op> random_history(Random& rng, const HistoryOptions& o = {}) {
    std::vector<Op> ops;
    std::vector<double> free_at(static_cast<std::size_t>(o.n_procs));  // a process runs one operation at a time
    const std::vector<Kind> kinds = {Kind::Put, Kind::Put, Kind::Get, Kind::Get, Kind::Cas};
    for (int i = 0; i < o.n_ops; ++i) {
        const auto p = static_cast<std::size_t>(rng.randrange(o.n_procs));
        const double start = free_at[p] + rng.uniform(0, 3);
        const double end = start + rng.uniform(0.5, 6);
        free_at[p] = end;
        Op op{"p" + std::to_string(p), rng.choice(kinds), "x"};
        if (op.kind != Kind::Get) op.a = rng.randint(1, 3);
        if (op.kind == Kind::Cas) op.b = rng.randint(1, 3);
        op.invoke = start, op.response = end;
        ops.push_back(op);
    }
    if (rng.random() < o.linearizable_bias) {
        std::vector<std::pair<double, Op*>> points;
        for (Op& op : ops) points.emplace_back(rng.uniform(op.invoke, *op.response), &op);
        std::stable_sort(points.begin(), points.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
        Value state;
        for (const auto& [at, op] : points) {
            switch (op->kind) {
                case Kind::Put: state = op->a; break;
                case Kind::Get: op->result = state; break;
                case Kind::Cas:
                    op->result = state == op->a;
                    if (state == op->a) state = op->b;
            }
        }
    } else {
        const std::vector<Value> values = {{}, 1, 2, 3};
        for (Op& op : ops) {
            if (op.kind == Kind::Get) op.result = rng.choice(values);
            if (op.kind == Kind::Cas) op.result = rng.random() < 0.5;
        }
    }
    for (Op& op : ops)
        if (rng.random() < o.unanswered) op.response.reset(), op.result = {};
    return ops;
}

// Operations on key x, to write histories by hand: put("A", 1, 0, 3) is A writing 1 during [0, 3].
inline Op put(const std::string& who, i64 value, double from, std::optional<double> to) {
    return {who, Kind::Put, "x", value, {}, from, to};
}
inline Op get(const std::string& who, const Value& seen, double from, double to) {
    return {who, Kind::Get, "x", {}, {}, from, to, seen};
}
inline Op cas(const std::string& who, i64 expected, i64 value, double from, double to, bool done) {
    return {who, Kind::Cas, "x", expected, value, from, to, done};
}

struct Example {
    std::string name;
    std::vector<Op> ops;
};
/// Classic anomalies. Each one is NOT linearizable; a correct checker must say so.
inline std::vector<Example> known_bad_histories() {
    return {
        {"stale read after a completed write", {put("A", 1, 0, 1), put("A", 2, 2, 3), get("B", 1, 4, 5)}},
        {"reads go back in time", {put("A", 1, 0, 1), put("B", 2, 2, 10), get("C", 2, 3, 4), get("C", 1, 5, 6)}},
        {"two CAS from the same value both succeed",
         {put("A", 0, 0, 1), cas("B", 0, 1, 2, 5, true), cas("C", 0, 2, 2, 5, true)}},
        {"read of a value nobody wrote", {put("A", 1, 0, 1), get("B", 7, 2, 3)}},
        {"lost write: read the initial value after a write completed", {put("A", 1, 0, 1), get("B", {}, 2, 3)}},
    };
}
inline std::vector<Example> known_good_histories() {
    return {
        {"read concurrent with a write may see either value",
         {put("A", 1, 0, 1), put("A", 2, 2, 6), get("B", 1, 3, 4), get("C", 2, 5, 7)}},
        {"an unanswered write may take effect late",
         {put("A", 1, 0, 1), put("B", 2, 2, {}), get("C", 1, 3, 4), get("C", 2, 50, 51)}},
    };
}

}  // namespace consensus
