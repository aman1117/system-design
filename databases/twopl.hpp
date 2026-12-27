#pragma once
/// @file
/// Strict two-phase locking (2PL): a lock manager with shared/exclusive row locks, range locks
/// against phantoms, lock upgrades, a wait-for graph and deadlock detection, plus a single-version
/// store that uses it.
///
/// What it builds:
///   - `LockManager`: S (shared) and X (exclusive) locks on keys, S range locks on [lo, hi) (the toy
///     version of InnoDB next-key locks / SQL Server key-range locks), S -> X upgrades, and a
///     wait-for graph: "T2 waits for T1" is an edge T2 -> T1. A cycle is a deadlock.
///   - `TwoPLStore`: one value per key, updated in place with an undo log. Every read takes S, every
///     write takes X, a scan takes a range lock, and nothing is released until commit or abort (the
///     "strict" in strict 2PL). That discipline alone makes every history serializable: the lock
///     point of each transaction (the moment it holds all its locks) orders it.
///   - `short_read_locks` releases each S lock right after the read: lock-based READ COMMITTED (SQL
///     Server's default without READ_COMMITTED_SNAPSHOT). Not two-phase any more, and the check shows
///     it stops being serializable. `range_locks = false` (row locks only) lets phantoms through, and
///     `locking = false` (no locks at all) allows dirty writes: both are negative controls in
///     transactions_check.cpp.
///
/// Key idea: pessimistic concurrency. Conflicts make transactions *wait* instead of abort, readers
/// block writers and writers block readers, and the price of waiting in both directions is
/// deadlocks, which the database must detect and break by aborting a victim.
///
///     ./run databases/twopl

#include "databases/scheduler.hpp"

namespace databases {

class LockManager {
  public:
    enum Mode { S, X };  ///< shared (to read), exclusive (to write)

    /// COMPATIBLE[held][wanted]: may two transactions hold these locks on one row at the same time?
    static constexpr bool COMPATIBLE[2][2] = {{true, false},    // S is held: S yes, X no
                                              {false, false}};  // X is held: S no,  X no

    /// Grant `mode` on `key` to `tx`, or set wait_for[tx] to the conflicting holders and throw
    /// Blocked(conflicts). Asking again for a lock that is held is a no-op, also asking for S while
    /// holding X; an upgrade S -> X is granted if nobody else holds the key; an X on a key inside
    /// another transaction's range lock [lo, hi) conflicts (no phantoms). A grant clears wait_for[tx].
    /// README section 7; graded by transactions_check section 5 (compatibility, cycle, deadlock
    /// victim, range lock) and the 2PL lines of sections 2-4 and 8.
    void acquire(const std::string& tx, const std::string& key, Mode mode) {
        if (holds(tx, key, X) || holds(tx, key, mode)) return;
        std::set<std::string> conflicts;
        for (const auto& [other, theirs] : holders(key))
            if (other != tx && !COMPATIBLE[theirs][mode]) conflicts.insert(other);
        if (mode == X)
            for (const Range& r : ranges)
                if (r.tx != tx && r.lo <= key && key < r.hi) conflicts.insert(r.tx);
        grant_or_wait(tx, conflicts);
        held[key][tx] = mode;
    }

    /// Lock every key in [lo, hi) for reading, also the keys that do not exist yet.
    void acquire_range(const std::string& tx, const std::string& lo, const std::string& hi) {
        std::set<std::string> conflicts;
        for (auto it = held.lower_bound(lo); it != held.end() && it->first < hi; ++it)
            for (const auto& [other, mode] : it->second)
                if (other != tx && mode == X) conflicts.insert(other);
        grant_or_wait(tx, conflicts);
        ranges.push_back({tx, lo, hi});
    }

    using Holders = std::map<std::string, Mode>;  ///< transaction -> its lock on one key
    const Holders& holders(const std::string& key) const {
        static const Holders nobody{};
        const auto it = held.find(key);
        return it == held.end() ? nobody : it->second;
    }
    bool holds(const std::string& tx, const std::string& key, Mode mode) const {
        const auto it = holders(key).find(tx);
        return it != holders(key).end() && it->second == mode;
    }
    void release(const std::string& tx, const std::string& key) {
        if (const auto it = held.find(key); it != held.end()) {
            it->second.erase(tx);
            if (it->second.empty()) held.erase(it);
        }
    }
    void release_ranges(const std::string& tx) {
        std::erase_if(ranges, [&](const Range& r) { return r.tx == tx; });
    }
    void release_all(const std::string& tx) {
        for (auto& [key, owners] : held) owners.erase(tx);
        std::erase_if(held, [](const auto& row) { return row.second.empty(); });
        release_ranges(tx);
        wait_for.erase(tx);
    }

    /// A cycle in the wait-for graph, or an empty list.
    std::vector<std::string> detect_deadlock() const {
        WaitGraph live = wait_for;  // without the transactions that finished
        for (auto& [tx, others] : live)
            std::erase_if(others, [&](const std::string& o) { return !wait_for.count(o) && !holds_any(o); });
        return find_cycle(live);
    }

    struct Range {
        std::string tx, lo, hi;
    };
    std::map<std::string, Holders> held;  ///< key -> who holds a lock on it
    std::vector<Range> ranges;            ///< S locks on whole ranges
    WaitGraph wait_for;
    struct {
        i64 granted = 0, waits = 0;
    } stats;

  private:
    void grant_or_wait(const std::string& tx, const std::set<std::string>& conflicts) {
        if (!conflicts.empty()) {
            wait_for[tx] = conflicts;
            ++stats.waits;
            throw Blocked(conflicts);
        }
        wait_for.erase(tx);
        ++stats.granted;
    }
    bool holds_any(const std::string& tx) const {
        return std::any_of(held.begin(), held.end(), [&](const auto& row) { return row.second.count(tx) > 0; });
    }
};

struct TwoPLOptions {
    bool short_read_locks = false;  ///< release S right after each read (READ COMMITTED)
    bool range_locks = true;        ///< a scan locks its whole range, not only the rows it found
    bool locking = true;            ///< false: no locks at all
};

/// One value per key, changed in place under locks.
class TwoPLStore {
  public:
    struct Undo {
        std::string key;
        std::optional<Value> old;  ///< empty: the row did not exist
    };
    struct Txn {
        std::string name;
        int seq = 0;  ///< order of BEGIN: a timestamp for the exercises on wait-die and wound-wait
        Status status = Status::Active;
        std::vector<Undo> undo{};
    };

    explicit TwoPLStore(const State& initial = {}, TwoPLOptions options = {}) : data(initial), options_(options) {}

    Txn& begin(const std::string& name) { return txns[name] = Txn{name, next_seq_++}; }

    /// Run one statement. Throws Blocked if it must wait for a lock.
    Answer execute(Txn& tx, const Op& op) {
        if (tx.status != Status::Active) throw Aborted("transaction is not active");
        switch (op.kind) {
            case Op::Read: {
                lock(tx, op.key, LockManager::S);
                const Value v = data.get(op.key);
                if (options_.short_read_locks && locks.holds(tx.name, op.key, LockManager::S))
                    locks.release(tx.name, op.key);
                return v;
            }
            case Op::Scan:
                return scan(tx, op);
            case Op::ReadForUpdate:
                if (!data.contains(op.key)) return Value();  // nothing to lock
                lock(tx, op.key, LockManager::X);
                return data.get(op.key);
            case Op::Write:
                lock(tx, op.key, LockManager::X);
                update(tx, op.key, op.value);
                return Value();
            case Op::Increment: {
                lock(tx, op.key, LockManager::X);
                const Value sum = data.get(op.key).number_or(0) + op.value.number();
                update(tx, op.key, sum);
                return sum;
            }
            default:
                throw std::invalid_argument("not a statement: " + repr(op));
        }
    }
    void commit(Txn& tx) {
        tx.status = Status::Committed;
        locks.release_all(tx.name);
        ++stats.commits;
    }
    void abort(Txn& tx) {
        if (tx.status != Status::Active) return;
        undo_writes(tx, data);
        tx.status = Status::Aborted;
        locks.release_all(tx.name);
        ++stats.aborts;
    }
    /// The data with the in-place writes of every still-active transaction undone.
    State committed_state() const {
        State out = data;
        for (const auto& [name, tx] : txns)
            if (tx.status == Status::Active) undo_writes(tx, out);
        return without_nulls(out);
    }

    State data;
    LockManager locks;
    Dict<std::string, Txn> txns;
    struct {
        i64 commits = 0, aborts = 0;
    } stats;

  private:
    void lock(const Txn& tx, const std::string& key, LockManager::Mode mode) {
        if (options_.locking) locks.acquire(tx.name, key, mode);
    }
    /// Change a row in place and remember how to undo it.
    void update(Txn& tx, const std::string& key, const Value& value) {
        tx.undo.push_back({key, data.contains(key) ? std::optional(data.at(key)) : std::nullopt});
        data[key] = value;
    }
    Answer scan(const Txn& tx, const Op& op) {
        if (options_.locking && options_.range_locks) {
            locks.acquire_range(tx.name, op.key, op.end);
        } else if (options_.locking) {
            std::vector<std::string> keys = data.keys();
            std::sort(keys.begin(), keys.end());
            for (const std::string& key : keys)
                if (op.key <= key && key < op.end) lock(tx, key, LockManager::S);
        }
        const Answer rows = serial_apply(data, op);
        if (options_.short_read_locks) locks.release_ranges(tx.name);
        return rows;
    }
    /// Put back the old values, newest change first.
    static void undo_writes(const Txn& tx, State& state) {
        for (auto u = tx.undo.rbegin(); u != tx.undo.rend(); ++u) {
            if (u->old) state[u->key] = *u->old;
            else state.erase(u->key);
        }
    }

    TwoPLOptions options_;
    int next_seq_ = 0;
};

}  // namespace databases
