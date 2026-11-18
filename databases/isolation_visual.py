"""
Step-by-step terminal walkthrough: two transactions interleaving under each isolation level.

What it shows: for three classic races (lost update, write skew, double booking) it runs the
same interleaving on READ COMMITTED, InnoDB REPEATABLE READ, snapshot isolation, SSI and strict
2PL, printing every statement in a two-column timeline with its result, who waits for whom,
who gets aborted, the version chain of every row after each step (MVCC engines), the SSI
read-write anti-dependency edges, and the oracle's verdict (is there a serial order that
explains what happened?).

Key idea: the same application code and the same timing produce a correct result, a silently
wrong result, a wait, or an abort depending only on the isolation level.

Run:
    python databases/isolation_visual.py            (press Enter between scenarios)
    python databases/isolation_visual.py --no-pause
"""
from __future__ import annotations

import sys

from anomalies import ANOMALIES
from mvcc import MVCCStore
from scheduler import find_serial_order, run
from twopl import TwoPLStore

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv
COL = 34

SCENARIOS = [
    ("lost_update", ["READ COMMITTED", "MYSQL REPEATABLE READ", "SNAPSHOT", "2PL"]),
    ("write_skew", ["SNAPSHOT", "SERIALIZABLE", "2PL"]),
    ("phantom_skew", ["SNAPSHOT", "SERIALIZABLE"]),
]
NAMES = {"SNAPSHOT": "SNAPSHOT (= PostgreSQL REPEATABLE READ)",
         "SERIALIZABLE": "SERIALIZABLE (SSI, as in PostgreSQL)",
         "MYSQL REPEATABLE READ": "InnoDB REPEATABLE READ",
         "2PL": "strict 2PL (lock-based SERIALIZABLE)"}


def pause():
    if PAUSE:
        input("  [Enter] ")


def fmt_op(op, result, kind):
    if kind == "commit":
        return "COMMIT"
    if kind == "aborted":
        short = ("SSI rw-dependency pivot" if "read/write" in result or "SSI" in result
                 else "concurrent update" if "concurrent update" in result else result)
        return f"ABORT: {short}"
    name = {"read": "read", "write": "write", "scan": "scan", "increment": "increment",
            "read_for_update": "SELECT FOR UPDATE"}[op[0]]
    args = " ".join(str(a) for a in op[1:])
    text = f"{name} {args}"
    if op[0] == "increment":
        text = f"UPDATE {op[1]} = {op[1]} + {op[2]}"
    if kind == "blocked":
        return f"{text}  ... WAITS for {','.join(result)}"
    if op[0] in ("read", "scan", "increment", "read_for_update"):
        shown = "{}" if result == () else result
        text += f" -> {shown}"
    return text


def chains(store, keys):
    if not isinstance(store, MVCCStore):
        locks = {k: dict(v) for k, v in store.locks.held.items() if k in keys}
        return "locks " + (", ".join(f"{k}:{v}" for k, v in sorted(locks.items())) or "none")
    parts = []
    for k in keys:
        if k in store.versions:
            vs = " ".join(_short(v) for v in store.versions[k])
            parts.append(f"{k}=[{vs}]")
    return "  ".join(parts)


def _short(v):
    who = v.creator or "init"
    return f"{v.value}·{who}" + ("*" if v.commit_ts is None else "")


def show(anomaly, level):
    initial = anomaly["initial"]
    store = TwoPLStore(dict(initial)) if level == "2PL" else MVCCStore(dict(initial), level)
    keys = sorted(set(initial) | {"r1:0900", "r1:0930"}) if "room1" in initial else sorted(initial)
    keys = [k for k in keys if k != "r1:1400"]
    print(f"\n── {anomaly['title']} under {NAMES.get(level, level)} " + "─" * 10)
    print(f"   {anomaly['story']}")
    print(f"   {'step':4s} {'T1':{COL}s} {'T2':{COL}s} state after the step")
    step = [0]

    def on_step(e):
        step[0] += 1
        text = fmt_op(e["op"], e["result"], e["kind"])
        left, right = (text, "") if e["txn"] == "T1" else ("", text)
        print(f"   {step[0]:4d} {left[:COL]:{COL}s} {right[:COL]:{COL}s} {chains(store, keys)}")

    out = run(store, anomaly["programs"], anomaly["schedule"], on_step=on_step)
    order = find_serial_order(anomaly["programs"], initial, out)
    print(f"   final committed state: {out.final}")
    if isinstance(store, MVCCStore) and level == "SERIALIZABLE":
        edges = sorted((r, w) for w, t in store.txns.items() for r in t.in_rw)
        print("   SSI rw-antidependency edges (reader -> writer whose write it did not see): "
              + ", ".join(f"{a} -> {b}" for a, b in edges))
    if order is None:
        print("   VERDICT: ANOMALY. No serial order of the committed transactions gives these "
              "reads and this final state.")
    else:
        print(f"   VERDICT: serializable, equivalent to running {' then '.join(order)}"
              + (f" (aborted: {', '.join(out.aborted)}; the application retries)"
                 if out.aborted else ""))


def main():
    print("Two transactions, one interleaving, five engines. '*' marks an uncommitted version;")
    print("'value·T1' is a version written by T1. Versions are never overwritten in place;")
    print("each engine decides which one a reader sees, and whether a writer must wait or abort.")
    by_key = {a["key"]: a for a in ANOMALIES}
    for key, levels in SCENARIOS:
        for level in levels:
            show(by_key[key], level)
            pause()
    print("\nTakeaways: READ COMMITTED and InnoDB REPEATABLE READ lose the update; snapshot")
    print("isolation aborts the second writer but lets write skew and double booking through;")
    print("SSI aborts the pivot; 2PL serializes by waiting (and breaks deadlocks by aborting).")


if __name__ == "__main__":
    main()
