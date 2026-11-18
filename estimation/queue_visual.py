"""
A queue, event by event: watch customers arrive, wait and get served, see where the waiting
comes from, and check Little's law on the spot. Then the hockey stick and pooling in numbers.

What it shows:
  1. an M/M/1 queue at 80% utilization, one event per step: who is in service, who waits, the
     number in system n(t), and the running area under n(t);
  2. the same customers as a Gantt chart: '.' = waiting, '#' = being served;
  3. Little's law as accounting: area under n(t) == sum of time-in-system, so L = lambda * W;
  4. the hockey stick: mean time in system / service time as utilization rises (formula + sim);
  5. pooling: the same 80% load on 4 separate queues vs one queue in front of 4 servers.

Run:
    python estimation/queue_visual.py              (press Enter between steps)
    python estimation/queue_visual.py --no-pause
"""
from __future__ import annotations

import sys

import queue_sim as qs

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv


def pause() -> None:
    if PAUSE:
        input("  [Enter] ")


def bar(n: int, char: str = "#") -> str:
    return char * n if n else "-"


def walkthrough(n_customers: int = 12, seed: int = 4):
    arrivals, services = qs.generate(qs.exponential(1.25), qs.exponential(1.0), n_customers, seed)
    r = qs.event_sim(arrivals, services, 1, "fifo", record=True)
    print("1. An M/M/1 queue at rho = 0.8 (mean service 1.0 time unit, mean gap 1.25)")
    print("   Each line is one event. The server works on one customer; the rest wait in FIFO order.\n")
    print("   step   time   event            in service   waiting            n(t)   area under n(t)")
    for step, (t, kind, i, waiting, serving, in_sys, area) in enumerate(r["trace"], 1):
        who = f"#{i + 1} {'arrives' if kind == 'arrive' else 'departs'}"
        srv = " ".join(f"#{k + 1}" for k in serving) or "(idle)"
        wq = " ".join(f"#{k + 1}" for k in waiting) or "-"
        print(f"   {step:4d}  {t:6.2f}   {who:<15}  {srv:<11}  {wq:<17}  {bar(in_sys):<6} "
              f"{area:8.2f}")
        if step in (3, 8, 14):
            pause()
    return arrivals, services, r


def gantt(arrivals, services, r, scale: float = 4.0) -> None:
    print("\n2. The same customers on a time line ('.' waiting, '#' in service, 1 char = 0.25)")
    for i, a in enumerate(arrivals):
        s, e = r["start"][i], r["end"][i]
        line = " " * int(round(a * scale)) + "." * (int(round(s * scale)) - int(round(a * scale)))
        line += "#" * max(1, int(round(e * scale)) - int(round(s * scale)))
        print(f"   #{i + 1:<3} |{line:<60}| wait {s - a:5.2f}  service {services[i]:4.2f}")
    print("   Waiting happens when someone arrives during a long service: variability, not")
    print("   average load, makes the queue.")


def little(arrivals, r) -> None:
    n, T = len(arrivals), r["T"]
    soj = [e - a for e, a in zip(r["end"], arrivals)]
    print("\n3. Little's law, checked on this run")
    print(f"   area under n(t) from 0 to {T:.2f}           = {r['area_L']:.4f}")
    print(f"   sum of every customer's time in system      = {sum(soj):.4f}   (same thing,"
          " counted per customer)")
    print(f"   L = area / T = {r['area_L'] / T:.3f};  lambda = n / T = {n / T:.3f};  "
          f"W = {sum(soj) / n:.3f};  lambda * W = {n / T * sum(soj) / n:.3f}")
    print("   It holds for any arrival process, any service distribution, any queue discipline.")


def hockey_stick() -> None:
    print("\n4. The hockey stick: time in system / service time = 1 / (1 - rho) for M/M/1")
    print("   rho    formula   simulated (40k customers)")
    for rho in (0.1, 0.3, 0.5, 0.7, 0.8, 0.9, 0.95):
        sim = qs.fcfs_sim(qs.exponential(1 / rho), qs.exponential(1.0), 1, 40_000, 9)
        w = qs.mm1(rho, 1.0)["W"]
        print(f"   {rho:.2f}  {w:7.1f}x  {sim['sojourn']['mean']:7.1f}x  {bar(int(round(w * 2)))}")
    print("   From 50% to 90% busy, latency goes 2x -> 10x the service time.")


def pooling() -> None:
    print("\n5. Pooling: 4 servers at 80% busy")
    sep = qs.mm1(0.8, 1.0)["Wq"]
    pooled = qs.mmc_wq(3.2, 1.0, 4)
    print(f"   4 separate queues (each M/M/1):   mean wait {sep:.2f} x service time")
    print(f"   1 shared queue (M/M/4):           mean wait {pooled:.2f} x service time "
          f"(P(wait) = Erlang C = {qs.erlang_c(4, 3.2):.2f})")
    print(f"   Same hardware, same load, {sep / pooled:.1f}x less waiting: no server idles while "
          "another has a line.")


def main() -> None:
    arrivals, services, r = walkthrough()
    pause()
    gantt(arrivals, services, r)
    pause()
    little(arrivals, r)
    pause()
    hockey_stick()
    pause()
    pooling()


if __name__ == "__main__":
    main()
