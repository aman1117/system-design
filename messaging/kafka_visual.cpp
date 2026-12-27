/// A step-by-step terminal walkthrough of a Kafka-like system, using the real code of this folder:
/// producers append keyed records to partitions (murmur2), a consumer group reads them and commits
/// offsets, a consumer dies in the middle of its work, the group rebalances and the new owner
/// re-reads everything after the last commit (at-least-once in action), a consumer joins (sticky
/// assignment), and then one partition's replicas: LEO, high watermark and ISR as records are
/// produced, a leader crash that loses an acks=1 write, and acks=all + min.insync.replicas that
/// refuses to lose it.
///
///     ./run messaging/kafka_visual               press Enter between steps
///     ./run messaging/kafka_visual --no-pause    print everything at once
#include "common/args.hpp"
#include "common/term.hpp"
#include "messaging/consumer_group.hpp"
#include "messaging/log_broker.hpp"

using namespace messaging;

namespace {

void wait_for_enter() { pause("  [Enter] "); }

void step(const std::string& title) {
    const std::string rule(92, '=');
    print("\n{}\n {}\n{}", rule, title, rule);
}

/// One row per partition, one cell "offset:key" per record.
void draw_log(int partition, const PartitionLog& log) {
    std::string row;
    for (const Record& r : log.records()) row += f("{:^6}│", f("{}:{}", r.offset, r.key->substr(r.key->size() - 2)));
    print("  P{} │{}", partition, row);
}
/// '^' under the cell of the next record to read.
void draw_mark(const std::string& label, i64 offset) {
    print("      {}^ {} = {}", repeat(" ", 7 * offset), label, offset);
}

/// "P0->c1, P1->c1, P2->c2"
std::string shown(const Assignment& a) {
    std::vector<std::string> parts;
    for (const auto& [tp, member] : owner_map(a)) parts.push_back(f("P{}->{}", tp.partition, member));
    return join(parts, ", ");
}

void show(const ReplicatedPartition& part, const std::string& note) {
    for (const Replica& r : part.replicas) {
        std::vector<std::string> values;
        for (const Record& rec : r.log.records()) values.push_back(*rec.value);
        const std::string role = part.leader == r.id ? "leader" : r.alive ? "follower" : "DEAD";
        print("  B{} {:8} LEO={}  [{}]", r.id, role, r.log.log_end_offset(), join(values, " "));
    }
    print("  ISR={}  HW={}  epoch={}  {}", std::vector<int>(part.isr.begin(), part.isr.end()), part.hw(), part.epoch,
          note);
}

/// A leader B0 and two followers that all have the records a, b, c.
ReplicatedPartition three_replicas(Acks acks) {
    ReplicatedPartition part({.min_isr = 2, .lag_max_ms = 5});
    int t = 0;
    for (const char* value : {"a", "b", "c"}) {
        part.tick(t++);
        part.produce(value, acks);
        part.fetch(1);
        part.fetch(2);
    }
    part.drain_acks();
    part.tick(t);
    return part;
}

void appends_and_groups() {
    step("1. Producers append keyed records; partition = murmur2(key) % 3");
    std::vector<PartitionLog> logs(3);
    for (const std::string key : {"user-11", "user-12", "user-13", "user-11", "user-14", "user-12", "user-15",
                                  "user-11", "user-16", "user-13", "user-17", "user-12"}) {
        const int p = partition_for(key, 3);
        const i64 offset = logs[p].append(key, key + " paid");
        print("  send(key={}) -> P{} offset {}", key, p, offset);
    }
    print("\n  Every record of user-11 is in the same partition, in send order: per-key order.");
    for (int p = 0; p < 3; ++p) draw_log(p, logs[p]);
    wait_for_enter();

    step("2. Consumer group 'billing' with c1, c2 (sticky assignor)");
    const Partitions tps = partitions_of("payments", 3);
    GroupCoordinator coord(tps, "sticky", 10);
    coord.join("c1");
    coord.join("c2");
    print("  generation {}: {}", coord.generation, shown(coord.assignment));
    auto owner = owner_map(coord.assignment);
    std::vector<i64> position(3, 0);
    std::set<std::string> processed;
    for (int p = 0; p < 3; ++p) {
        for (const Record& r : logs[p].read(0, 3)) {
            processed.insert(f("P{}:{}", p, r.offset));
            position[p] = r.offset + 1;
        }
        if (owner[tps[p]] == "c1") coord.commit("c1", coord.generation, tps[p], position[p]);  // c2 did not commit yet
    }
    print("  each consumer processed up to 3 records per partition; c1 committed, c2 has not:");
    for (int p = 0; p < 3; ++p)
        print("    P{} ({}): processed offsets 0..{}, committed offset {} (= next record to read)", p, owner[tps[p]],
              position[p] - 1, coord.committed_offset(tps[p]));
    for (int p = 0; p < 3; ++p) {
        draw_log(p, logs[p]);
        draw_mark("committed", coord.committed_offset(tps[p]));
    }
    wait_for_enter();

    step("3. c2 stops heartbeating (crash / long GC pause); after session.timeout the group rebalances");
    for (const double t : {3.0, 6.0, 9.0, 12.0}) {
        coord.heartbeat("c1", t);
        const Members dead = coord.expire(t);
        print("  t={:4.1f}s  heartbeat c1{}", t, dead.empty() ? "" : f("   -> {} expired, rebalance", dead));
    }
    print("  generation {}: {}", coord.generation, shown(coord.assignment));
    print("  a late commit from c2 with generation {}: accepted = {} (ILLEGAL_GENERATION)", coord.generation - 1,
          coord.commit("c2", coord.generation - 1, tps[0], 99));
    std::vector<std::string> redo;
    for (int p = 0; p < 3; ++p)
        for (const Record& r : logs[p].read(coord.committed_offset(tps[p]), 3))
            if (const std::string tag = f("P{}:{}", p, r.offset); processed.count(tag)) redo.push_back(tag);
    print("  c1 resumes every partition from its committed offset and re-processes {}:", redo);
    print("  those records were processed but not committed before the crash. At-least-once.");
    wait_for_enter();

    step("4. c3 joins: the sticky assignor moves as few partitions as possible");
    owner = owner_map(coord.assignment);
    coord.join("c3", 13);
    for (const auto& [tp, member] : owner_map(coord.assignment))
        print("  P{}: {} -> {}{}", tp.partition, owner[tp], member, owner[tp] != member ? " (moved)" : "");
    print("  generation {}; only moved partitions pause and reload state.", coord.generation);
    wait_for_enter();
}

void replication_with_acks_1() {
    step("5. Replication of one partition: leader B0, followers B1, B2 (acks=1)");
    ReplicatedPartition part = three_replicas(Acks::One);
    show(part, "(all replicated: HW = 3)");
    wait_for_enter();
    print("\n  produce 'd' with acks=1: the leader appends and acks immediately");
    print("  status: {}", name(part.produce("d", Acks::One).status));
    show(part, "(followers have not fetched 'd' yet; HW stays 3, consumers cannot see 'd')");
    wait_for_enter();
    print("\n  B0 crashes before any follower fetches 'd'. The controller elects B1 (in the ISR).");
    part.crash(0);
    part.restart(0);
    show(part, "(B0 came back as a follower and truncated 'd' to match the new leader's epoch)");
    print("  'd' was ACKNOWLEDGED to the producer and is gone: acks=1 trades durability for latency.");
    wait_for_enter();
}

void replication_with_acks_all() {
    step("6. The same with acks=all and min.insync.replicas=2");
    ReplicatedPartition part = three_replicas(Acks::All);
    print("  produce 'd' with acks=all: {} (waiting for every ISR member)", name(part.produce("d", Acks::All).status));
    part.fetch(1);
    print("  B1 fetched 'd'; acked so far: {} HW={}", part.drain_acks(), part.hw());
    part.tick(10);
    part.fetch(1);
    print("  B2 is slow; after replica.lag.time.max.ms it leaves the ISR -> ISR={}",
          std::vector<int>(part.isr.begin(), part.isr.end()));
    print("  acked now: {} HW={}  (ISR is B0, B1: both have 'd')", part.drain_acks(), part.hw());
    part.crash(0);
    show(part, "<- B0 crashed; B1 leads and has 'd'");
    part.crash(2);
    print("  B2 also dies: ISR = {} < min.insync.replicas=2", std::vector<int>(part.isr.begin(), part.isr.end()));
    print("  produce 'e' with acks=all -> {} (refused: better an error than a write that lives on one disk)",
          name(part.produce("e", Acks::All).status));
}

}  // namespace

int main(int argc, char** argv) {
    Args args(argc, argv, "Watch a Kafka-like log, its consumer group and its replicas, step by step.");
    if (args.flag("--no-pause", "print everything at once")) no_pause();
    args.done();
    appends_and_groups();
    replication_with_acks_1();
    replication_with_acks_all();
    print("\nDone. Re-run with --no-pause to print everything at once.");
}
