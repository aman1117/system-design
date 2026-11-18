"""
Connection pooling: why 5,000 application threads must not each hold a database connection,
and how big the pool should be. A discrete-event simulation, no real database.

What it builds:
  * `simulate_pool(arrival_rate, mean_tx_ms, pool_size)`: transactions arrive as a Poisson
    process, each needs a connection for an exponentially distributed time (the transaction),
    and waits FIFO when all `pool_size` connections are busy. It measures the mean number of
    busy connections, the wait for a connection (mean and p99) and the utilization.
  * `erlang_c(c, offered_load)`: the closed-form probability of waiting in an M/M/c queue, to
    check the simulation.
  * `session_vs_transaction(...)`: session pooling (each client owns a server connection while
    it is connected, PgBouncer's pool_mode=session or no pooler at all) vs transaction pooling
    (a server connection is lent only for one transaction, pool_mode=transaction).

Key idea: Little's law. The number of connections *actually busy* is arrival rate x transaction
time (2,000 tx/s x 5 ms = 10), regardless of how many clients exist. A pool slightly larger than
that absorbs bursts; a pool 100x larger just costs memory, context switches and lock
contention on the database server.

Run:
    python databases/pooling.py
"""
from __future__ import annotations

import heapq
import math
import random


def percentile(values, p):
    if not values:
        return 0.0
    s = sorted(values)
    k = min(len(s) - 1, max(0, math.ceil(p / 100 * len(s)) - 1))
    return s[k]


def simulate_pool(arrival_rate, mean_tx_ms, pool_size, n_tx=40_000, seed=0):
    """M/M/c queue of transactions waiting for one of `pool_size` connections.
    arrival_rate in transactions/s, mean_tx_ms = mean time a transaction holds a connection."""
    rng = random.Random(seed)
    mean_tx = mean_tx_ms / 1000.0
    free_at = [0.0] * pool_size
    heapq.heapify(free_at)
    t = 0.0
    waits, busy_time = [], 0.0
    for _ in range(n_tx):
        t += rng.expovariate(arrival_rate)
        earliest = heapq.heappop(free_at)
        start = max(t, earliest)
        service = rng.expovariate(1.0 / mean_tx)
        waits.append(start - t)
        busy_time += service
        heapq.heappush(free_at, start + service)
    horizon = t
    return {
        "mean_busy": busy_time / horizon,
        "mean_wait_ms": 1000.0 * sum(waits) / len(waits),
        "p99_wait_ms": 1000.0 * percentile(waits, 99),
        "p_wait": sum(1 for w in waits if w > 0) / len(waits),
        "utilization": busy_time / (horizon * pool_size),
    }


def erlang_c(c, a):
    """Probability that an arrival waits in M/M/c with offered load a = lambda/mu (< c)."""
    term, total = 1.0, 1.0
    for k in range(1, c):
        term *= a / k
        total += term
    last = term * a / c
    pc = last * c / (c - a)
    return pc / (total + pc)


def session_vs_transaction(app_servers=50, threads_per_server=100, tx_per_s=2000, tx_ms=5.0,
                           p_wait_target=0.01):
    """Server connections needed by session pooling vs transaction pooling."""
    clients = app_servers * threads_per_server
    load = tx_per_s * tx_ms / 1000.0
    c = int(math.floor(load)) + 1
    while erlang_c(c, load) > p_wait_target:
        c += 1
    return {"clients": clients, "busy": load, "session": clients, "transaction": c}


def main():
    rate, tx_ms = 2000, 5.0
    print(f"{rate} transactions/s, each holding a connection for {tx_ms} ms on average "
          f"(Little's law: {rate * tx_ms / 1000:.0f} busy)")
    print(f"{'pool':>5s} {'mean busy':>10s} {'util':>6s} {'P(wait) sim':>12s} "
          f"{'Erlang C':>9s} {'mean wait ms':>13s} {'p99 wait ms':>12s}")
    for c in (11, 12, 14, 16, 20, 30, 50):
        m = simulate_pool(rate, tx_ms, c)
        print(f"{c:5d} {m['mean_busy']:10.2f} {m['utilization']:6.1%} {m['p_wait']:12.3f} "
              f"{erlang_c(c, rate * tx_ms / 1000):9.3f} {m['mean_wait_ms']:13.3f} "
              f"{m['p99_wait_ms']:12.2f}")
    s = session_vs_transaction()
    print(f"\n{s['clients']:,} application threads (50 servers x 100): session pooling needs "
          f"{s['session']:,} server connections; transaction pooling needs {s['transaction']} "
          f"(P(wait) < 1%) for {s['busy']:.0f} busy on average.")


if __name__ == "__main__":
    main()
