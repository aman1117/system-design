"""
Single-leader replication: a log, followers that lag, failover that loses writes, and the
client-side fixes for replication-lag anomalies.

One leader orders all writes into a log (log sequence numbers, LSNs). Followers receive the
log over the network and apply it in order. This file simulates that with discrete events
(times in ms, no real sleeping):

  simulate()          Poisson writes on the leader; each follower receives entry i at
                      max(previous receive, commit + network delay) and applies it at
                      max(previous apply, receive) + apply cost (one apply thread, so lag
                      queues up when the write rate approaches the apply rate).
                      Ack time depends on the mode: async (leader commit), semi-sync (first
                      follower has received the entry, as in MySQL semi-sync), sync (all have).
  failover()          the leader crashes; a follower is promoted; counts ACKNOWLEDGED writes
                      the new leader never received (lost forever unless the old disk returns)
  read_your_writes()  write, then read from a random follower; stale-read rate, and the fix:
                      the client remembers its write LSN and only reads from a replica that
                      has applied it (else the leader)
  monotonic_reads()   two reads hit different followers; the second sees an older state; fix:
                      pin each user to one replica
  consistent_prefix() a question and its answer live in two partitions with independent lag;
                      an observer sees the answer first; fix: same partition (one log)
  statement vs row    statement-based replication re-executes NOW()/RAND() and diverges;
                      row-based (logical) replication ships the resulting values
  bootstrap_follower  new follower from a snapshot taken at LSN s plus the log after s

Run:
    python replication/leader_follower.py
"""
from __future__ import annotations

import bisect
import random


class Run:
    """Result of simulate(): commit, ack, receive and apply times per log entry."""

    def __init__(self, commit, ack, recv, apply):
        self.commit = commit        # commit[i]: leader commit time of LSN i+1
        self.ack = ack              # ack[i]: when the client got "OK"
        self.recv = recv            # recv[f][i]: follower f has entry i in its log
        self.apply = apply          # apply[f][i]: follower f has applied entry i (readable)

    def applied_lsn(self, f: int, t: float) -> int:
        """Highest LSN follower f has applied at time t (0 = nothing)."""
        return bisect.bisect_right(self.apply[f], t)

    def received_lsn(self, f: int, t: float) -> int:
        return bisect.bisect_right(self.recv[f], t)


def simulate(n_writes: int = 5000, rate_per_ms: float = 1.0, n_followers: int = 3,
             mode: str = "async", net_ms: float = 0.5, net_tail_ms: float = 1.0,
             apply_ms: float = 0.3, seed: int = 0, slow_follower: float = 1.0,
             stall=None, semisync_timeout_ms: float = float("inf"),
             stalled=None) -> Run:
    """net delay = net_ms + Exp(mean net_tail_ms). Follower 0's apply cost is multiplied by
    slow_follower (one weaker or busier replica is the common case in production).
    stall=(start, end): the leader-to-follower network is down in that window; entries that
    would arrive inside it arrive after it ends (only for followers in stalled, default all,
    e.g. the followers in a remote data center). semisync_timeout_ms: if no follower has the
    entry by then, the leader gives up waiting and acks anyway (MySQL's semi-sync falls back
    to async after rpl_semi_sync_master_timeout)."""
    rng = random.Random(seed)
    commit, t = [], 0.0
    for _ in range(n_writes):
        t += rng.expovariate(rate_per_ms)
        commit.append(t)
    recv = [[0.0] * n_writes for _ in range(n_followers)]
    apply = [[0.0] * n_writes for _ in range(n_followers)]
    for f in range(n_followers):
        cost = apply_ms * (slow_follower if f == 0 else 1.0)
        last_r = last_a = 0.0
        for i, c in enumerate(commit):
            arrive = c + net_ms + rng.expovariate(1.0 / net_tail_ms)
            hit = stall and (stalled is None or f in stalled)
            if hit and stall[0] <= arrive < stall[1]:
                arrive = stall[1] + net_ms + rng.expovariate(1.0 / net_tail_ms)
            last_r = max(last_r, arrive)
            last_a = max(last_a, last_r) + cost * rng.uniform(0.5, 1.5)
            recv[f][i], apply[f][i] = last_r, last_a
    ack = []
    for i, c in enumerate(commit):
        back = net_ms + rng.expovariate(1.0 / net_tail_ms)
        if mode == "async":
            ack.append(c)
        elif mode == "semisync":
            first = min(recv[f][i] for f in range(n_followers)) + back
            ack.append(min(first, c + semisync_timeout_ms))
        elif mode == "sync":
            ack.append(max(recv[f][i] for f in range(n_followers)) + back)
        else:
            raise ValueError(mode)
    return Run(commit, ack, recv, apply)


def failover(run: Run, crash_ms: float, promote: str = "most_up_to_date", seed: int = 0):
    """The leader dies at crash_ms. Promote a follower; every write acknowledged before the
    crash whose LSN the new leader has not received is lost. Returns (lost, acked)."""
    n_f = len(run.recv)
    have = [run.received_lsn(f, crash_ms) for f in range(n_f)]
    if promote == "most_up_to_date":
        new_leader_lsn = max(have)
    else:
        new_leader_lsn = have[random.Random(seed).randrange(n_f)]
    acked = [i + 1 for i, a in enumerate(run.ack) if a <= crash_ms]
    lost = sum(1 for lsn in acked if lsn > new_leader_lsn)
    return lost, len(acked)


def lag_samples(run: Run, f: int, every: int = 1) -> list:
    """Replication lag of follower f per entry: apply time - commit time (ms)."""
    return [run.apply[f][i] - run.commit[i] for i in range(0, len(run.commit), every)]


# ---------------------------------------------------------------- anomalies and fixes

def read_your_writes(run: Run, read_after_ms: float, seed: int = 0, lsn_token: bool = False):
    """For each write, the same user reads read_after_ms after the ack. Without a token the
    read goes to a random follower; with lsn_token it goes to a random follower that has
    applied the user's LSN, or to the leader if none has. Returns (stale rate, leader rate)."""
    rng = random.Random(seed)
    n_f = len(run.apply)
    stale = to_leader = 0
    for i, a in enumerate(run.ack):
        t, lsn = a + read_after_ms, i + 1
        if lsn_token:
            fresh = [f for f in range(n_f) if run.applied_lsn(f, t) >= lsn]
            if not fresh:
                to_leader += 1
                continue
            f = rng.choice(fresh)
        else:
            f = rng.randrange(n_f)
        stale += run.applied_lsn(f, t) < lsn
    n = len(run.ack)
    return stale / n, to_leader / n


def monotonic_reads(run: Run, gap_ms: float, n_reads: int = 5000, seed: int = 0,
                    sticky: bool = False):
    """A user reads twice, gap_ms apart, at random times. Violation: the second read shows an
    older LSN than the first (time went backwards). sticky = the user is pinned to the
    replica hash(user) % n."""
    rng = random.Random(seed)
    n_f, end = len(run.apply), run.commit[-1] - gap_ms
    bad = 0
    for user in range(n_reads):
        t = rng.uniform(run.commit[0], end)
        f1 = f2 = user % n_f
        if not sticky:
            f1, f2 = rng.randrange(n_f), rng.randrange(n_f)
        bad += run.applied_lsn(f2, t + gap_ms) < run.applied_lsn(f1, t)
    return bad / n_reads


def consistent_prefix(answer_after_ms: float, n_pairs: int = 5000, seed: int = 0,
                      same_partition: bool = False, mean_lag_ms: float = 5.0):
    """A question is written to partition A; answer_after_ms later its answer is written to
    partition B (or to A when same_partition). Each partition's follower applies with its own
    random lag (in log order). An observer reads both from followers at a random moment
    shortly after the answer. Violation: sees the answer but not the question."""
    rng = random.Random(seed)
    bad = 0
    for _ in range(n_pairs):
        q_t = 0.0
        a_t = answer_after_ms
        lag_a = rng.expovariate(1.0 / mean_lag_ms)
        q_visible = q_t + lag_a
        if same_partition:
            a_visible = max(a_t + rng.expovariate(1.0 / mean_lag_ms), q_visible)
        else:
            a_visible = a_t + rng.expovariate(1.0 / mean_lag_ms)
        t = a_t + rng.uniform(0.0, 4 * mean_lag_ms)
        bad += (t >= a_visible) and (t < q_visible)
    return bad / n_pairs


# ---------------------------------------------------------------- log formats

def leader_execute(statements, seed: int):
    """Run statements on the leader. Returns (state, row_log). Statements are
    ("set", key, value) | ("set_random", key) | ("set_now", key)."""
    rng = random.Random(seed)
    clock = 1_700_000_000_000 + seed
    state, row_log = {}, []
    for st in statements:
        clock += 1
        if st[0] == "set":
            v = st[2]
        elif st[0] == "set_random":
            v = rng.randrange(10 ** 6)
        else:
            v = clock
        state[st[1]] = v
        row_log.append((st[1], v))
    return state, row_log


def statement_replica(statements, seed: int) -> dict:
    """Statement-based follower: re-executes the SQL text with ITS OWN rand() and now()."""
    return leader_execute(statements, seed)[0]


def row_replica(row_log) -> dict:
    """Row-based follower: applies the resulting values; deterministic by construction."""
    state = {}
    for k, v in row_log:
        state[k] = v
    return state


def bootstrap_follower(row_log, snapshot_lsn: int) -> dict:
    """New follower: copy a consistent snapshot of the leader as of snapshot_lsn, then
    request the log from snapshot_lsn + 1 onwards (MySQL: binlog coordinates or GTID set;
    PostgreSQL: pg_basebackup + WAL from the backup's start LSN)."""
    snapshot = row_replica(row_log[:snapshot_lsn])
    for k, v in row_log[snapshot_lsn:]:
        snapshot[k] = v
    return snapshot


def _demo():
    print("Async replication, 3 followers, 1 write/ms, follower 0 applies 2.5x slower\n")
    run = simulate(n_writes=20000, mode="async", slow_follower=2.5, seed=1)
    for f in range(3):
        lags = sorted(lag_samples(run, f))
        print(f"  follower {f}: lag p50 {lags[len(lags) // 2]:6.2f} ms   "
              f"p99 {lags[int(len(lags) * 0.99)]:6.2f} ms   max {lags[-1]:6.2f} ms")
    print("\nFailover: the leader-follower link stalls at t = 9 s; at t = 10 s the leader is")
    print("declared dead and the most up-to-date follower promoted. Acked writes lost, by mode:")
    for mode, tmo in (("async", None), ("semisync", 10_000.0), ("semisync", 200.0),
                      ("sync", None)):
        r = simulate(n_writes=20000, mode=mode, slow_follower=2.5, seed=1,
                     stall=(9000.0, 10000.0), semisync_timeout_ms=tmo or float("inf"))
        lost, acked = failover(r, 10_000.0)
        lat = sorted(a - c for a, c in zip(r.ack, r.commit) if c < 9000.0)
        label = mode + (f" (timeout {tmo:,.0f} ms)" if tmo else "")
        print(f"  {label:>28}: lost {lost:>4} of {acked:,} acked   normal ack latency p50 "
              f"{lat[len(lat) // 2]:.2f} ms, p99 {lat[int(len(lat) * 0.99)]:.2f} ms")
    r = simulate(n_writes=20000, mode="semisync", slow_follower=2.5, seed=1,
                 stall=(9000.0, 10000.0), stalled={1, 2})
    lost = [failover(r, 10_000.0, promote="random", seed=s)[0] for s in range(6)]
    print(f"  semisync, only the remote followers 1 and 2 stall, promote a RANDOM follower:\n"
          f"    lost per failover over 6 tries: {lost} (most up-to-date: "
          f"{failover(r, 10_000.0)[0]})")
    print("\nRead-your-writes, read 5 ms after the ack:")
    stale, _ = read_your_writes(run, 5.0)
    stale_t, leader = read_your_writes(run, 5.0, lsn_token=True)
    print(f"  random follower: {stale:.1%} stale   LSN token: {stale_t:.1%} stale, "
          f"{leader:.1%} of reads sent to the leader")


if __name__ == "__main__":
    _demo()
