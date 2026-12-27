/// The log broker (log_broker.hpp) at work: Kafka's partitioner, segments with compaction and
/// retention, retries with and without idempotence, and acknowledged writes lost per acks setting.
///
///     ./run messaging/log_broker
#include "messaging/log_broker.hpp"

using namespace messaging;

int main() {
    print("Kafka's default partitioner: partition = toPositive(murmur2(key)) % n");
    for (const std::string key : {"user-42", "user-43", "order-7"})
        print("  {:8} murmur2 = {:12} -> partition {} of 6", key, murmur2(key), partition_for(key, 6));

    PartitionLog log({.segment_bytes = 90, .retention_ms = 50});
    for (int i = 0; i < 12; ++i) log.append("k" + std::to_string(i % 3), "v" + std::to_string(i), i * 10);
    print("\nA log of 12 records: {} segments, offsets [{}, {}), {} bytes", log.segments.size(), log.log_start_offset(),
          log.log_end_offset(), log.size());
    const int removed = log.compact();
    std::vector<std::tuple<i64, std::string, std::string>> left;
    for (const Record& r : log.records()) left.emplace_back(r.offset, *r.key, *r.value);
    print("  compaction removed {} superseded records; now {}", removed, left);
    const int deleted = log.enforce_retention(200);
    print("  retention at t=200 ms (retention.ms=50): {} segment(s) deleted, log start offset {}", deleted,
          log.log_start_offset());
    const double idle_days = *record_lifetime({}) / 24.0, trickle_days = *record_lifetime(1) / 24.0;
    print(
        "  retention.ms = segment.ms = 7 d: the first record lives {:.1f} d if the partition then goes idle, {:.1f} d "
        "under one write per hour",
        idle_days, trickle_days);

    print("\nRetries over a lossy network (300 messages, 5 in flight, 5% request/response loss):");
    for (const bool idempotent : {false, true}) {
        const std::vector<int> numbers = simulate_retries(idempotent, {.seed = 1});
        const RetryDamage d = retry_damage(numbers);
        print("  idempotent={:5s}: {} records in the log, {} duplicates, {} steps backwards", idempotent,
              numbers.size(), d.duplicates, d.steps_back);
    }

    print("\nAcked-but-lost writes over 100 random failure runs (3 replicas, 600 ms each):");
    for (const LossRow& r : loss_table(100))
        print("  acks={:3} min.insync={} unclean={:5s}: {:5} lost of {:6} acked, {:6} produce errors, offline {:6} ms",
              name(r.acks), r.min_isr, r.unclean, r.sum.lost, r.sum.acked, r.sum.errors, r.sum.offline_ms);
}
