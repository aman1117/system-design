"""
ARIES-style recovery from scratch: the crash-recovery algorithm behind update-in-place engines
(DB2, SQL Server, InnoDB in spirit). A page store with a buffer pool, a write-ahead log with
before/after images, fuzzy checkpoints, and the three recovery passes.

Key idea. The buffer pool is allowed to write a page that holds UNCOMMITTED changes (STEAL:
it needs the frame) and is NOT required to write a transaction's pages at commit (NO-FORCE:
commit is one sequential log flush, not random page writes). That is the fast policy, and it
creates two problems after a crash:

    STEAL    -> disk may hold changes of transactions that never committed  -> need UNDO
    NO-FORCE -> disk may lack changes of transactions that did commit       -> need REDO

ARIES (Mohan et al., ACM TODS 1992) solves both with one log:

    WAL rule      a page goes to disk only after the log records up to its pageLSN are durable;
                  a commit is acknowledged only after its COMMIT record is durable
    pageLSN       every page remembers the LSN of the last record applied to it, so redo can
                  ask "is this change already here?" -> redo is idempotent
    recLSN / DPT  the dirty page table maps each dirty page to the first LSN that dirtied it;
                  redo starts at min(recLSN), not at the start of the log
    fuzzy ckpt    BEGIN_CKPT ... END_CKPT(ATT, DPT) written while work continues; no page
                  flush; a master record points at the last complete checkpoint
    analysis      from the checkpoint: rebuild the transaction table (ATT) and the DPT
    redo          "repeat history": reapply EVERY logged change (losers' too) whose page might
                  lack it (in DPT, lsn >= recLSN, pageLSN < lsn)
    undo          roll back losers in one backward pass (largest LSN first), writing a
                  compensation log record (CLR) per undone change; a CLR's undoNextLSN skips
                  what is already undone, so a crash DURING recovery never undoes twice

Updates are either physical ("set slot to v": before/after images) or physiological ("add d
to slot": undo is "add -d"). Redo of a physical image is idempotent by itself; redo of an
"add" is not, which is exactly what the pageLSN test is for.

Knobs for negative controls (each must fail the crash test in recovery_check.py):
    redo=False             undo-only recovery    (breaks under NO-FORCE)
    undo=False             redo-only recovery    (breaks under STEAL)
    page_lsn_check=False   redo ignores pageLSN  (double-applies "add" updates)
    clrs=False             undo writes no CLRs   (a crash during recovery or after an abort
                                                  re-applies or double-undoes)
    wal_rule=False         pages may reach disk before their log records
    redo_from="checkpoint" redo starts at the checkpoint, not at min(recLSN)

Run:
    python storage_engines/aries.py
"""
from __future__ import annotations

import heapq
import random
from collections import OrderedDict


class Crash(Exception):
    """Raised by StableStorage when the injected power cut is reached."""


class Rec:
    """One log record. Immutable once appended."""
    __slots__ = ("lsn", "kind", "txn", "prev", "page", "slot", "redo", "undo", "undo_next",
                 "begin", "att", "dpt")

    def __init__(self, kind, txn=None, prev=None, page=None, slot=None, redo=None, undo=None,
                 undo_next=None, begin=None, att=None, dpt=None):
        self.lsn = None
        self.kind = kind          # update, clr, commit, abort, end, begin_ckpt, end_ckpt
        self.txn = txn
        self.prev = prev          # previous LSN of the same transaction (a backward chain)
        self.page, self.slot = page, slot
        self.redo = redo          # ("set", value) or ("add", delta)
        self.undo = undo          # inverse action (update records only)
        self.undo_next = undo_next  # CLR: next LSN of this transaction still to undo
        self.begin = begin        # end_ckpt: LSN of its begin_ckpt
        self.att, self.dpt = att, dpt  # end_ckpt: snapshots of the two tables

    def __repr__(self):
        if self.kind in ("update", "clr"):
            extra = f" p{self.page}[{self.slot}] {self.redo[0]} {self.redo[1]}"
            if self.kind == "clr":
                extra += f" undoNext={self.undo_next}"
        elif self.kind == "end_ckpt":
            extra = f" ATT={sorted(self.att)} DPT={self.dpt}"
        else:
            extra = ""
        who = f" T{self.txn}" if self.txn is not None else ""
        return f"{self.lsn:>3} {self.kind.upper():<10}{who}{extra}"


class StableStorage:
    """What survives a power cut: the flushed log, the data pages, the master record.

    Every durable action (one log record reaching the log device, one page write, the master
    record, a log truncation) counts as one crash point; `arm(n)` makes the n-th one fail.
    A page write is atomic here (torn pages are section 9's doublewrite / full-page-image
    problem); a log flush can stop after any record, leaving a durable prefix."""

    def __init__(self, n_pages: int, slots: int):
        self.slots = slots
        self.pages = {p: (0, [0] * slots) for p in range(n_pages)}  # page -> (pageLSN, data)
        self.log = []             # durable records with LSN >= self.base, in order
        self.base = 1
        self.master = None        # LSN of the BEGIN_CKPT of the last complete checkpoint
        self.next_txn = 1         # txn-id allocator (real engines persist it in checkpoints)
        self.checkpoints = 0
        self.countdown = -1
        self.points = 0
        self.records_written = 0

    def arm(self, n: int) -> None:
        self.countdown = n

    def disarm(self) -> None:
        self.countdown = -1

    def _tick(self, what: str) -> None:
        self.points += 1
        if self.countdown == 0:
            self.countdown = -1
            raise Crash(what)
        if self.countdown > 0:
            self.countdown -= 1

    def end_lsn(self) -> int:
        return self.base + len(self.log) - 1

    def record(self, lsn: int) -> Rec:
        if lsn < self.base:
            raise LookupError(f"LSN {lsn} was truncated (log starts at {self.base})")
        return self.log[lsn - self.base]

    def append(self, rec: Rec, phase: str) -> None:
        self._tick(f"log flush during {phase}")
        self.log.append(rec)
        self.records_written += 1

    def write_page(self, page: int, page_lsn: int, data: list, phase: str) -> None:
        self._tick(f"page write during {phase}")
        self.pages[page] = (page_lsn, list(data))

    def write_master(self, lsn: int, phase: str) -> None:
        self._tick(f"master record during {phase}")
        self.master = lsn

    def truncate(self, lsn: int, phase: str) -> None:
        if lsn <= self.base:
            return
        self._tick(f"log truncation during {phase}")
        del self.log[:lsn - self.base]
        self.base = lsn


class Frame:
    __slots__ = ("page_lsn", "data", "dirty")

    def __init__(self, page_lsn, data):
        self.page_lsn, self.data, self.dirty = page_lsn, data, False


class Txn:
    __slots__ = ("first", "last", "status")

    def __init__(self, first, last, status="running"):
        self.first, self.last, self.status = first, last, status


def apply_action(data: list, slot: int, action) -> None:
    op, v = action
    data[slot] = v if op == "set" else data[slot] + v


class ARIES:
    """The volatile half of the engine: log tail, buffer pool, ATT and DPT. A crash is
    simulated by throwing this object away and building a new one on the same storage."""

    def __init__(self, stable: StableStorage, pool_pages: int = 3, redo: bool = True,
                 undo: bool = True, page_lsn_check: bool = True, clrs: bool = True,
                 wal_rule: bool = True, redo_from: str = "min_rec_lsn"):
        self.st = stable
        self.pool_pages = pool_pages
        self.do_redo, self.do_undo = redo, undo
        self.page_lsn_check, self.clrs, self.wal_rule = page_lsn_check, clrs, wal_rule
        self.redo_from = redo_from
        self.next_lsn = stable.end_lsn() + 1
        self.flushed_lsn = stable.end_lsn()
        self.tail = []            # appended but not yet durable records
        self.pool = OrderedDict()  # page -> Frame, in LRU order
        self.dpt = {}             # page -> recLSN
        self.att = {}             # txn -> Txn(first, last, status)
        self.ckpt_begin = None
        self.phase = "normal operation"
        self.stats = {}
        self.recovery_log = []    # records written by recover(), for the demo

    # ---------------------------------------------------------------- log
    def _append(self, rec: Rec) -> int:
        rec.lsn = self.next_lsn
        self.next_lsn += 1
        self.tail.append(rec)
        if self.phase != "normal operation":
            self.recovery_log.append(rec)
        return rec.lsn

    def flush_log(self, upto: int) -> None:
        """Make every record with LSN <= upto durable, one record at a time."""
        while self.tail and self.tail[0].lsn <= upto:
            self.st.append(self.tail[0], self.phase)
            self.flushed_lsn = self.tail.pop(0).lsn

    def _record(self, lsn: int) -> Rec:
        if lsn > self.flushed_lsn:
            return self.tail[lsn - self.tail[0].lsn]
        return self.st.record(lsn)

    # ---------------------------------------------------------------- buffer pool
    def _write_back(self, page: int) -> None:
        f = self.pool[page]
        if not f.dirty:
            return
        if self.wal_rule:
            self.flush_log(f.page_lsn)          # WAL: the log reaches disk before the page
        self.st.write_page(page, f.page_lsn, f.data, self.phase)
        f.dirty = False
        self.dpt.pop(page, None)

    def _fetch(self, page: int) -> Frame:
        if page in self.pool:
            self.pool.move_to_end(page)
            return self.pool[page]
        while len(self.pool) >= self.pool_pages:
            victim = next(iter(self.pool))
            self._write_back(victim)            # STEAL: the victim may hold uncommitted data
            del self.pool[victim]
        lsn, data = self.st.pages[page]
        f = self.pool[page] = Frame(lsn, list(data))
        return f

    def flush_random_page(self, rng: random.Random) -> None:
        """A background writer: STEAL at any moment, committed or not."""
        dirty = sorted(p for p, f in self.pool.items() if f.dirty)
        if dirty:
            self._write_back(rng.choice(dirty))

    def _dirty(self, page: int, f: Frame, lsn: int) -> None:
        f.dirty = True
        self.dpt.setdefault(page, lsn)          # recLSN: the first LSN that dirtied the page

    def read(self, page: int, slot: int):
        return self._fetch(page).data[slot]

    def read_all(self) -> list:
        return [v for p in sorted(self.st.pages) for v in self._fetch(p).data]

    # ---------------------------------------------------------------- transactions
    def begin(self) -> int:
        t = self.st.next_txn
        self.st.next_txn += 1
        return t

    def update(self, txn: int, page: int, slot: int, op: str, value: int) -> int:
        f = self._fetch(page)
        before = f.data[slot]
        redo = (op, value)
        undo = ("set", before) if op == "set" else ("add", -value)
        t = self.att.get(txn)
        lsn = self._append(Rec("update", txn, t.last if t else None, page, slot, redo, undo))
        if t is None:
            self.att[txn] = Txn(lsn, lsn)
        else:
            t.last = lsn
        apply_action(f.data, slot, redo)
        f.page_lsn = lsn
        self._dirty(page, f, lsn)
        return lsn

    def commit(self, txn: int) -> None:
        """NO-FORCE: one log flush, zero page writes. Durable when this returns."""
        t = self.att.get(txn)
        if t is None:
            return
        lsn = self._append(Rec("commit", txn, t.last))
        t.last, t.status = lsn, "committed"
        self.flush_log(lsn)                     # the commit point
        self._append(Rec("end", txn, lsn))      # lazily flushed
        del self.att[txn]

    def abort(self, txn: int) -> None:
        t = self.att.get(txn)
        if t is None:
            return
        t.last = self._append(Rec("abort", txn, t.last))
        t.status = "aborting"
        self._undo([txn])

    def _undo(self, losers) -> None:
        """One backward pass over all losers, largest LSN first (ARIES' ToUndo set, a max-heap).
        update: apply rec.undo and log a CLR (redo = rec.undo, undo_next = rec.prev); clr: jump
        to its undo_next (never undo twice); reaching None logs END and drops the txn from ATT.
        With clrs=False (negative control) it undoes in place and logs nothing. README section
        13; graded by recovery_check sections 1-3 and the "undo without CLRs" controls."""
        heap = [(-self.att[t].last, t) for t in losers]
        heapq.heapify(heap)
        while heap:
            neg, txn = heapq.heappop(heap)
            rec = self._record(-neg)
            t = self.att[txn]
            if rec.kind == "update":
                f = self._fetch(rec.page)
                if self.clrs:
                    clr = self._append(Rec("clr", txn, t.last, rec.page, rec.slot,
                                           redo=rec.undo, undo_next=rec.prev))
                    t.last = clr
                    apply_action(f.data, rec.slot, rec.undo)
                    f.page_lsn = clr
                    self._dirty(rec.page, f, clr)
                else:                            # broken: undo in place, nothing logged
                    apply_action(f.data, rec.slot, rec.undo)
                    self._dirty(rec.page, f, self.next_lsn)
                self.stats["undone"] = self.stats.get("undone", 0) + 1
                nxt = rec.prev
            elif rec.kind == "clr":
                nxt = rec.undo_next              # skip everything this CLR already undid
            else:
                nxt = rec.prev
            if nxt is None:
                self._append(Rec("end", txn, t.last))
                del self.att[txn]
            else:
                heapq.heappush(heap, (-nxt, txn))

    # ---------------------------------------------------------------- fuzzy checkpoint
    def begin_checkpoint(self) -> None:
        if self.ckpt_begin is None:
            self.ckpt_begin = self._append(Rec("begin_ckpt"))

    def end_checkpoint(self) -> None:
        """Snapshot ATT and DPT (no page is flushed), make it durable, point the master
        record at it, then drop log records no recovery can need any more."""
        if self.ckpt_begin is None:
            return
        att = {t: (x.first, x.last, x.status) for t, x in self.att.items()}
        dpt = dict(self.dpt)
        lsn = self._append(Rec("end_ckpt", begin=self.ckpt_begin, att=att, dpt=dpt))
        self.flush_log(lsn)
        self.st.write_master(self.ckpt_begin, self.phase)
        self.st.checkpoints += 1
        keep = min([self.ckpt_begin] + list(dpt.values()) + [v[0] for v in att.values()])
        self.st.truncate(keep, self.phase)
        self.ckpt_begin = None

    # ---------------------------------------------------------------- recovery
    def recover(self) -> dict:
        """Restart after a crash: analysis (rebuild ATT and DPT from the last END_CKPT; log END
        for committed txns), redo (repeat history from min recLSN, skipping pages not in the DPT
        or with pageLSN >= lsn), undo (self._undo(losers)), then an end-of-recovery checkpoint.
        Honors the negative-control knobs (do_redo, do_undo, page_lsn_check, redo_from). Returns
        the stats dict. README section 13; graded by every line of recovery_check.py."""
        st = self.st
        s = self.stats = {"log_records": len(st.log), "log_end": st.end_lsn()}
        # 1. Analysis: from the last checkpoint, rebuild ATT and DPT.
        self.phase = "analysis"
        att, dpt = {}, {}
        start = st.base
        if st.master is not None:
            start = st.master
            for lsn in range(start, st.end_lsn() + 1):
                rec = st.record(lsn)
                if rec.kind == "end_ckpt" and rec.begin == st.master:
                    att = {t: Txn(*v) for t, v in rec.att.items()}
                    dpt = dict(rec.dpt)
                    break
        for lsn in range(start, st.end_lsn() + 1):
            rec = st.record(lsn)
            if rec.txn is not None:
                t = att.get(rec.txn)
                if t is None:
                    t = att[rec.txn] = Txn(lsn, lsn)
                t.last = max(t.last, lsn)
                if rec.kind == "commit":
                    t.status = "committed"
                elif rec.kind == "abort":
                    t.status = "aborting"
                elif rec.kind == "end":
                    del att[rec.txn]
            if rec.kind in ("update", "clr"):
                dpt.setdefault(rec.page, lsn)
        s["analysis_start"] = start
        self.att = att
        for txn in sorted(t for t, x in att.items() if x.status == "committed"):
            self._append(Rec("end", txn, att[txn].last))   # winner whose END was lost
            del self.att[txn]
        losers = sorted(self.att)
        s["losers"] = len(losers)
        # 2. Redo: repeat history from the oldest recLSN.
        self.phase = "redo"
        redo_lsn = min(dpt.values()) if dpt else st.end_lsn() + 1
        if self.redo_from == "checkpoint" and st.master is not None:
            redo_lsn = max(redo_lsn, st.master)
        s["redo_start"] = redo_lsn
        s["redone"] = s["skipped_dpt"] = s["skipped_page_lsn"] = s["redone_loser"] = 0
        if self.do_redo:
            for lsn in range(redo_lsn, st.end_lsn() + 1):
                rec = st.record(lsn)
                if rec.kind not in ("update", "clr"):
                    continue
                if rec.page not in dpt or lsn < dpt[rec.page]:
                    s["skipped_dpt"] += 1           # the page reached disk after this change
                    continue
                f = self._fetch(rec.page)
                if self.page_lsn_check and f.page_lsn >= lsn:
                    s["skipped_page_lsn"] += 1      # already on the page: idempotent redo
                    continue
                apply_action(f.data, rec.slot, rec.redo)
                f.page_lsn = lsn
                self._dirty(rec.page, f, lsn)
                s["redone"] += 1
                s["redone_loser"] += rec.txn in self.att
        # 3. Undo: roll back the losers, logging CLRs.
        self.phase = "undo"
        self.stats["undone"] = 0
        if self.do_undo:
            self._undo(losers)
        # A checkpoint makes the CLRs and ENDs durable and bounds the next recovery.
        self.phase = "end-of-recovery checkpoint"
        self.begin_checkpoint()
        self.end_checkpoint()
        self.phase = "normal operation"
        return s


# -------------------------------------------------------------------- crash testing
def _apply_writes(state: list, writes, slots: int) -> list:
    out = list(state)
    for slot, op, val in writes:
        apply_action(out, slot, (op, val))
    return out


def crash_test(seed: int, rounds: int = 3, steps: int = 60, n_pages: int = 8, slots: int = 3,
               pool_pages: int = 4, ops=("set", "add"), recovery_crash_p: float = 0.5,
               max_recovery_crashes: int = 4, flush_p: float = 0.05, ckpt_p: float = 0.05,
               crash_within: int = 80, **variant) -> dict:
    """Random concurrent transactions (strict 2PL on slots, at most 3 at a time), a power cut
    at a random durable action, then recovery, itself cut at random points (and recovered
    again). After each successful recovery the database must equal the reference: the writes
    of the acknowledged commits applied in commit order (plus, for a commit whose log flush
    was cut, possibly that transaction too, all or nothing). Then the next round continues
    on the recovered database."""
    rng = random.Random(seed)
    st = StableStorage(n_pages, slots)
    db = ARIES(st, pool_pages, **variant)
    committed = [0] * (n_pages * slots)
    out = {"crashes": 0, "recovery_crashes": 0, "wrong": 0, "sites": {}, "redone": 0,
           "skipped_page_lsn": 0, "undone": 0, "redone_loser": 0, "losers": 0, "commits": 0,
           "aborts": 0, "max_log": 0, "wal_violations": 0, "redo_span": 0, "log_span": 0,
           "analysis_span": 0}

    def site(e):
        key = str(e)
        out["sites"][key] = out["sites"].get(key, 0) + 1

    for _ in range(rounds):
        st.arm(rng.randrange(0, crash_within))
        active, writes, locks, inflight = [], {}, {}, None
        try:
            for _ in range(steps):
                r = rng.random()
                if r < 0.12 and len(active) < 3:
                    t = db.begin()
                    active.append(t)
                    writes[t] = []
                elif r < 0.62 and active:
                    t = rng.choice(active)
                    slot = rng.randrange(len(committed))
                    if locks.get(slot, t) != t:
                        continue                 # another transaction holds the lock
                    op, val = rng.choice(ops), rng.randrange(1, 100)
                    db.update(t, slot // slots, slot % slots, op, val)
                    locks[slot] = t
                    writes[t].append((slot, op, val))
                elif r < 0.72 and active:
                    t = inflight = rng.choice(active)
                    db.commit(t)                 # acknowledged once this returns
                    inflight = None
                    committed = _apply_writes(committed, writes.pop(t), slots)
                    active.remove(t)
                    locks = {s: x for s, x in locks.items() if x != t}
                    out["commits"] += 1
                elif r < 0.77 and active:
                    t = rng.choice(active)
                    db.abort(t)
                    writes.pop(t)
                    active.remove(t)
                    locks = {s: x for s, x in locks.items() if x != t}
                    out["aborts"] += 1
                elif r < 0.77 + flush_p:
                    db.flush_random_page(rng)
                elif r < 0.77 + flush_p + ckpt_p:
                    db.begin_checkpoint()
                elif r < 0.77 + flush_p + 2 * ckpt_p:
                    db.end_checkpoint()
                out["max_log"] = max(out["max_log"], len(st.log))
            site("power cut between actions")
        except Crash as e:
            site(e)
        st.disarm()
        out["crashes"] += 1
        out["checkpoints"] = st.checkpoints     # completed so far, before this recovery
        out["wal_violations"] += sum(lsn > st.end_lsn() for lsn, _ in st.pages.values())
        accept = [committed]
        if inflight is not None:
            accept.append(_apply_writes(committed, writes[inflight], slots))
        tries = 0
        while True:
            # Recovery may run with less memory than before the crash; a 1-frame pool writes
            # every redone page back during redo, which puts crash points inside that pass.
            db = ARIES(st, rng.choice((1, pool_pages)), **variant)
            if tries < max_recovery_crashes and rng.random() < recovery_crash_p:
                st.arm(rng.randrange(0, 12))
            try:
                s = db.recover()
                st.disarm()
                break
            except Crash as e:
                st.disarm()
                site(e)
                out["recovery_crashes"] += 1
                tries += 1
            except LookupError:                  # a broken variant needed a truncated record
                out["wrong"] += 1
                return out
        for k in ("redone", "skipped_page_lsn", "undone", "redone_loser", "losers"):
            out[k] += s[k]
        out["redo_span"] += s["log_end"] - s["redo_start"] + 1
        out["log_span"] += s["log_end"]
        out["analysis_span"] += s["log_end"] - s["analysis_start"] + 1
        got = db.read_all()
        if got not in accept:
            out["wrong"] += 1
            return out
        committed = got
    return out


# -------------------------------------------------------------------- a demo you can read
def scenario():
    """T1 commits, T2 is in flight at the crash, T3 aborted; a fuzzy checkpoint in between.
    Returns the storage at the moment of the power cut and the three transaction ids."""
    st = StableStorage(n_pages=3, slots=2)
    db = ARIES(st, pool_pages=2)
    t1, t2, t3 = db.begin(), db.begin(), db.begin()
    db.update(t1, 0, 0, "set", 10)
    db.update(t2, 1, 0, "add", 5)
    db.begin_checkpoint()
    db.update(t1, 2, 1, "set", 7)              # fetching p2 evicts p0: T1's uncommitted write
    db.end_checkpoint()
    db.commit(t1)                              # NO-FORCE: T1's pages stay in the pool
    db.update(t2, 0, 1, "add", 3)
    db.update(t3, 1, 1, "set", 99)
    db.abort(t3)                               # normal rollback writes a CLR
    db.update(t2, 2, 0, "add", 4)
    db.flush_log(db.next_lsn - 1)              # say a group commit flushed everything
    return st, (t1, t2, t3)


EXPECTED_AFTER_SCENARIO = [10, 0, 0, 0, 0, 7]   # T1's two writes only


def demo() -> None:
    st, (t1, t2, t3) = scenario()
    print("Pages p0..p2 with 2 slots each, a 2-frame buffer pool (so it must STEAL).\n")
    print("Durable log at the crash:")
    for r in st.log:
        print("   ", r)
    print("\nDisk pages at the crash (pageLSN, slots):", st.pages)
    print("T1 committed; T2 is in flight; T3 aborted. Power cut.\n")
    db = ARIES(st, pool_pages=2)
    s = db.recover()
    print(f"Analysis from LSN {s['analysis_start']}: {s['losers']} loser (T{t2}).")
    print(f"Redo from min recLSN = {s['redo_start']}: {s['redone']} redone "
          f"({s['redone_loser']} of them the loser's: repeating history), "
          f"{s['skipped_page_lsn']} skipped by pageLSN, {s['skipped_dpt']} by recLSN.")
    print(f"Undo: {s['undone']} change(s) of T{t2} rolled back with CLRs.")
    print("Records written by recovery (the log was then truncated to LSN "
          f"{st.base} by the end-of-recovery checkpoint):")
    for r in db.recovery_log:
        print("   ", r)
    print("\nDatabase after recovery:", db.read_all())
    print("Expected (T1 only):      ", EXPECTED_AFTER_SCENARIO)


if __name__ == "__main__":
    demo()
