#pragma once
/// @file
/// Sizing a Kafka-like cluster and modelling its latency, from first principles: how many
/// partitions a topic needs, how many brokers the storage / disk / network budget needs, why
/// batching (batch.size, linger.ms) buys throughput, and where end-to-end latency comes from
/// (linger, network, replication to the in-sync replicas, the consumer's fetch).
///
/// These are MODELS, not measurements of real Kafka: the constants (a 1 ms request cost, a 100 MB/s
/// connection, follower fetch delays) are round illustrative numbers. What transfers to the real
/// system is the shape: fixed per-request costs amortized by batching, the slowest in-sync replica
/// setting the acks=all tail, and consumers seeing a record only after it is replicated (below the
/// high watermark) whatever the producer's acks setting.
///
/// Units: MB = 10^6 bytes and TB = 10^12 bytes, as disks and networks are sold.
///
///     ./run messaging/sizing

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "common/random.hpp"
#include "common/stats.hpp"
#include "messaging/log_broker.hpp"

namespace messaging {

constexpr double MB = 1e6, TB = 1e12;

/// The classic rule: one partition is written by one leader and read by one consumer per group, so
/// you need enough partitions for both sides: max(T/p, T/c). All three in MB/s.
inline int partitions_needed(double target, double producer_per_partition, double consumer_per_partition) {
    return static_cast<int>(std::ceil(std::max(target / producer_per_partition, target / consumer_per_partition)));
}

struct Workload {
    double peak_in_mb_s = 100, avg_in_mb_s = 30;
    double retention_days = 7;
    int replication = 3, consumer_groups = 3;
};
struct BrokerSpec {
    double disk_tb = 12, max_disk_fill = 0.7;
    double nic_mb_s = 1250, max_nic_util = 0.5;  ///< 10 Gb/s
    double disk_write_mb_s = 600, max_disk_util = 0.5;
};
struct ClusterSize {
    double storage_tb, net_in_mb_s, net_out_mb_s, disk_writes_mb_s;
    double by_storage, by_network, by_disk;  ///< brokers that each budget needs
    int brokers;
};
/// Brokers needed = max over the budgets, plus one so that a single broker failure (or a rolling
/// restart) does not overload the rest. Consumers are assumed to read from the page cache (tailing
/// reads), so they cost network, not disk.
inline ClusterSize size_cluster(const Workload& w = {}, const BrokerSpec& b = {}) {
    ClusterSize s{};
    s.storage_tb = w.avg_in_mb_s * MB * w.retention_days * 86400 * w.replication / TB;
    s.net_in_mb_s = w.peak_in_mb_s * w.replication;  // producers + replication traffic
    s.net_out_mb_s = w.peak_in_mb_s * (w.replication - 1) + w.peak_in_mb_s * w.consumer_groups;
    s.disk_writes_mb_s = w.peak_in_mb_s * w.replication;
    s.by_storage = s.storage_tb / (b.disk_tb * b.max_disk_fill);
    s.by_network = std::max(s.net_in_mb_s, s.net_out_mb_s) / (b.nic_mb_s * b.max_nic_util);
    s.by_disk = s.disk_writes_mb_s / (b.disk_write_mb_s * b.max_disk_util);
    const double needed = std::ceil(std::max({s.by_storage, s.by_network, s.by_disk}));
    s.brokers = std::max(w.replication, static_cast<int>(needed)) + 1;
    return s;
}

/// A connection with one request in flight: each request pays a fixed cost (round trip + request
/// handling in the broker) plus the time of its bytes on the wire.
struct Link {
    double request_cost_ms = 1, bandwidth_mb_s = 100;
    double seconds(double bytes) const { return request_cost_ms / 1000 + bytes / (bandwidth_mb_s * MB); }
};
/// MB/s through one connection when every request carries `batch_bytes`.
inline double batching_throughput(double batch_bytes, const Link& link = {}) {
    return batch_bytes / link.seconds(batch_bytes) / MB;
}

struct LingerOptions {
    int batch_bytes = 16384, record_bytes = 1000;
    Link link = {};
    int n = 20000;  ///< records
    int seed = 0;
};
struct LingerResult {
    double mean_ms, p99_ms;  ///< from send() to the ack
    double mean_batch;       ///< records per request
    double throughput;       ///< records/s
};
/// One producer partition, Poisson arrivals at `rate` records/s, one request in flight. A batch is
/// sent when the sender is free AND (the batch is full OR its oldest record has waited linger.ms).
/// While a request is in flight, records accumulate: "natural batching".
inline LingerResult simulate_linger(double rate, double linger_ms, const LingerOptions& o = {}) {
    Random rng(o.seed);
    std::vector<double> arrival;  // seconds
    double t = 0;
    for (int i = 0; i < o.n; ++i) arrival.push_back(t += rng.expovariate(rate));
    const int cap = std::max(1, o.batch_bytes / o.record_bytes);  // records that fill a batch
    double sender_free = 0;
    std::vector<double> latency;
    int batches = 0;
    for (int first = 0; first < o.n; ++batches) {
        const double full = first + cap - 1 < o.n ? arrival[first + cap - 1] : std::numeric_limits<double>::infinity();
        const double ready = std::min(arrival[first] + linger_ms / 1000, full);
        const double send = std::max(sender_free, ready);
        int k = 0;
        while (first + k < o.n && k < cap && arrival[first + k] <= send) ++k;
        sender_free = send + o.link.seconds(k * o.record_bytes);
        for (int i = 0; i < k; ++i) latency.push_back(sender_free - arrival[first + i]);
        first += k;
    }
    std::sort(latency.begin(), latency.end());
    return {1000 * average(latency), 1000 * latency[static_cast<std::size_t>(0.99 * o.n)],
            static_cast<double>(o.n) / batches, o.n / (sender_free - arrival[0])};
}

struct LatencyOptions {
    int n = 20000;  ///< records
    double linger_ms = 5;
    int followers = 2;
    double fetch_interval_ms = 2;
    double p_stall = 0.01, stall_ms = 40;  ///< a follower fetch is held up by at most stall_ms
    int seed = 0;
};
struct LatencySamples {
    std::vector<double> ack, end_to_end;  ///< ms, one per record
};
/// Monte Carlo of one record's journey, to the producer's ack and to a consumer. Components: linger
/// wait ~ U(0, linger); a network hop ~ lognormal with a 0.25 ms median; leader append 0.05 ms; each
/// follower fetches after U(0, interval) plus a hop, and sometimes stalls (GC pause, slow disk); the
/// high watermark advances when ALL in-sync followers have the record; a long-polling consumer gets
/// it one hop after the HW moves.
inline LatencySamples e2e_latency_samples(Acks acks, const LatencyOptions& o = {}) {
    Random rng(o.seed);
    const auto hop = [&] { return rng.lognormvariate(std::log(0.25), 0.5); };
    LatencySamples s;
    for (int i = 0; i < o.n; ++i) {
        const double linger = rng.uniform(0, o.linger_ms);
        const double at_leader = linger + hop() + 0.05;
        double slowest = 0;
        for (int k = 0; k < o.followers; ++k) {
            double d = rng.uniform(0, o.fetch_interval_ms);
            d += hop();
            if (rng.random() < o.p_stall) d += rng.uniform(0, o.stall_ms);
            slowest = std::max(slowest, d);
        }
        const double at_hw = at_leader + slowest + hop();  // the follower's next fetch reports its LEO
        s.ack.push_back((acks == Acks::One ? at_leader : at_hw) + hop());
        s.end_to_end.push_back(at_hw + hop());  // consumers only read below the HW
    }
    return s;
}

/// The sample below which q percent of the samples lie (no interpolation).
inline double sample_percentile(std::vector<double> v, double q) {
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<std::size_t>(q / 100 * static_cast<double>(v.size())))];
}

}  // namespace messaging
