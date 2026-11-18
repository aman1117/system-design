"""
A step-by-step terminal walkthrough of event-time windowing, then of checkpoint barriers.

Part 1 feeds 16 hand-picked click events, one at a time and in ARRIVAL order, into the real
WindowOperator from stream.py (tumbling 10 s windows, watermark = max event time - 3 s,
allowed lateness 5 s). After each event you see where it lands on the event-time axis, where
the watermark is, which windows are open / fired / purged, and what the operator emitted:
on-time results, late refinements, and a side-output drop.

Part 2 runs the real checkpoint.py pipeline on a tiny log (2 partitions -> 1 counting operator
-> transactional sink) and prints the barrier protocol as it happens: injection, alignment,
snapshot, pre-commit, commit, then a crash, a restore and the replay.

Run:
    python stream_processing/watermark_visual.py              (press Enter between steps)
    python stream_processing/watermark_visual.py --no-pause
"""
from __future__ import annotations

import sys

from checkpoint import Job
from stream import Event, TumblingWindows, WindowOperator

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv
SCALE = 2                       # characters per second of event time
AXIS_S = 40

# (event time s, arrival s, note)
SCRIPT = [
    (1.0, 1.3, "in order"),
    (2.5, 2.9, "in order"),
    (5.2, 5.6, "in order"),
    (4.0, 6.5, "out of order, but the watermark is far behind: fine"),
    (7.9, 8.4, ""),
    (11.0, 11.4, "first event of [10,20); watermark moves to 8.0 s"),
    (9.5, 12.1, "out of order, belongs to [0,10), which has not fired yet"),
    (13.8, 14.0, "watermark passes 10 s: [0,10) fires ON TIME"),
    (8.7, 15.0, "LATE for [0,10) but within allowed lateness: a late refinement"),
    (16.2, 16.5, "watermark 13.2 s"),
    (21.5, 21.9, "watermark 18.5 s >= 10 + 5: [0,10) state is purged"),
    (19.0, 22.3, "out of order, [10,20) still open: on time"),
    (24.0, 24.2, "watermark 21.0 s: [10,20) fires"),
    (6.0, 25.0, "a straggler for [0,10): its state is gone, so: side output"),
    (17.0, 26.0, "late for [10,20), within lateness (21.0 < 25): refinement"),
    (33.0, 33.4, "watermark 30.0 s: [20,30) fires, [10,20) purged"),
]


def pause():
    if PAUSE:
        input("  [Enter] ")


def col(t_ms: float) -> int:
    return max(0, min(AXIS_S * SCALE, int(t_ms / 1000 * SCALE)))


def draw(op: WindowOperator, seen, dropped, current) -> None:
    width = AXIS_S * SCALE + 1
    axis = ["·"] * width
    for s in range(0, AXIS_S + 1, 10):
        axis[s * SCALE] = "|"
    marks = [" "] * width
    for e in seen:
        marks[col(e.event_time)] = "•"
    for e in dropped:
        marks[col(e.event_time)] = "x"
    if current is not None:
        marks[col(current.event_time)] = "x" if current in dropped else "◉"
    labels = "".join(f"{s:<{10 * SCALE}d}" for s in range(0, AXIS_S, 10))
    print(f"    event time (s)  {labels}{AXIS_S}")
    print(f"                    {''.join(axis)}")
    print(f"    events          {''.join(marks)}")
    if op.wm > 0:
        w = col(op.wm)
        print(f"    watermark       {'━' * w}▶ W = {op.wm / 1000:.1f} s")
    elif op.wm > float("-inf"):
        print(f"    watermark       ▶ W = {op.wm / 1000:.1f} s (left of the axis)")
    else:
        print("    watermark       (none yet)")
    cells = []
    for start in range(0, AXIS_S * 1000, 10000):
        win = (start, start + 10000)
        acc = op.state["clicks"].get(win)
        if acc is None:
            status = "purged" if op.wm >= win[1] + op.lateness else "empty"
            if status == "empty" and any(e.window == win for e in op.emits):
                status = "purged"
            cells.append(f"[{start // 1000},{win[1] // 1000}) {status}")
        else:
            fired = ("clicks", win) in op.fired
            cells.append(f"[{start // 1000},{win[1] // 1000}) n={acc[0]} "
                         f"{'FIRED' if fired else 'open'}")
    print(f"    windows         {' | '.join(cells)}")


def part1() -> None:
    print("PART 1. Event time, watermarks, allowed lateness and the side output")
    print("  tumbling 10 s windows, watermark W = max(event time) - 3 s, allowed lateness 5 s")
    print("  a window [s,e) fires when W >= e; its state is purged when W >= e + 5 s\n")
    op = WindowOperator(TumblingWindows(10000), max_delay_ms=3000, allowed_lateness_ms=5000)
    seen, dropped = [], []
    for i, (et, arr, note) in enumerate(SCRIPT):
        ev = Event(i, "clicks", 1, int(et * 1000), int(arr * 1000))
        n_emits, n_side = len(op.emits), len(op.side_output)
        op.process(ev)
        if len(op.side_output) > n_side:
            dropped.append(ev)
        else:
            seen.append(ev)
        skew = (ev.arrival - ev.event_time) / 1000
        print(f"  step {i + 1:2d}: arrives at {arr:4.1f} s, happened at {et:4.1f} s "
              f"(delay {skew:.1f} s)  {note}")
        draw(op, seen, dropped, ev)
        for e in op.emits[n_emits:]:
            print(f"    EMIT {e.kind:8s} [{e.window[0] // 1000},{e.window[1] // 1000}) "
                  f"count = {e.count}")
        if len(op.side_output) > n_side:
            print(f"    SIDE OUTPUT      event at {et:.1f} s: every window it belongs to is gone")
        print()
        pause()
    op.finish(SCRIPT[-1][1] * 1000)
    print("  end of input: the watermark jumps to +infinity and the last window fires")
    for e in op.emits:
        if e.at >= SCRIPT[-1][1] * 1000 and e.window[0] >= 30000:
            print(f"    EMIT {e.kind:8s} [{e.window[0] // 1000},{e.window[1] // 1000}) "
                  f"count = {e.count}")
    print("\n  The changelog, as a sink sees it (accumulating mode):")
    for e in op.emits:
        print(f"    t={e.at / 1000:5.1f} s  {e.kind:8s} [{e.window[0] // 1000:2d},"
              f"{e.window[1] // 1000:2d}) = {e.count}")
    print(f"  side output: {[e.event_time / 1000 for e in op.side_output]} s")
    pause()


def part2() -> None:
    print("\nPART 2. Checkpoint barriers: align, snapshot, commit, crash, restore, replay")
    print("  log: 2 partitions x 6 records -> 1 counting operator -> transactional sink;")
    print("  a checkpoint every 4 records; the job crashes at scheduler step 30\n")
    log = [[("a", 1), ("b", 1), ("a", 1), ("a", 1), ("b", 1), ("a", 1)],
           [("b", 1), ("b", 1), ("a", 1), ("b", 1), ("a", 1), ("b", 1)]]

    def show(line: str) -> None:
        print("   ", line)
        if "COMPLETE" in line or "CRASH" in line or "restore" in line:
            pause()

    result = Job(log, n_ops=1, interval=4, seed=5, crash_at=[30], capacity=2,
                 trace=show).run()
    rows = sorted((k, c) for k, c, _ in result.committed)
    print(f"\n  committed rows: {rows}")
    print(f"  each key counted 1..n exactly once: a=1..{sum(r[0] == 'a' for r in rows)}, "
          f"b=1..{sum(r[0] == 'b' for r in rows)}; {result.replayed} log records were read "
          f"twice, yet no row is duplicated")


def main() -> None:
    part1()
    part2()


if __name__ == "__main__":
    main()
