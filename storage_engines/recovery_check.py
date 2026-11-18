"""
Correctness checks for aries.py: ARIES-style recovery of a STEAL / NO-FORCE page store,
crashed at hundreds of random durable actions (log flushes, page write-backs, the master
record, log truncation), including crashes in the middle of recovery itself. After every
successful recovery the database must equal the reference: the writes of the acknowledged
commits, applied in commit order. Negative controls remove one ingredient at a time (undo,
redo, the pageLSN test, CLRs, the WAL rule, redo from min recLSN) and must FAIL.

  1. the textbook scenario: winner kept, loser and aborted transaction gone, exact counts
  2. random crashes: recovered == reference; WAL invariant; crashes inside recovery
  3. recovery is idempotent; repeating history; checkpoints bound redo and the log
  4. negative controls

Run:
    python storage_engines/recovery_check.py
"""
from __future__ import annotations

import copy
import random
import time

from aries import ARIES, EXPECTED_AFTER_SCENARIO, StableStorage, crash_test, scenario

RESULTS = []
SEEDS = 500


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def run_many(n=SEEDS, **kw) -> dict:
    tot = {"wrong_trials": 0, "sites": {}}
    for seed in range(n):
        o = crash_test(seed, **kw)
        tot["wrong_trials"] += o["wrong"] > 0
        for k, v in o.items():
            if k == "sites":
                for s, c in v.items():
                    tot["sites"][s] = tot["sites"].get(s, 0) + c
            elif k == "max_log":
                tot[k] = max(tot.get(k, 0), v)
            elif k != "wrong":
                tot[k] = tot.get(k, 0) + v
    return tot


def check_scenario():
    print("\n1. The textbook scenario (T1 commits, T2 in flight, T3 aborted, fuzzy checkpoint)")
    st, _ = scenario()
    db = ARIES(st, pool_pages=2)
    s = db.recover()
    got = db.read_all()
    report("recovered == T1's writes only", got == EXPECTED_AFTER_SCENARIO,
           f"{got}; analysis from LSN {s['analysis_start']}, {s['losers']} loser")
    report("redo from min recLSN, skips what pageLSN says is on disk; undo writes CLRs",
           (s["redo_start"], s["redone"], s["skipped_page_lsn"], s["undone"]) == (2, 3, 3, 3)
           and [r.kind for r in db.recovery_log[:4]] == ["clr", "clr", "clr", "end"],
           f"redo from LSN {s['redo_start']}: {s['redone']} redone, {s['skipped_page_lsn']} "
           f"skipped by pageLSN; {s['undone']} undone with CLRs")


def check_random_crashes():
    print(f"\n2. Random power cuts ({SEEDS} seeds x 3 rounds; recovery itself cut at random)")
    t = run_many()
    in_recovery = {k: v for k, v in t["sites"].items() if "normal operation" not in k
                   and "between" not in k}
    phases = {}
    for k, v in in_recovery.items():
        ph = k.split(" during ")[1].replace("end-of-recovery ", "")
        phases[ph] = phases.get(ph, 0) + v
    report("ARIES: recovered == committed writes after every crash",
           t["wrong_trials"] == 0 and t["crashes"] >= 1000,
           f"{t['crashes']:,} crashes, {t['commits']:,} commits, {t['aborts']:,} aborts, "
           f"{t['losers']:,} losers rolled back; {t['wrong_trials']} of {SEEDS} trials wrong")
    report("crashes during recovery are recovered from too (CLRs, idempotent redo)",
           t["recovery_crashes"] >= 300 and t["wrong_trials"] == 0,
           f"{t['recovery_crashes']} crashes inside recovery: "
           + ", ".join(f"{v} in {k}" for k, v in sorted(phases.items(), key=lambda x: -x[1]))
           + f"; {t['wrong_trials']} of {SEEDS} trials wrong")
    report("WAL rule: no page on disk ever has a pageLSN beyond the durable log",
           t["wal_violations"] == 0, f"{t['wal_violations']} violations at {t['crashes']:,} crashes")
    return t


def check_properties(t):
    print("\n3. Idempotence, repeating history, bounded recovery")
    same, redone_again = 0, 0
    for seed in range(100):
        rng = random.Random(seed)
        st = StableStorage(6, 3)
        db = ARIES(st, 3)
        ts = [db.begin() for _ in range(3)]
        for i in range(40):
            db.update(rng.choice(ts), rng.randrange(6), rng.randrange(3),
                      rng.choice(("set", "add")), rng.randrange(1, 100))
            if rng.random() < 0.2:
                db.flush_random_page(rng)
        db.commit(ts[0])                       # T1 wins, the other two are losers
        once = copy.deepcopy(st)
        db = ARIES(once, 2)
        db.recover()
        want = db.read_all()
        for i in range(3):                     # recover, crash at once (nothing forced), ...
            db = ARIES(st, 2)
            s = db.recover()
            redone_again += s["redone"] if i else 0
        same += db.read_all() == want
    report("recover, crash, recover, crash, recover == recover once",
           same == 100 and redone_again > 0,
           f"{same}/100 histories identical; the 2nd and 3rd recoveries redid {redone_again} "
           f"records (NO-FORCE: pages recovery dirtied but never wrote back are redone)")
    report("redo repeats history: it reapplies losers' changes too, then undo removes them",
           t["redone_loser"] > 0 and t["undone"] > 0,
           f"{t['redone_loser']:,} loser updates redone, {t['undone']:,} changes undone, "
           f"{t['skipped_page_lsn']:,} redo records skipped by pageLSN")
    written = t["log_span"] / t["crashes"]
    span = t["redo_span"] / t["crashes"]
    report("fuzzy checkpoints bound recovery: redo starts at min recLSN, log truncated",
           span < written and t["max_log"] < 120,
           f"redo scanned {span:.0f} of the {written:.0f} LSNs written so far, on average; the durable log never "
           f"held more than {t['max_log']} records")
    phys = run_many(200, ops=("set",), page_lsn_check=False)
    report("physical before/after images: even redo WITHOUT the pageLSN test is correct",
           phys["wrong_trials"] == 0, f"{phys['crashes']} crashes, set-only workload, "
                                      f"{phys['wrong_trials']} of 200 trials wrong")


def check_negative():
    print("\n4. Negative controls: remove one ingredient, the same test must fail")
    cases = [
        ("redo-only recovery (no undo) under STEAL", dict(undo=False)),
        ("undo-only recovery (no redo) under NO-FORCE", dict(redo=False)),
        ("redo ignores pageLSN with 'add' updates (non-idempotent)", dict(page_lsn_check=False)),
        ("undo without CLRs", dict(clrs=False)),
        ("undo without CLRs, no crash during recovery", dict(clrs=False, recovery_crash_p=0.0)),
        ("pages written before their log records (no WAL rule)", dict(wal_rule=False)),
        ("redo starts at the checkpoint instead of min recLSN", dict(redo_from="checkpoint")),
    ]
    for name, kw in cases:
        t = run_many(200, **kw)
        extra = f", {t['wal_violations']} WAL violations" if "wal_rule" in kw else ""
        report(f"negative control: {name}", t["wrong_trials"] > 0,
               f"{t['wrong_trials']} of 200 trials end wrong{extra}")


def main():
    t0 = time.time()
    check_scenario()
    t = check_random_crashes()
    check_properties(t)
    check_negative()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Recovery (ARIES) check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
