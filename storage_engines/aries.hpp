#pragma once
/// @file
/// ARIES-style recovery from scratch: the crash-recovery algorithm behind update-in-place engines
/// (DB2, SQL Server, InnoDB in spirit). A page store with a buffer pool, a write-ahead log with
/// before/after images, fuzzy checkpoints, and the three recovery passes.
///
/// Key idea. The buffer pool is allowed to write a page that holds UNCOMMITTED changes (STEAL: it
/// needs the frame) and is NOT required to write a transaction's pages at commit (NO-FORCE: commit is
/// one sequential log flush, not random page writes). That is the fast policy, and it creates two
/// problems after a crash:
///
///     STEAL    -> disk may hold changes of transactions that never committed  -> need UNDO
///     NO-FORCE -> disk may lack changes of transactions that did commit       -> need REDO
///
/// ARIES (Mohan et al., ACM TODS 1992) solves both with one log:
///
///     WAL rule      a page goes to disk only after the log records up to its pageLSN are durable;
///                   a commit is acknowledged only after its COMMIT record is durable
///     pageLSN       every page remembers the LSN of the last record applied to it, so redo can ask
///                   "is this change already here?" -> redo is idempotent (doing it twice is harmless)
///     recLSN / DPT  the dirty page table maps each dirty page to the first LSN that dirtied it;
///                   redo starts at min(recLSN), not at the start of the log
///     fuzzy ckpt    BEGIN_CKPT ... END_CKPT(ATT, DPT) written while work continues; no page flush;
///                   a master record points at the last complete checkpoint
///     analysis      from the checkpoint: rebuild the transaction table (ATT) and the DPT
///     redo          "repeat history": reapply EVERY logged change (losers' too) whose page might
///                   lack it (in DPT, lsn >= recLSN, pageLSN < lsn)
///     undo          roll back losers in one backward pass (largest LSN first), writing a
///                   compensation log record (CLR) per undone change; a CLR's undoNextLSN skips what
///                   is already undone, so a crash DURING recovery never undoes twice
///
/// Updates are either physical ("set slot to v": before/after images) or physiological ("add d to
/// slot": undo is "add -d"). Redo of a physical image is idempotent by itself; redo of an "add" is
/// not, which is exactly what the pageLSN test is for.
///
///     ./run storage_engines/aries

#include <algorithm>
#include <deque>
#include <map>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/text.hpp"
#include "storage_engines/disk.hpp"  // Crash

namespace storage_engines {

// ---------------------------------------------------------------- the log

/// A log sequence number (LSN) is the position of a record in the log, counted from 1. 0 = none.
inline constexpr i64 NO_LSN = 0;

/// A change of one slot: set it to a value, or add a value to it.
struct Action {
    enum Kind { Set, Add };
    Kind kind = Set;
    i64 value = 0;
    void apply(i64& slot) const { slot = kind == Set ? value : slot + value; }
};

/// A row of the transaction table (ATT): a transaction that has written and not ended.
struct Txn {
    enum Status { Running, Committed, Aborting };
    i64 first = NO_LSN, last = NO_LSN;  ///< its first and its latest log record
    Status status = Running;
};

/// One log record. It never changes once it is appended.
struct Rec {
    enum Kind { Update, Clr, Commit, Abort, End, BeginCkpt, EndCkpt };
    Kind kind = Update;
    int txn = 0;             ///< 0 for checkpoint records
    i64 prev = NO_LSN;       ///< previous record of the same transaction (a backward chain)
    int page = 0, slot = 0;  ///< Update and Clr: what changed ...
    Action redo{};           ///< ... how, ...
    Action undo{};           ///< ... and (Update only) how to take it back
    i64 undo_next = NO_LSN;  ///< Clr: the next record of this transaction that is still to undo
    i64 begin = NO_LSN;      ///< EndCkpt: LSN of its BeginCkpt, and copies of the two tables
    std::map<int, Txn> att{};
    std::map<int, i64> dpt{};
    i64 lsn = NO_LSN;  ///< given by ARIES when the record is appended
};

inline std::string repr(const Rec& r) {
    static const std::vector<std::string> names = {"UPDATE", "CLR", "COMMIT", "ABORT", "END", "BEGIN_CKPT", "END_CKPT"};
    std::string s = f("{:>3} {:<10}", r.lsn, names[r.kind]);
    if (r.txn) s += f(" T{}", r.txn);
    if (r.kind == Rec::Update || r.kind == Rec::Clr)
        s += f(" p{}[{}] {} {}", r.page, r.slot, r.redo.kind == Action::Set ? "set" : "add", r.redo.value);
    if (r.kind == Rec::Clr) s += f(" undoNext={}", r.undo_next == NO_LSN ? "None" : std::to_string(r.undo_next));
    if (r.kind == Rec::EndCkpt) {
        std::vector<int> transactions;
        for (const auto& [txn, row] : r.att) transactions.push_back(txn);
        s += f(" ATT={} DPT={}", transactions, r.dpt);
    }
    return s;
}

// ---------------------------------------------------------------- what survives a power cut

/// The durable half of the engine: the flushed log, the data pages, the master record.
///
/// Every durable action (one log record reaching the log device, one page write, the master record,
/// a log truncation) counts as one crash point; `arm(n)` lets n of them succeed and makes the next
/// one fail. A page write is atomic here (torn pages are section 9's doublewrite / full-page-image
/// problem); a log flush can stop after any record, leaving a durable prefix.
class StableStorage {
  public:
    struct Page {
        i64 lsn = NO_LSN;  ///< pageLSN: the last log record whose change is on this page
        std::vector<i64> slots;
    };

    StableStorage(int n_pages, int slots) : pages(n_pages, Page{NO_LSN, std::vector<i64>(slots)}) {}

    void arm(i64 n) { countdown_ = n; }
    void disarm() { countdown_ = -1; }

    /// The last durable LSN.
    i64 end_lsn() const { return base + std::ssize(log) - 1; }
    const Rec& record(i64 lsn) const {
        if (lsn < base || lsn > end_lsn())
            throw std::out_of_range(f("LSN {} is not in the log ({} to {})", lsn, base, end_lsn()));
        return log[lsn - base];
    }

    // `phase` says what the engine is doing; it names the crash site.
    void append(const Rec& rec, const std::string& phase) {
        _tick("log flush during " + phase);
        log.push_back(rec);
    }
    void write_page(int page, const Page& content, const std::string& phase) {
        _tick("page write during " + phase);
        pages[page] = content;
    }
    void write_master(i64 lsn, const std::string& phase) {
        _tick("master record during " + phase);
        master = lsn;
    }
    /// Drop the records before `lsn`.
    void truncate(i64 lsn, const std::string& phase) {
        if (lsn <= base) return;
        _tick("log truncation during " + phase);
        log.erase(log.begin(), log.begin() + (lsn - base));
        base = lsn;
    }

    std::vector<Page> pages;
    std::vector<Rec> log;  ///< durable records with LSN >= base, in order
    i64 base = 1;
    i64 master = NO_LSN;  ///< the BEGIN_CKPT of the last complete checkpoint
    int next_txn = 1;     ///< transaction numbers (real engines keep this counter in checkpoints)
    i64 checkpoints = 0;

  private:
    void _tick(const std::string& what) {
        if (countdown_ >= 0 && countdown_-- == 0) throw Crash(what);
    }
    i64 countdown_ = -1;  // below 0: never crash
};

// ---------------------------------------------------------------- the engine

/// Negative controls: each knob takes one ingredient away, and must fail the crash test in
/// recovery_check.cpp.
struct Knobs {
    bool redo = true;                   ///< false: undo-only recovery (breaks under NO-FORCE)
    bool undo = true;                   ///< false: redo-only recovery (breaks under STEAL)
    bool page_lsn_check = true;         ///< false: redo ignores pageLSN (applies "add" updates twice)
    bool clrs = true;                   ///< false: undo writes no CLRs (undone changes come back, or are undone twice)
    bool wal_rule = true;               ///< false: pages may reach disk before their log records
    bool redo_from_checkpoint = false;  ///< true: redo starts at the checkpoint, not at min(recLSN)
};

/// What one recovery did.
struct RecoveryStats {
    i64 log_records = 0, log_end = 0;  ///< durable records found, and the last LSN
    i64 analysis_start = 0, redo_start = 0;
    i64 losers = 0;            ///< transactions to roll back
    i64 redone = 0;            ///< records applied again ...
    i64 redone_loser = 0;      ///< ... of which losers' records
    i64 skipped_dpt = 0;       ///< the page was written after this change (recLSN says so)
    i64 skipped_page_lsn = 0;  ///< the change was already on the page (pageLSN says so)
    i64 undone = 0;
};

/// The volatile half of the engine: log tail, buffer pool, ATT and DPT. A crash is simulated by
/// throwing this object away and building a new one on the same storage. Names that start with an
/// underscore are internal steps.
class ARIES {
  public:
    explicit ARIES(StableStorage& storage, std::size_t pool_pages = 3, Knobs knobs = {})
        : st(storage), pool_pages(pool_pages), knobs(knobs), next_lsn(st.end_lsn() + 1), flushed_lsn(st.end_lsn()) {}

    // ---- transactions
    int begin() { return st.next_txn++; }

    i64 read(int page, int slot) { return _fetch(page).slots[slot]; }
    /// Every slot of every page, in order.
    std::vector<i64> read_all() {
        std::vector<i64> out;
        for (int p = 0; p < std::ssize(st.pages); ++p) {
            const Frame& f = _fetch(p);
            out.insert(out.end(), f.slots.begin(), f.slots.end());
        }
        return out;
    }

    /// Log the change with its inverse, then apply it to the page in the pool. Returns its LSN.
    i64 update(int txn, int page, int slot, const Action& change) {
        Frame& f = _fetch(page);
        const Action inverse =
            change.kind == Action::Set ? Action{Action::Set, f.slots[slot]} : Action{Action::Add, -change.value};
        Txn& t = att[txn];
        t.last = _append({.kind = Rec::Update,
                          .txn = txn,
                          .prev = t.last,
                          .page = page,
                          .slot = slot,
                          .redo = change,
                          .undo = inverse});
        if (t.first == NO_LSN) t.first = t.last;
        change.apply(f.slots[slot]);
        f.lsn = t.last;
        _dirty(page, f, t.last);
        return t.last;
    }

    /// NO-FORCE: one log flush, zero page writes. Durable when this returns.
    void commit(int txn) {
        const auto t = att.find(txn);
        if (t == att.end()) return;  // it wrote nothing
        t->second.last = _append({.kind = Rec::Commit, .txn = txn, .prev = t->second.last});
        t->second.status = Txn::Committed;
        flush_log(t->second.last);                                        // the commit point
        _append({.kind = Rec::End, .txn = txn, .prev = t->second.last});  // lazily flushed
        att.erase(t);
    }

    void abort(int txn) {
        const auto t = att.find(txn);
        if (t == att.end()) return;
        t->second.last = _append({.kind = Rec::Abort, .txn = txn, .prev = t->second.last});
        t->second.status = Txn::Aborting;
        _undo({txn});
    }

    // ---- what runs in the background
    /// Make every record with LSN <= upto durable, one record at a time.
    void flush_log(i64 upto) {
        while (!tail.empty() && tail.front().lsn <= upto) {
            st.append(tail.front(), phase);
            flushed_lsn = tail.front().lsn;
            tail.pop_front();
        }
    }
    /// A background writer: STEAL at any moment, committed or not.
    void flush_random_page(Random& rng) {
        std::vector<int> dirty;
        for (const auto& [page, f] : pool)
            if (f.dirty) dirty.push_back(page);
        std::sort(dirty.begin(), dirty.end());
        if (!dirty.empty()) _write_back(rng.choice(dirty));
    }

    // ---- fuzzy checkpoints: work may continue between begin and end
    void begin_checkpoint() {
        if (ckpt_begin == NO_LSN) ckpt_begin = _append({.kind = Rec::BeginCkpt});
    }
    /// Log copies of ATT and DPT (no page is flushed), make them durable, point the master record at
    /// this checkpoint, then drop log records no recovery can need any more.
    void end_checkpoint() {
        if (ckpt_begin == NO_LSN) return;
        const i64 lsn = _append({.kind = Rec::EndCkpt, .begin = ckpt_begin, .att = att, .dpt = dpt});
        flush_log(lsn);
        st.write_master(ckpt_begin, phase);
        ++st.checkpoints;
        // Analysis starts at the checkpoint, redo at the oldest recLSN, undo ends at a loser's first record.
        i64 keep = ckpt_begin;
        for (const auto& [page, rec_lsn] : dpt) keep = std::min(keep, rec_lsn);
        for (const auto& [txn, t] : att) keep = std::min(keep, t.first);
        st.truncate(keep, phase);
        ckpt_begin = NO_LSN;
    }

    // ---- recovery
    /// Restart after a crash: analysis (rebuild ATT and DPT from the last END_CKPT; log END for
    /// committed txns), redo (repeat history from min recLSN, skipping pages not in the DPT or with
    /// pageLSN >= lsn), undo (_undo(losers)), then an end-of-recovery checkpoint.
    /// Honors the knobs (redo, undo, page_lsn_check, redo_from_checkpoint). Returns what it did.
    /// README section 13; graded by every line of recovery_check.cpp.
    RecoveryStats recover() {
        stats = {.log_records = std::ssize(st.log), .log_end = st.end_lsn()};
        // 1. Analysis: from the last checkpoint, rebuild ATT and DPT as they were at the crash.
        phase = "analysis";
        std::map<int, i64> crash_dpt;  // not this->dpt: the new pool is still empty, so nothing in it is dirty
        i64 start = st.base;
        if (st.master != NO_LSN) {
            start = st.master;
            for (i64 lsn = start; lsn <= st.end_lsn(); ++lsn)
                if (const Rec& rec = st.record(lsn); rec.kind == Rec::EndCkpt && rec.begin == st.master) {
                    att = rec.att, crash_dpt = rec.dpt;
                    break;
                }
        }
        for (i64 lsn = start; lsn <= st.end_lsn(); ++lsn) {
            const Rec& rec = st.record(lsn);
            if (rec.txn) {
                Txn& t = att.try_emplace(rec.txn, Txn{lsn, lsn}).first->second;
                t.last = std::max(t.last, lsn);
                if (rec.kind == Rec::Commit) t.status = Txn::Committed;
                else if (rec.kind == Rec::Abort) t.status = Txn::Aborting;
                else if (rec.kind == Rec::End) att.erase(rec.txn);
            }
            // recLSN: try_emplace keeps the FIRST LSN that dirtied the page.
            if (rec.kind == Rec::Update || rec.kind == Rec::Clr) crash_dpt.try_emplace(rec.page, lsn);
        }
        stats.analysis_start = start;
        std::vector<int> losers;
        for (auto t = att.begin(); t != att.end();) {
            if (t->second.status == Txn::Committed) {  // a winner whose END was lost
                _append({.kind = Rec::End, .txn = t->first, .prev = t->second.last});
                t = att.erase(t);
            } else {
                losers.push_back(t->first);
                ++t;
            }
        }
        stats.losers = std::ssize(losers);

        // 2. Redo: repeat history from the oldest recLSN.
        phase = "redo";
        i64 redo_lsn = st.end_lsn() + 1;
        for (const auto& [page, rec_lsn] : crash_dpt) redo_lsn = std::min(redo_lsn, rec_lsn);
        if (knobs.redo_from_checkpoint) redo_lsn = std::max(redo_lsn, st.master);
        stats.redo_start = redo_lsn;
        for (i64 lsn = redo_lsn; knobs.redo && lsn <= st.end_lsn(); ++lsn) {
            const Rec rec = st.record(lsn);  // a copy: evicting a page may flush log records behind it
            if (rec.kind != Rec::Update && rec.kind != Rec::Clr) continue;
            const auto dirty = crash_dpt.find(rec.page);
            if (dirty == crash_dpt.end() || lsn < dirty->second) {
                ++stats.skipped_dpt;  // the page reached disk after this change
                continue;
            }
            Frame& f = _fetch(rec.page);
            if (knobs.page_lsn_check && f.lsn >= lsn) {
                ++stats.skipped_page_lsn;  // already on the page: idempotent redo
                continue;
            }
            rec.redo.apply(f.slots[rec.slot]);
            f.lsn = lsn;
            _dirty(rec.page, f, lsn);
            ++stats.redone;
            stats.redone_loser += att.count(rec.txn);
        }

        // 3. Undo: roll back the losers, logging CLRs.
        phase = "undo";
        if (knobs.undo) _undo(losers);

        // A checkpoint makes the CLRs and ENDs durable and bounds the next recovery.
        phase = "end-of-recovery checkpoint";
        begin_checkpoint();
        end_checkpoint();
        phase = "normal operation";
        return stats;
    }

    struct Frame : StableStorage::Page {
        bool dirty = false;
    };

    StableStorage& st;
    std::size_t pool_pages;
    Knobs knobs;
    i64 next_lsn, flushed_lsn;
    std::deque<Rec> tail;     ///< records appended but not yet durable
    Dict<int, Frame> pool;    ///< page -> frame, least recently used first
    std::map<int, i64> dpt;   ///< dirty page table: page -> recLSN
    std::map<int, Txn> att;   ///< transaction table
    i64 ckpt_begin = NO_LSN;  ///< the checkpoint that has begun and not ended
    std::string phase = "normal operation";
    RecoveryStats stats;
    std::vector<Rec> recovery_log;  ///< records written by recover(), for the demo

  private:
    // ---- log
    i64 _append(Rec rec) {
        rec.lsn = next_lsn++;
        tail.push_back(rec);
        if (phase != "normal operation") recovery_log.push_back(rec);
        return rec.lsn;
    }
    const Rec& _record(i64 lsn) const { return lsn > flushed_lsn ? tail.at(lsn - flushed_lsn - 1) : st.record(lsn); }

    // ---- buffer pool
    void _write_back(int page) {
        Frame& f = pool.at(page);
        if (!f.dirty) return;
        if (knobs.wal_rule) flush_log(f.lsn);  // WAL: the log reaches disk before the page
        st.write_page(page, f, phase);
        f.dirty = false;
        dpt.erase(page);
    }
    /// The page in the pool, read from disk if it is not there. Valid until the next _fetch.
    Frame& _fetch(int page) {
        if (const auto f = pool.find(page); f != pool.end()) {
            pool.move_to_end(page);
            return f->second;
        }
        while (pool.size() >= pool_pages) {
            const int victim = pool.front().first;
            _write_back(victim);  // STEAL: the victim may hold uncommitted data
            pool.erase(victim);
        }
        return pool[page] = Frame{st.pages[page]};
    }
    void _dirty(int page, Frame& f, i64 lsn) {
        f.dirty = true;
        dpt.try_emplace(page, lsn);  // recLSN: the first LSN that dirtied the page
    }

    /// One backward pass over all losers, largest LSN first (ARIES' ToUndo set, a max-heap).
    /// Update: apply rec.undo and log a CLR (redo = rec.undo, undo_next = rec.prev); Clr: jump to its
    /// undo_next (never undo twice); reaching NO_LSN logs END and drops the txn from the ATT.
    /// With knobs.clrs = false (negative control) it undoes in place and logs nothing.
    /// README section 13; graded by recovery_check sections 1-3 and the "undo without CLRs" controls.
    void _undo(const std::vector<int>& losers) {
        std::priority_queue<std::pair<i64, int>> to_undo;  // (LSN, transaction)
        for (const int txn : losers) to_undo.push({att.at(txn).last, txn});
        while (!to_undo.empty()) {
            const auto [lsn, txn] = to_undo.top();
            to_undo.pop();
            const Rec rec = _record(lsn);  // a copy: the log may move while we append to it
            Txn& t = att.at(txn);
            i64 next = rec.prev;
            if (rec.kind == Rec::Update) {
                Frame& f = _fetch(rec.page);
                rec.undo.apply(f.slots[rec.slot]);
                if (knobs.clrs) {
                    t.last = _append({.kind = Rec::Clr,
                                      .txn = txn,
                                      .prev = t.last,
                                      .page = rec.page,
                                      .slot = rec.slot,
                                      .redo = rec.undo,
                                      .undo_next = rec.prev});
                    f.lsn = t.last;  // the undo is itself a logged, redo-able change
                    _dirty(rec.page, f, t.last);
                } else {  // broken: undo in place, nothing logged
                    _dirty(rec.page, f, next_lsn);
                }
                ++stats.undone;
            } else if (rec.kind == Rec::Clr) {
                next = rec.undo_next;  // skip everything this CLR already undid
            }
            if (next == NO_LSN) {
                _append({.kind = Rec::End, .txn = txn, .prev = t.last});
                att.erase(txn);
            } else {
                to_undo.push({next, txn});
            }
        }
    }
};

// ---------------------------------------------------------------- crash testing

struct CrashTestOptions {
    int rounds = 3;  ///< power cuts per test, each on the database the last recovery left behind
    int steps = 60;  ///< random actions between two power cuts
    int n_pages = 8, slots = 3;
    std::size_t pool_pages = 4;
    std::vector<Action::Kind> ops = {Action::Set, Action::Add};
    double recovery_crash_p = 0.5;  ///< chance that a recovery is cut too
    int max_recovery_crashes = 4;
    double flush_p = 0.05;  ///< chance per step of a background page write
    double ckpt_p = 0.05;   ///< chance per step that a checkpoint begins, and that it ends
    i64 crash_within = 80;  ///< the power fails within this many durable actions
    Knobs knobs{};
};

/// Totals of one or more crash tests.
struct CrashStats {
    i64 wrong = 0;  ///< tests in which a recovered database was not the reference
    i64 crashes = 0, recovery_crashes = 0;
    Dict<std::string, i64> sites;  ///< where the power failed
    i64 commits = 0, aborts = 0, losers = 0;
    i64 redone = 0, redone_loser = 0, skipped_page_lsn = 0, undone = 0;
    i64 wal_violations = 0;                ///< pages on disk that are newer than the durable log
    i64 analysis_span = 0, redo_span = 0;  ///< LSNs scanned by analysis and by redo
    i64 log_span = 0;                      ///< LSNs written before the crash
    i64 max_log = 0;                       ///< most records the durable log ever held
    i64 checkpoints = 0;

    CrashStats& operator+=(const CrashStats& o) {
        wrong += o.wrong, crashes += o.crashes, recovery_crashes += o.recovery_crashes;
        for (const auto& [site, n] : o.sites) sites[site] += n;
        commits += o.commits, aborts += o.aborts, losers += o.losers;
        redone += o.redone, redone_loser += o.redone_loser, skipped_page_lsn += o.skipped_page_lsn, undone += o.undone;
        wal_violations += o.wal_violations;
        analysis_span += o.analysis_span, redo_span += o.redo_span, log_span += o.log_span;
        max_log = std::max(max_log, o.max_log);
        checkpoints += o.checkpoints;
        return *this;
    }
};

/// Random concurrent transactions, at most 3 at a time, and the reference that the database must
/// equal after a crash. Strict two-phase locking: a transaction holds the slots it wrote until it
/// ends, so no other transaction can see or overwrite uncommitted data.
class RandomTransactions {
  public:
    RandomTransactions(std::vector<i64> state, const CrashTestOptions& o) : committed(std::move(state)), o_(o) {}

    /// One random action. Throws Crash if the power fails during it.
    void step(ARIES& db, Random& rng, CrashStats& out) {
        const double r = rng.random();
        if (r < 0.12 && active_.size() < 3) {
            active_.push_back(db.begin());
        } else if (r < 0.62 && !active_.empty()) {
            const int t = rng.choice(active_);
            const int slot = static_cast<int>(rng.randrange(std::ssize(committed)));
            if (const auto lock = locks_.find(slot); lock != locks_.end() && lock->second != t)
                return;  // another transaction holds the lock
            const Action::Kind kind = rng.choice(o_.ops);
            const Action change{kind, rng.randrange(1, 100)};
            db.update(t, slot / o_.slots, slot % o_.slots, change);
            locks_[slot] = t;
            writes_[t].push_back({slot, change});
        } else if (r < 0.72 && !active_.empty()) {
            const int t = committing_ = rng.choice(active_);
            db.commit(t);  // acknowledged once this returns
            committing_ = 0;
            committed = _with_writes_of(t);
            _forget(t);
            ++out.commits;
        } else if (r < 0.77 && !active_.empty()) {
            const int t = rng.choice(active_);
            db.abort(t);
            _forget(t);
            ++out.aborts;
        } else if (r < 0.77 + o_.flush_p) {
            db.flush_random_page(rng);
        } else if (r < 0.77 + o_.flush_p + o_.ckpt_p) {
            db.begin_checkpoint();
        } else if (r < 0.77 + o_.flush_p + 2 * o_.ckpt_p) {
            db.end_checkpoint();
        }
    }

    /// Is this a correct state after the crash? The acknowledged commits; plus, if the power failed
    /// while a commit was flushing its log records, possibly that transaction too, all or nothing.
    bool accepts(const std::vector<i64>& state) const {
        return state == committed || (committing_ && state == _with_writes_of(committing_));
    }

    std::vector<i64> committed;  ///< every slot after the acknowledged commits, applied in commit order

  private:
    struct Write {
        int slot;
        Action change;
    };
    std::vector<i64> _with_writes_of(int txn) const {
        std::vector<i64> state = committed;
        if (const auto w = writes_.find(txn); w != writes_.end())
            for (const auto& [slot, change] : w->second) change.apply(state[slot]);
        return state;
    }
    void _forget(int txn) {
        writes_.erase(txn);
        std::erase(active_, txn);
        std::erase_if(locks_, [&](const auto& lock) { return lock.second == txn; });
    }

    const CrashTestOptions& o_;
    std::vector<int> active_;
    std::map<int, std::vector<Write>> writes_;  // per transaction
    std::map<int, int> locks_;                  // slot -> transaction
    int committing_ = 0;                        // the transaction whose commit is not acknowledged yet
};

/// Random transactions, a power cut at a random durable action, then recovery, itself cut at random
/// points (and recovered again). After each successful recovery the database must equal the
/// reference. Then the next round continues on the recovered database.
inline CrashStats crash_test(i64 seed, const CrashTestOptions& o = {}) {
    Random rng(seed);
    StableStorage st(o.n_pages, o.slots);
    std::optional<ARIES> db(std::in_place, st, o.pool_pages, o.knobs);
    std::vector<i64> state(static_cast<std::size_t>(o.n_pages) * o.slots);
    CrashStats out;
    for (int round = 0; round < o.rounds; ++round) {
        RandomTransactions work(state, o);
        st.arm(rng.randrange(o.crash_within));
        try {
            for (int i = 0; i < o.steps; ++i) {
                work.step(*db, rng, out);
                out.max_log = std::max<i64>(out.max_log, std::ssize(st.log));
            }
            ++out.sites["power cut between actions"];
        } catch (const Crash& e) {
            ++out.sites[e.what()];
        }
        st.disarm();
        ++out.crashes;
        out.checkpoints = st.checkpoints;  // completed so far, before this recovery
        for (const auto& page : st.pages) out.wal_violations += page.lsn > st.end_lsn();

        RecoveryStats s;
        for (int tries = 0;; ++tries) {
            // Recovery may run with less memory than before the crash; a 1-frame pool writes every
            // redone page back during redo, which puts crash points inside that pass.
            db.emplace(st, rng.choice(std::vector<std::size_t>{1, o.pool_pages}), o.knobs);
            if (tries < o.max_recovery_crashes && rng.random() < o.recovery_crash_p) st.arm(rng.randrange(12));
            try {
                s = db->recover();
                break;
            } catch (const Crash& e) {
                ++out.sites[e.what()];
                ++out.recovery_crashes;
            } catch (const std::out_of_range&) {  // a broken variant needed a truncated record
                ++out.wrong;
                return out;
            }
        }
        st.disarm();
        out.losers += s.losers, out.redone += s.redone, out.redone_loser += s.redone_loser;
        out.skipped_page_lsn += s.skipped_page_lsn, out.undone += s.undone;
        out.redo_span += s.log_end - s.redo_start + 1;
        out.analysis_span += s.log_end - s.analysis_start + 1;
        out.log_span += s.log_end;
        state = db->read_all();
        if (!work.accepts(state)) {
            ++out.wrong;
            return out;
        }
    }
    return out;
}

// ---------------------------------------------------------------- one crash you can read

struct Scenario {
    StableStorage storage;  ///< at the moment of the power cut
    int t1 = 0, t2 = 0, t3 = 0;
};
/// T1 commits, T2 is in flight at the crash, T3 aborted; a fuzzy checkpoint in between.
inline Scenario scenario() {
    Scenario s{StableStorage(3, 2)};
    ARIES db(s.storage, 2);
    s.t1 = db.begin(), s.t2 = db.begin(), s.t3 = db.begin();
    db.update(s.t1, 0, 0, {Action::Set, 10});
    db.update(s.t2, 1, 0, {Action::Add, 5});
    db.begin_checkpoint();
    db.update(s.t1, 2, 1, {Action::Set, 7});  // fetching p2 evicts p0: T1's uncommitted write
    db.end_checkpoint();
    db.commit(s.t1);  // NO-FORCE: T1's pages stay in the pool
    db.update(s.t2, 0, 1, {Action::Add, 3});
    db.update(s.t3, 1, 1, {Action::Set, 99});
    db.abort(s.t3);  // normal rollback writes a CLR
    db.update(s.t2, 2, 0, {Action::Add, 4});
    db.flush_log(db.next_lsn - 1);  // say a group commit flushed everything
    return s;
}
inline const std::vector<i64> EXPECTED_AFTER_SCENARIO = {10, 0, 0, 0, 0, 7};  ///< T1's two writes only

}  // namespace storage_engines
