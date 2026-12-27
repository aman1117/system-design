#pragma once
/// @file
/// A multi-version (MVCC) key-value store with five isolation levels, built from scratch.
///
/// What it builds: every write creates a new *version* of a key, stamped with the transaction that
/// created it and, once that transaction commits, a commit timestamp. Readers never overwrite and
/// never block: each read picks the version its isolation level says it may see. Writers take a row
/// lock (held to commit) so two transactions never have uncommitted writes on the same row.
///
///   READ UNCOMMITTED       read the newest version, even uncommitted ones (dirty reads)
///   READ COMMITTED         read the newest *committed* version at the moment of the read
///   MYSQL REPEATABLE READ  InnoDB-style: plain reads use the snapshot taken at the first read,
///                          but writes, SELECT ... FOR UPDATE and UPDATE x = x + 1 act on the
///                          *latest* committed row ("current read"); no write-conflict check
///   SNAPSHOT               PostgreSQL REPEATABLE READ: reads from the snapshot; a write to a row
///                          that someone else committed after our snapshot aborts us
///                          (first-updater-wins, "could not serialize access due to concurrent update")
///   SERIALIZABLE           SNAPSHOT + SSI (Cahill 2008, PostgreSQL 9.1+): track read-write
///                          anti-dependencies between concurrent transactions and abort one when a
///                          transaction has both an incoming and an outgoing one (the "pivot")
///
/// The statements are those of scheduler.hpp, the same for every engine in this folder. `vacuum()`
/// garbage-collects versions that no active snapshot can see, which is exactly what PostgreSQL's
/// VACUUM does.
///
/// Key idea: snapshot isolation is cheap (readers never wait) and prevents most anomalies, but it
/// checks only write-write conflicts, so two transactions that read overlapping data and write
/// *different* rows (write skew) both commit. SSI adds the missing read-write check.
///
///     ./run databases/mvcc

#include "databases/scheduler.hpp"

namespace databases {

enum class Level { ReadUncommitted, ReadCommitted, MySqlRepeatableRead, Snapshot, Serializable };
inline const std::vector<Level> LEVELS = {Level::ReadUncommitted, Level::ReadCommitted, Level::MySqlRepeatableRead,
                                          Level::Snapshot, Level::Serializable};
inline std::string level_name(Level level) {
    static const std::vector<std::string> names = {"READ UNCOMMITTED", "READ COMMITTED", "MYSQL REPEATABLE READ",
                                                   "SNAPSHOT", "SERIALIZABLE"};
    return names[static_cast<std::size_t>(level)];
}
/// Levels where the second writer of a row aborts instead of overwriting the first one's work.
inline bool first_updater_wins(Level level) { return level == Level::Snapshot || level == Level::Serializable; }

struct Version {
    Value value;
    std::string creator;           ///< the transaction that wrote it; empty for the initial data
    std::optional<i64> commit_ts;  ///< empty while the creator has not committed
};
inline std::string repr(const Version& v) {
    return f("{}@{}({})", repr(v.value), v.creator.empty() ? "init" : v.creator,
             v.commit_ts ? f("ts={}", *v.commit_ts) : "uncommitted");
}

class MVCCStore {
  public:
    using Chain = std::vector<Version>;  ///< the versions of one row, in the order they were written

    /// The engine's record of one transaction.
    struct Txn {
        std::string name;
        Level level;
        Status status = Status::Active;
        std::optional<i64> start_ts{};  ///< its snapshot: it sees what committed up to this time
        std::optional<i64> commit_ts{};
        std::map<std::string, bool> writes{};  ///< the rows it has locked; true once it wrote them
        std::set<std::string> in_rw{};         ///< SSI: transactions that read a version we overwrote
        std::set<std::string> out_rw{};        ///< SSI: transactions that overwrote a version we read
    };

    explicit MVCCStore(const State& initial = {}, Level level = Level::Snapshot, bool track_ranges = true)
        : level_(level), track_ranges_(track_ranges) {
        for (const auto& [key, value] : initial) versions[key] = {{value, "", 0}};
    }

    // ---- transaction lifecycle ----------------------------------------------------------

    /// Start a transaction at the store's level, or at its own.
    Txn& begin(const std::string& name, std::optional<Level> level = {}) {
        return txns[name] = Txn{name, level.value_or(level_)};
    }

    /// Commit `tx`. Under SERIALIZABLE first abort it (throw Aborted) if it is `dangerous`: an SSI
    /// pivot with both incoming and outgoing rw-antidependencies. Otherwise take its snapshot if it
    /// has none, advance the clock by one, stamp the new time as commit_ts on `tx` and on every
    /// uncommitted version it created, release its row locks and count stats.commits. README
    /// sections 8-9; graded by transactions_check sections 2-4 and 6 (anomaly matrix, random
    /// histories, lost updates, vacuum).
    void commit(Txn& tx) {
        if (tx.level == Level::Serializable && dangerous(tx)) {
            roll_back(tx);
            throw Aborted("could not serialize access due to read/write dependencies among transactions (SSI pivot)");
        }
        snapshot(tx);
        tx.commit_ts = ++clock_;
        for (const auto& [key, written] : tx.writes)
            for (Version& v : versions.at(key))
                if (is_own(v, tx)) v.commit_ts = tx.commit_ts;
        tx.status = Status::Committed;
        release(tx);
        ++stats.commits;
    }

    void abort(Txn& tx) {
        if (tx.status == Status::Active) roll_back(tx);
    }

    // ---- statements ---------------------------------------------------------------------

    /// Run one statement. Throws Blocked if it must wait for a row lock, Aborted if it cannot succeed.
    Answer execute(Txn& tx, const Op& op) {
        if (tx.status != Status::Active) throw Aborted("transaction is not active");
        // PostgreSQL takes the snapshot at the first statement of any kind; InnoDB at the first
        // plain read, so a locking read can come before it.
        if (first_updater_wins(tx.level)) snapshot(tx);
        switch (op.kind) {
            case Op::Read:
                note_read(tx, op.key);
                return value_of(visible(tx, op.key));
            case Op::Scan:
                return scan(tx, op.key, op.end);
            case Op::Write:
                lock_for_write(tx, op.key);
                install(tx, op.key, op.value);
                return Value();
            case Op::Increment: {
                lock_for_write(tx, op.key);
                const i64 sum = current_read(tx, op.key).number_or(0) + op.value.number();
                install(tx, op.key, sum);
                return Value(sum);
            }
            case Op::ReadForUpdate:
                if (!versions.contains(op.key)) return Value();  // a missing row: nothing to lock
                lock_for_write(tx, op.key);
                hold_lock(tx, op.key);
                return current_read(tx, op.key);
            default:
                throw std::invalid_argument("not a statement: " + repr(op));
        }
    }

    /// The version of `key` that `tx` may read, or nullptr if it sees none. Its own uncommitted write
    /// comes first; then READ UNCOMMITTED takes the newest version, READ COMMITTED the newest one
    /// committed by now, and every other level the newest one with commit_ts <= the snapshot of `tx`
    /// (taken on first use). Takes no locks and changes no version. README section 8; graded by
    /// transactions_check section 2 (anomaly x level matrix), the SNAPSHOT consistent-snapshot line
    /// of section 3 and the vacuum lines of section 6.
    const Version* visible(Txn& tx, const std::string& key) const {
        const Chain& chain = chain_of(key);
        for (const Version& v : chain)
            if (is_own(v, tx)) return &v;
        if (tx.level == Level::ReadUncommitted) return chain.empty() ? nullptr : &chain.back();
        if (tx.level == Level::ReadCommitted) return newest_committed(key);
        return newest_committed(key, snapshot(tx));
    }

    // ---- inspection and garbage collection ------------------------------------------------

    State committed_state() const {
        State out;
        for (const auto& [key, chain] : versions)
            if (const Value v = value_of(newest_committed(key)); !v.is_null()) out[key] = v;
        return out;
    }
    i64 version_count() const {
        i64 n = 0;
        for (const auto& [key, chain] : versions) n += static_cast<i64>(chain.size());
        return n;
    }
    /// The oldest snapshot any active transaction may still read from.
    i64 horizon() const {
        i64 oldest = clock_;
        for (const auto& [name, tx] : txns)
            if (tx.status == Status::Active) oldest = std::min(oldest, tx.start_ts.value_or(clock_));
        return oldest;
    }
    /// Delete the versions no active snapshot can see, and forget the transactions that aborted or
    /// that every active snapshot includes. Returns the number of versions deleted.
    i64 vacuum() {
        const i64 oldest = horizon();
        i64 removed = 0;
        for (auto& [key, chain] : versions) {
            // Everybody reads the newest version at or before the horizon, or a later one.
            const Version* keep = newest_committed(key, oldest);
            if (!keep) continue;
            const i64 keep_ts = *keep->commit_ts;
            removed += static_cast<i64>(
                std::erase_if(chain, [&](const Version& v) { return v.commit_ts && *v.commit_ts < keep_ts; }));
        }
        std::set<std::string> gone;
        for (const auto& [name, tx] : txns) {
            const bool in_every_snapshot = tx.status == Status::Committed && *tx.commit_ts <= oldest;
            if (tx.status == Status::Aborted || in_every_snapshot) gone.insert(name);
        }
        const auto is_gone = [&](const std::string& name) { return gone.count(name) > 0; };
        std::erase_if(txns, [&](const auto& t) { return is_gone(t.first); });
        for (auto& [key, names] : readers_) std::erase_if(names, is_gone);
        std::erase_if(readers_, [](const auto& r) { return r.second.empty(); });
        std::erase_if(range_readers_, [&](const RangeRead& r) { return is_gone(r.txn); });
        stats.versions_vacuumed += removed;
        return removed;
    }

    static Value value_of(const Version* v) { return v ? v->value : Value(); }

    Dict<std::string, Chain> versions;
    std::map<std::string, Txn> txns;
    struct {
        i64 commits = 0, aborts = 0, versions_vacuumed = 0;
    } stats;

  private:
    struct RangeRead {
        std::string txn, lo, hi;
    };

    const Chain& chain_of(const std::string& key) const {
        static const Chain none{};
        const auto it = versions.find(key);
        return it == versions.end() ? none : it->second;
    }
    /// The snapshot of `tx`: the time of its first use.
    i64 snapshot(Txn& tx) const {
        if (!tx.start_ts) tx.start_ts = clock_;
        return *tx.start_ts;
    }
    /// The version with the largest commit_ts, at or before `limit` if one is given.
    const Version* newest_committed(const std::string& key, std::optional<i64> limit = {}) const {
        const Version* best = nullptr;
        for (const Version& v : chain_of(key)) {
            if (!v.commit_ts || (limit && *v.commit_ts > *limit)) continue;
            if (!best || *v.commit_ts > *best->commit_ts) best = &v;
        }
        return best;
    }

    /// Has `tx` written this version, and not committed it yet?
    static bool is_own(const Version& v, const Txn& tx) { return v.creator == tx.name && !v.commit_ts; }

    /// Undo: throw away the versions `tx` created and release its locks.
    void roll_back(Txn& tx) {
        for (const auto& [key, written] : tx.writes) {
            Chain& chain = versions.at(key);
            std::erase_if(chain, [&](const Version& v) { return is_own(v, tx); });
            if (chain.empty()) versions.erase(key);
        }
        tx.status = Status::Aborted;
        release(tx);
        ++stats.aborts;
    }
    void release(const Txn& tx) {
        for (const auto& [key, written] : tx.writes)
            if (const auto it = locks_.find(key); it != locks_.end() && it->second == tx.name) locks_.erase(it);
    }

    // ---- SSI bookkeeping ----------------------------------------------------------------

    /// True if neither transaction committed before the other took its snapshot.
    static bool concurrent(const Txn& a, const Txn& b) {
        const auto before = [](const Txn& x, const Txn& y) {
            return x.status == Status::Committed && y.start_ts && *x.commit_ts <= *y.start_ts;
        };
        return !before(a, b) && !before(b, a);
    }
    /// Is any of these transactions not aborted? One that vacuum has forgotten counts as live: this
    /// can cause an unnecessary abort, but never miss a necessary one.
    bool any_live(const std::set<std::string>& names) const {
        return std::any_of(names.begin(), names.end(), [&](const std::string& n) {
            const auto it = txns.find(n);
            return it == txns.end() || it->second.status != Status::Aborted;
        });
    }
    /// Is `tx` a pivot: somebody read what it overwrote, and somebody overwrote what it read?
    bool dangerous(const Txn& tx) const { return any_live(tx.in_rw) && any_live(tx.out_rw); }

    /// `reader` saw a version that `writer` overwrote: record reader -rw-> writer. `actor` is the one
    /// of the two that is running now: it is aborted if a pivot has already committed.
    void rw_edge(Txn& reader, Txn& writer, Txn& actor) {
        if (reader.name == writer.name || reader.status == Status::Aborted || writer.status == Status::Aborted) return;
        if (reader.level != Level::Serializable || writer.level != Level::Serializable) return;
        if (!concurrent(reader, writer)) return;
        reader.out_rw.insert(writer.name);
        writer.in_rw.insert(reader.name);
        for (const Txn* t : {&reader, &writer})
            if (t->status == Status::Committed && dangerous(*t)) {
                roll_back(actor);
                throw Aborted("SSI: committed pivot " + t->name + " would be part of a cycle");
            }
    }
    /// SSI: `tx` reads `key`. Every newer version it does not see makes an edge to its creator.
    void note_read(Txn& tx, const std::string& key) {
        if (tx.level != Level::Serializable) return;
        readers_[key].insert(tx.name);
        const i64 snap = snapshot(tx);
        for (const Version& v : chain_of(key)) {
            const bool newer = !v.commit_ts || *v.commit_ts > snap;
            if (newer && !v.creator.empty() && v.creator != tx.name) rw_edge(tx, txns.at(v.creator), tx);
        }
    }
    /// SSI: `tx` writes `key`. Everybody who read the row, or scanned a range around it, gets an edge to `tx`.
    void note_write(Txn& tx, const std::string& key) {
        if (tx.level != Level::Serializable) return;
        std::set<std::string> names;
        if (const auto it = readers_.find(key); it != readers_.end()) names = it->second;
        if (track_ranges_)
            for (const RangeRead& r : range_readers_)
                if (r.lo <= key && key < r.hi) names.insert(r.txn);
        for (const std::string& name : names)
            if (const auto it = txns.find(name); it != txns.end()) rw_edge(it->second, tx, tx);
    }

    // ---- the parts of a statement ---------------------------------------------------------

    Rows scan(Txn& tx, const std::string& lo, const std::string& hi) {
        if (tx.level == Level::Serializable && track_ranges_) range_readers_.push_back({tx.name, lo, hi});
        std::vector<std::string> keys;
        for (const auto& [key, chain] : versions)
            if (lo <= key && key < hi) keys.push_back(key);
        std::sort(keys.begin(), keys.end());
        Rows rows;
        for (const std::string& key : keys) {
            note_read(tx, key);
            if (const Value v = value_of(visible(tx, key)); !v.is_null()) rows.emplace_back(key, v);
        }
        return rows;
    }
    /// The checks before any write: wait for the row lock, then first-updater-wins.
    void lock_for_write(Txn& tx, const std::string& key) {
        if (const auto it = locks_.find(key); it != locks_.end() && it->second != tx.name) throw Blocked({it->second});
        if (first_updater_wins(tx.level)) {
            const Version* newest = newest_committed(key);
            if (newest && *newest->commit_ts > snapshot(tx)) {
                roll_back(tx);
                throw Aborted("could not serialize access due to concurrent update");
            }
        }
    }
    void hold_lock(Txn& tx, const std::string& key) {
        locks_[key] = tx.name;
        tx.writes.try_emplace(key, false);
    }
    /// The value an UPDATE or a locking read acts on.
    Value current_read(Txn& tx, const std::string& key) {
        if (const auto it = tx.writes.find(key); it != tx.writes.end() && it->second) return value_of(visible(tx, key));
        if (first_updater_wins(tx.level)) {
            note_read(tx, key);
            return value_of(visible(tx, key));
        }
        return value_of(newest_committed(key));
    }
    /// Append an uncommitted version, or replace the one `tx` already has.
    void install(Txn& tx, const std::string& key, const Value& value) {
        note_write(tx, key);
        hold_lock(tx, key);
        Chain& chain = versions[key];
        const auto own = std::find_if(chain.begin(), chain.end(), [&](const Version& v) { return is_own(v, tx); });
        if (own != chain.end()) own->value = value;
        else chain.push_back({value, tx.name, {}});
        tx.writes[key] = true;
    }

    Level level_;
    bool track_ranges_;
    i64 clock_ = 0;                                         // commit timestamps count commits
    std::map<std::string, std::string> locks_;              // row -> the transaction that may write it
    std::map<std::string, std::set<std::string>> readers_;  // SSI: row -> who read it
    std::vector<RangeRead> range_readers_;                  // SSI: who scanned which range
};

}  // namespace databases
