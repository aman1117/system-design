"""
Real-time delivery at scale: WebSocket connection servers + a pub/sub layer, the architecture of
most chat, presence, notification and collaborative-editing back ends.

  ConnServerSpec / servers_needed   capacity model: how many connection servers for C
                                    concurrent users, bound by memory per connection, outbound
                                    messages per second, file descriptors, or handshake rate
  Cluster                           users hold a persistent connection to one connection server;
                                    a server subscribes to a channel's topic only while at least
                                    one local member is online; publish() sends one copy per
                                    subscribed server, which writes to each local member socket
  reconnect_storm                   a connection server dies and its clients reconnect: no
                                    backoff vs exponential backoff with full jitter, against a
                                    cluster that can only complete so many TLS handshakes per
                                    second

Key idea: a stateful connection tier scales on memory and fan-out, not on request rate.
Fan-out cost is (servers subscribed) + (sockets written), so routing a message only to servers
that host members, instead of broadcasting to every server, is what keeps the pub/sub tier
from growing quadratically with the fleet.

Run:
    python networking/ws_fanout.py
"""
from __future__ import annotations

import math
import random
from collections import defaultdict
from typing import Dict, List, NamedTuple, Set, Tuple


class ConnServerSpec(NamedTuple):
    """One connection-server box. Every number is an assumption to replace with a
    measurement from your own load test; the defaults are round, plausible values."""
    ram_gb: float = 64.0
    usable_frac: float = 0.5          # the rest: OS, runtime, buffers for bursts
    per_conn_kb: float = 32.0         # kernel socket + TLS state + app session/subscriptions
    max_fds: int = 1_000_000          # per-process file-descriptor limit (raised from 1,024)
    msgs_per_sec: float = 200_000.0   # outbound frames/s the box can encrypt and write
    handshakes_per_sec: float = 5_000.0  # new TLS + WebSocket upgrades/s


def servers_needed(concurrent: float, msgs_out_per_user_s: float,
                   spec: ConnServerSpec = ConnServerSpec(), target_util: float = 0.7,
                   spare: int = 2) -> Dict[str, float]:
    """Boxes needed by each constraint at target utilization, the binding one, plus `spare`
    boxes (N+2) so one failure plus one deploy still fit."""
    conns_by_mem = spec.ram_gb * 1024 * 1024 * spec.usable_frac / spec.per_conn_kb
    per_box = min(conns_by_mem, spec.max_fds) * target_util
    by_conns = concurrent / per_box
    by_msgs = concurrent * msgs_out_per_user_s / (spec.msgs_per_sec * target_util)
    need = {"memory/fds": math.ceil(by_conns), "fan-out cpu": math.ceil(by_msgs)}
    binding = max(need, key=lambda k: need[k])
    return {"conns_per_box": per_box, "by_conns": by_conns, "by_msgs": by_msgs,
            "binding": binding, "servers": need[binding] + spare}


class Cluster:
    """Connection servers + topic-based pub/sub, with brute-force-checkable delivery."""

    def __init__(self, n_servers: int, seed: int = 0):
        self.n = n_servers
        self.rng = random.Random(seed)
        self.server_of: Dict[str, int] = {}
        self.members: Dict[str, Set[str]] = defaultdict(set)
        self.channels_of: Dict[str, Set[str]] = defaultdict(set)
        self.local: Dict[Tuple[int, str], Set[str]] = defaultdict(set)
        self.subscribers: Dict[str, Set[int]] = defaultdict(set)
        self.broker_msgs = 0
        self.socket_writes = 0

    def join(self, user: str, channel: str) -> None:
        self.members[channel].add(user)
        self.channels_of[user].add(channel)
        if user in self.server_of:
            self._attach(user, channel, self.server_of[user])

    def _attach(self, user: str, channel: str, s: int) -> None:
        self.local[(s, channel)].add(user)
        self.subscribers[channel].add(s)

    def connect(self, user: str, server: int = -1) -> int:
        s = server if server >= 0 else self.rng.randrange(self.n)
        self.server_of[user] = s
        for channel in self.channels_of[user]:
            self._attach(user, channel, s)
        return s

    def disconnect(self, user: str) -> None:
        s = self.server_of.pop(user)
        for channel in self.channels_of[user]:
            group = self.local[(s, channel)]
            group.discard(user)
            if not group:
                self.subscribers[channel].discard(s)

    def publish(self, channel: str, broadcast: bool = False) -> List[str]:
        """Deliver one message. broadcast=True models the naive design: every server gets a
        copy and filters locally. Returns the users written to, in delivery order."""
        delivered: List[str] = []
        targets = range(self.n) if broadcast else sorted(self.subscribers[channel])
        for s in targets:
            self.broker_msgs += 1
            for user in sorted(self.local.get((s, channel), ())):
                self.socket_writes += 1
                delivered.append(user)
        return delivered


def expected_servers(n_servers: int, online_members: int) -> float:
    """Expected number of distinct servers hosting k members placed uniformly at random:
    S * (1 - (1 - 1/S)^k). This is the pub/sub copies per message with topic routing."""
    return n_servers * (1.0 - (1.0 - 1.0 / n_servers) ** online_members)


def fanout_experiment(n_servers: int, group_size: int, n_groups: int = 300,
                      online: float = 0.6, seed: int = 0) -> Dict[str, float]:
    """Groups of group_size members, each member online with probability `online` on a random
    server; one message per group. Mean broker->server copies per message with topic routing
    vs broadcast, and the closed-form expectation."""
    rng = random.Random(seed)
    cluster = Cluster(n_servers, seed=seed)
    for g in range(n_groups):
        for m in range(group_size):
            cluster.join(f"g{g}-u{m}", f"g{g}")
    for g in range(n_groups):
        for m in range(group_size):
            if rng.random() < online:
                cluster.connect(f"g{g}-u{m}")
    for g in range(n_groups):
        cluster.publish(f"g{g}")
    # K online members ~ Binomial(g, p); E[(1 - 1/S)^K] = (1 - p/S)^g (binomial PGF)
    expected = n_servers * (1.0 - (1.0 - online / n_servers) ** group_size)
    return {"topic": cluster.broker_msgs / n_groups, "broadcast": float(n_servers),
            "expected": expected, "writes": cluster.socket_writes / n_groups}


def reconnect_storm(n_clients: int, accept_per_s: float, policy: str, seed: int = 0,
                    base_s: float = 1.0, cap_s: float = 60.0, step_s: float = 0.1,
                    horizon_s: float = 600.0) -> Dict:
    """n_clients lose their server at t = 0 and reconnect to the surviving fleet, which can
    complete accept_per_s handshakes per second; excess attempts are refused and retried.
    policy: 'fixed' (retry every base_s = 1 s, no jitter: clients stay in lockstep) or
    'jitter' (exponential backoff with full jitter: sleep uniform(0, min(cap, base * 2^attempt))).
    Returns attempts per step and recovery time."""
    rng = random.Random(seed)
    buckets: Dict[int, List[int]] = defaultdict(list)
    attempt_no = [0] * n_clients
    for c in range(n_clients):
        first = 0.0 if policy == "fixed" else rng.uniform(0, base_s)
        buckets[int(first / step_s)].append(c)
    per_step: List[int] = []
    connected_at: List[float] = []
    ok = int(accept_per_s * step_s)
    k, remaining, horizon = 0, n_clients, int(horizon_s / step_s)
    while remaining and k < horizon:
        due = buckets.pop(k, [])
        rng.shuffle(due)
        for c in due[ok:]:
            attempt_no[c] += 1
            if policy == "fixed":
                wait = base_s
            else:
                wait = rng.uniform(0, min(cap_s, base_s * 2 ** attempt_no[c]))
            buckets[k + 1 + int(wait / step_s)].append(c)
        accepted = min(ok, len(due))
        connected_at += [(k + 1) * step_s] * accepted
        remaining -= accepted
        per_step.append(len(due))
        k += 1
    return {"per_step": per_step, "step_s": step_s, "recovered_s": k * step_s,
            "attempts": sum(per_step), "peak_per_s": max(per_step) / step_s,
            "p50_reconnect_s": sorted(connected_at)[len(connected_at) // 2]}


def _main() -> None:
    spec = ConnServerSpec()
    print("Connection-server capacity (assumptions: 64 GB box, half for connections,")
    print("32 KB per connection, 200k outbound frames/s, 70% target utilization, N+2):")
    for users, rate in ((1e6, 0.1), (10e6, 0.1), (10e6, 1.0), (100e6, 0.5)):
        r = servers_needed(users, rate, spec)
        print(f"  {users / 1e6:5.0f} M users x {rate:3.1f} msg/s each: "
              f"{r['by_conns']:6.1f} boxes by memory, {r['by_msgs']:6.1f} by fan-out -> "
              f"{r['servers']:4d} servers ({r['binding']} binds)")

    print("\nPub/sub copies per message, 200 connection servers, 60% of members online:")
    print(f"  {'group size':>10s} {'topic (sim)':>12s} {'formula':>8s} {'broadcast':>10s}")
    for size in (2, 10, 100, 1000):
        r = fanout_experiment(200, size, n_groups=max(20, 3000 // size))
        print(f"  {size:10d} {r['topic']:12.1f} {r['expected']:8.1f} {r['broadcast']:10.0f}")

    print("\nReconnect storm: 50,000 clients lose their server; the fleet accepts 5,000 "
          "handshakes/s")
    for label, policy in (("fixed 1 s", "fixed"), ("full jitter", "jitter")):
        r = reconnect_storm(50_000, 5_000, policy)
        print(f"  {label:12s} peak {r['peak_per_s']:9,.0f} attempts/s, "
              f"{r['attempts']:9,} attempts in total, "
              f"everyone back after {r['recovered_s']:5.1f} s,"
              f" median {r['p50_reconnect_s']:4.1f} s")


if __name__ == "__main__":
    _main()
