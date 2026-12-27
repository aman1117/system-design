/// Sizing and latency models (sizing.hpp): partitions, brokers, batching, linger and where the
/// milliseconds go.
///
///     ./run messaging/sizing
#include "messaging/sizing.hpp"

using namespace messaging;

int main() {
    print("Partitions for a 100 MB/s topic (10 MB/s per partition on the produce side):");
    for (const double c : {1.0, 5.0, 20.0})
        print("  consumer handles {:4.0f} MB/s per partition -> {} partitions", c, partitions_needed(100, 10, c));

    const ClusterSize s = size_cluster();
    print("\nCluster for 100 MB/s peak / 30 MB/s average in, 7 days, RF=3, 3 consumer groups:");
    print("  storage  {:.1f} TB  -> {:.2f} brokers at 12 TB x 70%", s.storage_tb, s.by_storage);
    print("  network  in {:.0f} MB/s, out {:.0f} MB/s -> {:.2f} brokers at 10 Gb/s x 50%", s.net_in_mb_s,
          s.net_out_mb_s, s.by_network);
    print("  disk     {:.0f} MB/s of writes -> {:.2f} brokers", s.disk_writes_mb_s, s.by_disk);
    print("  => {} brokers (max of the budgets, at least RF, plus one spare)", s.brokers);

    print("\nThroughput of one connection vs batch size (1 ms per request, 100 MB/s link):");
    for (const int b : {1000, 16384, 131072, 1048576})
        print("  batch {:8,d} B -> {:6.1f} MB/s", b, batching_throughput(b));

    print("\nlinger.ms at 2,000 records/s of 1 KB (one request in flight):");
    for (const double linger : {0.0, 5.0, 20.0}) {
        const LingerResult r = simulate_linger(2000, linger);
        print("  linger {:4.0f} ms: mean batch {:5.1f} records, latency mean {:5.2f} ms, p99 {:5.2f} ms", linger,
              r.mean_batch, r.mean_ms, r.p99_ms);
    }

    print("\nProducer-ack and end-to-end latency (model, linger 5 ms, 2 followers):");
    for (const Acks acks : {Acks::One, Acks::All}) {
        const LatencySamples l = e2e_latency_samples(acks);
        const auto p = [](const std::vector<double>& v) {
            return f("p50 {:5.2f} ms p99 {:5.2f} ms", sample_percentile(v, 50), sample_percentile(v, 99));
        };
        print("  acks={:3}: ack {} | end-to-end {}", name(acks), p(l.ack), p(l.end_to_end));
    }
}
