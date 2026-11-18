"""
Sizing a Kafka-like cluster and modelling its latency, from first principles: how many
partitions a topic needs, how many brokers the storage / disk / network budget needs, why
batching (batch.size, linger.ms) buys throughput, and where end-to-end latency comes from
(linger, network, replication to the in-sync replicas, the consumer's fetch).

These are MODELS, not measurements of real Kafka: the constants (a 1 ms request cost, a 100 MB/s
connection, follower fetch delays) are round illustrative numbers. What transfers to the real
system is the shape: fixed per-request costs amortized by batching, the slowest in-sync replica
setting the acks=all tail, and consumers seeing a record only after it is replicated (below the
high watermark) whatever the producer's acks setting.

Run:
    python messaging/sizing.py
"""
from __future__ import annotations

import math
import random
from typing import Dict, List, Tuple

MB = 1e6
TB = 1e12


def partitions_needed(target_mb_s: float, producer_mb_s_per_partition: float,
                      consumer_mb_s_per_partition: float) -> int:
    """The classic rule: one partition is written by one leader and read by one consumer per
    group, so you need enough partitions for both sides: max(T/p, T/c)."""
    return math.ceil(max(target_mb_s / producer_mb_s_per_partition,
                         target_mb_s / consumer_mb_s_per_partition))


def size_cluster(peak_in_mb_s: float = 100.0, avg_in_mb_s: float = 30.0,
                 retention_days: float = 7.0, replication: int = 3, consumer_groups: int = 3,
                 disk_tb_per_broker: float = 12.0, max_disk_fill: float = 0.7,
                 nic_mb_s: float = 1250.0, max_nic_util: float = 0.5,
                 disk_write_mb_s: float = 600.0, max_disk_util: float = 0.5) -> Dict[str, float]:
    """Brokers needed = max over the budgets, plus one so a single broker failure (or a rolling
    restart) does not overload the rest. Consumers are assumed to read from the page cache
    (tailing reads), so they cost network, not disk."""
    storage_tb = avg_in_mb_s * MB * retention_days * 86400 * replication / TB
    by_storage = storage_tb / (disk_tb_per_broker * max_disk_fill)
    net_in = peak_in_mb_s * replication                       # producers + replication traffic
    net_out = peak_in_mb_s * (replication - 1) + peak_in_mb_s * consumer_groups
    by_net = max(net_in, net_out) / (nic_mb_s * max_nic_util)
    disk_writes = peak_in_mb_s * replication
    by_disk = disk_writes / (disk_write_mb_s * max_disk_util)
    brokers = max(replication, math.ceil(max(by_storage, by_net, by_disk))) + 1
    return {"storage_tb": storage_tb, "by_storage": by_storage, "net_in_mb_s": net_in,
            "net_out_mb_s": net_out, "by_network": by_net, "disk_writes_mb_s": disk_writes,
            "by_disk": by_disk, "brokers": brokers}


def batching_throughput(batch_bytes: float, request_cost_ms: float = 1.0,
                        bandwidth_mb_s: float = 100.0) -> float:
    """MB/s through one connection with one request in flight: each request pays a fixed cost
    (round trip + broker request handling) plus its bytes over the wire."""
    seconds = request_cost_ms / 1000 + batch_bytes / (bandwidth_mb_s * MB)
    return batch_bytes / seconds / MB


def simulate_linger(rate: float, linger_ms: float, batch_bytes: int = 16384,
                    record_bytes: int = 1000, request_cost_ms: float = 1.0,
                    bandwidth_mb_s: float = 100.0, n: int = 20000,
                    seed: int = 0) -> Dict[str, float]:
    """One producer partition, Poisson arrivals at `rate` records/s, one request in flight.
    A batch is sent when the sender is free AND (the batch is full OR its oldest record has
    waited linger.ms). While a request is in flight, records accumulate: 'natural batching'.
    Returns mean/p99 latency from send() to ack, the mean batch size and the throughput."""
    rng = random.Random(seed)
    t, arrivals = 0.0, []
    for _ in range(n):
        t += rng.expovariate(rate)
        arrivals.append(t)
    cap = max(1, batch_bytes // record_bytes)
    linger = linger_ms / 1000
    busy_until, j = 0.0, 0
    latencies, batches = [], []
    while j < n:
        full_at = arrivals[j + cap - 1] if j + cap - 1 < n else float("inf")
        ready = min(arrivals[j] + linger, full_at)
        send = max(busy_until, ready)
        k = 0
        while j + k < n and k < cap and arrivals[j + k] <= send:
            k += 1
        done = send + request_cost_ms / 1000 + k * record_bytes / (bandwidth_mb_s * MB)
        latencies.extend(done - arrivals[j + i] for i in range(k))
        batches.append(k)
        busy_until, j = done, j + k
    latencies.sort()
    return {"mean_ms": 1000 * sum(latencies) / n, "p99_ms": 1000 * latencies[int(0.99 * n)],
            "mean_batch": sum(batches) / len(batches),
            "throughput": n / (busy_until - arrivals[0])}


def e2e_latency_samples(acks: str, n: int = 20000, linger_ms: float = 5.0,
                        followers: int = 2, fetch_interval_ms: float = 2.0,
                        p_stall: float = 0.01, stall_ms: float = 40.0,
                        seed: int = 0) -> Tuple[List[float], List[float]]:
    """Monte Carlo of one record's journey. Returns (producer ack latency, end-to-end latency
    to a consumer), in ms. Components: linger wait ~ U(0, linger); a network hop ~ lognormal
    with a 0.25 ms median; leader append 0.05 ms; each follower fetches after U(0, interval)
    plus a hop, and with probability p_stall is stalled (GC pause, slow disk) for up to
    stall_ms; the high watermark advances when ALL in-sync followers have the record; a
    long-polling consumer gets it one hop after the HW moves."""
    rng = random.Random(seed)

    def hop() -> float:
        return rng.lognormvariate(math.log(0.25), 0.5)

    acks_lat, e2e = [], []
    for _ in range(n):
        t_leader = rng.uniform(0, linger_ms) + hop() + 0.05
        reps = []
        for _ in range(followers):
            d = rng.uniform(0, fetch_interval_ms) + hop()
            if rng.random() < p_stall:
                d += rng.uniform(0, stall_ms)
            reps.append(d)
        t_hw = t_leader + max(reps) + hop()       # follower's next fetch reports its LEO
        t_ack = (t_leader if acks == "1" else t_hw) + hop()
        acks_lat.append(t_ack)
        e2e.append(t_hw + hop())                  # consumers only read below the HW
    return acks_lat, e2e


def percentile(xs: List[float], q: float) -> float:
    s = sorted(xs)
    return s[min(len(s) - 1, int(q / 100 * len(s)))]


def main() -> None:
    print("Partitions for a 100 MB/s topic (10 MB/s per partition on the produce side):")
    for c in (1.0, 5.0, 20.0):
        print(f"  consumer handles {c:4.0f} MB/s per partition -> "
              f"{partitions_needed(100, 10, c)} partitions")

    s = size_cluster()
    print("\nCluster for 100 MB/s peak / 30 MB/s average in, 7 days, RF=3, 3 consumer groups:")
    print(f"  storage  {s['storage_tb']:.1f} TB  -> {s['by_storage']:.2f} brokers at 12 TB x 70%")
    print(f"  network  in {s['net_in_mb_s']:.0f} MB/s, out {s['net_out_mb_s']:.0f} MB/s -> "
          f"{s['by_network']:.2f} brokers at 10 Gb/s x 50%")
    print(f"  disk     {s['disk_writes_mb_s']:.0f} MB/s of writes -> {s['by_disk']:.2f} brokers")
    print(f"  => {s['brokers']} brokers (max of the budgets, at least RF, plus one spare)")

    print("\nThroughput of one connection vs batch size (1 ms per request, 100 MB/s link):")
    for b in (1000, 16384, 131072, 1048576):
        print(f"  batch {b:8,d} B -> {batching_throughput(b):6.1f} MB/s")

    print("\nlinger.ms at 2,000 records/s of 1 KB (one request in flight):")
    for linger in (0.0, 5.0, 20.0):
        r = simulate_linger(2000, linger)
        print(f"  linger {linger:4.0f} ms: mean batch {r['mean_batch']:5.1f} records, latency mean "
              f"{r['mean_ms']:5.2f} ms, p99 {r['p99_ms']:5.2f} ms")

    print("\nProducer-ack and end-to-end latency (model, linger 5 ms, 2 followers):")
    for acks in ("1", "all"):
        a, e = e2e_latency_samples(acks)
        print(f"  acks={acks:3s}: ack p50 {percentile(a, 50):5.2f} ms p99 {percentile(a, 99):5.2f}"
              f" ms | end-to-end p50 {percentile(e, 50):5.2f} ms p99 {percentile(e, 99):5.2f} ms")


if __name__ == "__main__":
    main()
