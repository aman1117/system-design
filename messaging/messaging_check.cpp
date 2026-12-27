/// Correctness checks for everything in messaging/: every mechanism is compared with a brute-force
/// reference, a closed-form formula or an invariant, over many seeded random trials. Each section
/// also runs a deliberately broken variant (a negative control) to prove the test has teeth.
///
///   1. partitioning: murmur2 == Kafka's published test vectors; keys spread evenly
///   2. the log: offsets never reused; retention drops whole old segments, including an expired
///      active segment (vs a closed-only rule); compaction == latest value per key (brute force),
///      tombstones expire
///   3. idempotent producer: retries over a lossy network -> exactly once, in order (vs without)
///   4. replication: epoch-based truncation == brute force; acks=all + clean election never loses
///      an acked write and never un-commits a record; acks=1 / unclean election do (controls);
///      min.insync.replicas=2 refuses the write that min.insync.replicas=1 later loses
///   5. consumer groups: every partition has exactly one owner; balance; sticky moves == the
///      brute-force minimum; stale-generation commits rejected
///   6. delivery semantics: at-least-once loses nothing (duplicates allowed), dedupe gives
///      exactly-once effects, per-key order holds; at-most-once loses, keyless breaks order
///   7. work queue: visibility timeout, stale receipts, DLQ after exactly maxReceives, no message
///      lost under crashes; a too-short visibility timeout double-processes; backlog drain formula
///   8. dual write vs transactional outbox (poll and CDC) under crash injection; inbox dedupe
///   9. Kafka transactions: read-process-write is exactly-once under crashes; zombies fenced
///  10. consumer lag model == closed form
///  11. offset tracker: commit point == lowest un-acked offset (brute force); a worker pool on one
///      partition loses nothing under crashes; committing the highest acked offset loses (control)
///
///     ./run messaging/messaging_check
#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <set>

#include "common/check.hpp"
#include "messaging/consumer_group.hpp"
#include "messaging/log_broker.hpp"
#include "messaging/outbox.hpp"
#include "messaging/transactions.hpp"
#include "messaging/work_queue.hpp"

using namespace messaging;

namespace {

void check_partitioning(Checks& checks) {
    checks.section("1. Partitioning");
    // Kafka's own unit test vectors for Utils.murmur2 (clients/.../common/utils/UtilsTest.java)
    const std::vector<std::pair<std::string, i32>> vectors = {
        {"21", -973932308},
        {"foobar", -790332482},
        {"a-little-bit-long-string", -985981536},
        {"a-little-bit-longer-string", -1486304829},
        {"lkjh234lh9fiuh90y23oiuhsafujhadof229phr9h19h89h8", -58897971},
        {"abc", 479470107}};
    const auto bad =
        std::count_if(vectors.begin(), vectors.end(), [](const auto& v) { return murmur2(v.first) != v.second; });
    checks.report("murmur2 == Kafka's published test vectors", bad == 0,
                  f("{} vectors, {} mismatches", vectors.size(), bad));

    std::vector<int> load(12, 0);
    for (int i = 0; i < 12000; ++i) ++load[partition_for("user-" + std::to_string(i), 12)];
    const double ratio = *std::max_element(load.begin(), load.end()) / 1000.0;
    checks.report("keys spread evenly over partitions", ratio < 1.1,
                  f("12,000 keys over 12 partitions, max load / mean = {:.3f}", ratio));
}

void check_retention(Checks& checks, Random& rng) {
    bool offsets_ok = true, retention_ok = true, range_ok = true;
    for (int trial = 0; trial < 30; ++trial) {
        PartitionLog log({.segment_bytes = rng.choice(std::vector<int>{60, 120, 400}), .retention_ms = 500});
        for (int i = 0; i < 300; ++i) {
            const std::string key = "k" + std::to_string(rng.randrange(20));
            log.append(key, repeat("x", rng.randrange(1, 30)), i * 5);
        }
        const i64 start_before = log.log_start_offset();
        const auto bases = [&] {
            std::vector<i64> v;
            for (const Segment& s : log.segments) v.push_back(s.base_offset);
            return v;
        };
        const std::vector<i64> before = bases();
        log.enforce_retention(1500);
        const std::vector<i64> after = bases();
        const std::vector<Record> records = log.records();
        for (std::size_t i = 1; i < records.size(); ++i) offsets_ok &= records[i].offset == records[i - 1].offset + 1;
        offsets_ok &= log.log_end_offset() == 300;
        // The survivors are the newest segments of before: only the oldest are gone.
        retention_ok &= after.size() <= before.size() && std::equal(after.rbegin(), after.rend(), before.rbegin());
        for (std::size_t i = 0; i + 1 < log.segments.size(); ++i)
            retention_ok &= log.segments[i].max_timestamp() >= 1000;
        retention_ok &= log.log_start_offset() >= start_before && !log.segments.empty();
        try {
            log.read(log.log_start_offset() - 1);
            range_ok = false;
        } catch (const OffsetOutOfRange&) {
        }
    }
    checks.report("offsets are dense, never reused; LEO unchanged by retention", offsets_ok,
                  "30 random logs x 300 records");
    checks.report("retention deletes only whole, expired segments (oldest first)", retention_ok);
    checks.report("reading below the log start offset -> OffsetOutOfRange", range_ok);

    PartitionLog log({.segment_bytes = 1 << 20, .retention_ms = 50});
    for (int i = 0; i < 5; ++i) log.append("k", "v", i);
    const bool gone = log.enforce_retention(100) == 1 && log.records().empty();
    const bool reused = log.append("k", "v", 100) != 5;
    checks.report("an expired active segment is rolled, then deleted; offsets not reused",
                  gone && !reused && log.log_start_offset() == 5, "5 records -> LSO 5, next offset 5");
    const auto idle = record_lifetime({}), trickle = record_lifetime(1);
    checks.report("retention.ms = segment.ms = 7 d: idle partition ~7 d, trickle ~14 d",
                  idle && *idle <= 168 + 1 && trickle && 2 * 168 <= *trickle && *trickle <= 2 * 168 + 2,
                  f("idle {:.1f} d, one write/hour {:.1f} d", idle.value_or(0) / 24.0, trickle.value_or(0) / 24.0));
    checks.report("control: 'never delete the active segment' keeps an idle record forever", !record_lifetime({}, true),
                  "still present after 5,000 h");
}

void check_compaction(Checks& checks, Random& rng) {
    bool latest_ok = true, unique_ok = true, active_ok = true;
    int removed = 0;
    for (int trial = 0; trial < 40; ++trial) {
        PartitionLog log({.segment_bytes = rng.choice(std::vector<int>{80, 200})});
        std::map<std::string, std::optional<std::string>> truth, replay;  // key -> last value (none = deleted)
        for (int i = 0; i < 400; ++i) {
            const std::string key = "k" + std::to_string(rng.randrange(15));
            const bool tombstone = rng.random() < 0.1;
            truth[key] = tombstone ? std::nullopt : std::optional("v" + std::to_string(i));
            log.append(key, truth[key], i);
        }
        const std::vector<Record> active_before = log.segments.back().records;
        removed += log.compact(400, 1e9);
        for (const Record& r : log.records()) replay[*r.key] = r.value;
        latest_ok &= replay == truth;
        std::set<std::string> closed_keys;
        for (std::size_t i = 0; i + 1 < log.segments.size(); ++i)
            for (const Record& r : log.segments[i].records) unique_ok &= closed_keys.insert(*r.key).second;
        active_ok &= log.segments.back().records == active_before;
    }
    checks.report("compaction: replaying the compacted log == latest value per key (brute force)", latest_ok,
                  f("40 logs x 400 writes, 10% tombstones, {:,} records removed", removed));
    checks.report("compaction: each key at most once in closed segments; active segment untouched",
                  unique_ok && active_ok);

    PartitionLog log({.segment_bytes = 60});
    log.append("a", "1", 0);
    log.append("a", {}, 1);
    for (int i = 0; i < 5; ++i) log.append("b" + std::to_string(i), "x", 2 + i);
    log.compact(100, 50);
    const std::vector<Record> left = log.records();
    checks.report("tombstones disappear after delete.retention.ms",
                  std::none_of(left.begin(), left.end(), [](const Record& r) { return r.key == "a"; }),
                  "key 'a' fully gone after its tombstone expired");
}

void check_log(Checks& checks) {
    checks.section("2. The log: segments, retention, compaction");
    Random rng(1);
    check_retention(checks, rng);
    check_compaction(checks, rng);
}

void check_idempotent_producer(Checks& checks) {
    checks.section("3. Idempotent producer (pid + sequence numbers)");
    std::vector<int> sent(200);
    std::iota(sent.begin(), sent.end(), 0);
    int exact = 0;
    RetryDamage without;
    for (int seed = 0; seed < 20; ++seed) {
        exact += simulate_retries(true, {.n = 200, .seed = seed}) == sent;
        const RetryDamage d = retry_damage(simulate_retries(false, {.n = 200, .seed = seed}));
        without.duplicates += d.duplicates, without.steps_back += d.steps_back;
    }
    checks.report("idempotent: log == sent sequence exactly (no dups, no reordering)", exact == 20,
                  f("{}/20 runs, 5 in flight, 5% request + 5% response loss", exact));
    checks.report("negative control: without idempotence retries duplicate and reorder",
                  without.duplicates > 0 && without.steps_back > 0,
                  f("{} duplicates, {} steps backwards in 20 runs", without.duplicates, without.steps_back));
}

void check_replication(Checks& checks) {
    checks.section("4. Replication: ISR, high watermark, acks, leader epochs");
    std::vector<ReplicatedPartition::Truncation> audits;
    bool prefix_ok = true;
    // Called after every step of one history: what consumers could read must stay readable.
    const auto new_observer = [&] {
        return [&, seen = std::vector<std::string>()](ReplicatedPartition& part) mutable {
            audits.insert(audits.end(), part.audit->begin(), part.audit->end());
            part.audit->clear();
            if (!part.leader) return;
            const std::vector<std::string> now = part.committed_values();
            prefix_ok &= now.size() >= seen.size() && std::equal(seen.begin(), seen.end(), now.begin());
            seen = now;
        };
    };
    int lost_all = 0;
    for (int seed = 0; seed < 40; ++seed)
        lost_all += simulate_failures({.acks = Acks::All, .min_isr = 2, .seed = seed, .observe = new_observer()}).lost;
    const auto agree =
        std::count_if(audits.begin(), audits.end(), [](const auto& t) { return t.by_epoch == t.by_scan; });
    checks.report("epoch-based truncation point == brute-force divergence point",
                  agree == std::ssize(audits) && audits.size() > 50, f("{}/{} truncations", agree, audits.size()));
    checks.report("acks=all, min.insync=2, clean election: no acknowledged write lost", lost_all == 0,
                  "40 random failure histories, 600 ms each");
    checks.report("committed prefix (below HW) never changes: consumers never see a record vanish", prefix_ok);

    int lost_1 = 0;
    for (int seed = 0; seed < 40; ++seed)
        lost_1 += simulate_failures({.acks = Acks::One, .min_isr = 1, .seed = seed}).lost;
    checks.report("negative control: acks=1 loses acknowledged writes", lost_1 > 0,
                  f("{} acked writes lost in the same 40 histories", lost_1));
    const bool clean_prefix_ok = prefix_ok;
    int lost_unclean = 0;
    for (int seed = 0; seed < 40; ++seed) {
        FailureOptions unclean = {.acks = Acks::All, .min_isr = 1, .unclean = true, .seed = seed};
        unclean.observe = new_observer();
        lost_unclean += simulate_failures(unclean).lost;
    }
    checks.report("negative control: unclean leader election loses acked writes and un-commits",
                  lost_unclean > 0 && !prefix_ok && clean_prefix_ok,
                  f("{} acked writes lost with unclean.leader.election=true", lost_unclean));

    struct Outcome {
        int acked = 0, lost = 0;
        Status status = Status::Acked;
    };
    const auto lone_leader_loses_its_disk = [](int min_isr) {
        ReplicatedPartition part({.min_isr = min_isr, .lag_max_ms = 5});
        part.tick(10);  // the followers are stalled: the ISR shrinks to {0}
        Outcome o;
        std::vector<std::string> acked;
        for (int i = 0; i < 5; ++i) {
            o.status = part.produce("x" + std::to_string(i), Acks::All).status;
            for (const std::string& v : part.drain_acks()) acked.push_back(v);
        }
        part.crash(0, true);  // the only in-sync copy dies with its disk
        part.restart(0);
        const std::vector<std::string> survived = part.committed_values();
        o.acked = static_cast<int>(acked.size());
        for (const std::string& v : acked) o.lost += std::find(survived.begin(), survived.end(), v) == survived.end();
        return o;
    };
    const Outcome one = lone_leader_loses_its_disk(1), two = lone_leader_loses_its_disk(2);
    checks.report("min.insync=1: ISR={leader}, its disk dies -> acked writes lost", one.acked == 5 && one.lost == 5,
                  f("{}/{} lost", one.lost, one.acked));
    checks.report("min.insync=2: the same writes are refused (NOT_ENOUGH_REPLICAS), none lost",
                  two.acked == 0 && two.status == Status::NotEnoughReplicas, f("status '{}'", name(two.status)));
}

void check_consumer_groups(Checks& checks) {
    checks.section("5. Consumer groups: assignment and rebalancing");
    Random rng(5);
    bool one_owner = true, balanced = true, sticky_is_minimal = true;
    std::map<std::string, int> extra_moves;
    int changes = 0;
    for (int trial = 0; trial < 60; ++trial) {
        const Partitions tps = partitions_of("t", static_cast<int>(rng.randint(1, 30)));
        Members members;
        for (i64 i = 0, n = rng.randint(1, 8); i < n; ++i) members.push_back("c" + std::to_string(i));
        std::map<std::string, Assignment> previous;
        for (const auto& [name, assign] : assignors()) previous[name] = assign(members, tps, {});
        for (int k = 0; k < 4; ++k, ++changes) {
            if (rng.random() < 0.5 && members.size() > 1) {
                const std::string leaver = rng.choice(members);
                std::erase(members, leaver);
            } else {
                members.push_back("c" + std::to_string(rng.randint(8, 99)));
                std::sort(members.begin(), members.end());
                members.erase(std::unique(members.begin(), members.end()), members.end());
            }
            for (const auto& [name, assign] : assignors()) {
                const Assignment next = assign(members, tps, previous[name]);
                Partitions handed_out;
                std::size_t smallest = tps.size(), largest = 0;
                for (const std::string& m : members) {
                    const Partitions& parts = next.at(m);
                    handed_out.insert(handed_out.end(), parts.begin(), parts.end());
                    smallest = std::min(smallest, parts.size()), largest = std::max(largest, parts.size());
                }
                std::sort(handed_out.begin(), handed_out.end());
                one_owner &= handed_out == tps;  // each partition once: nobody shares, none is left
                balanced &= largest - smallest <= 1;
                const int extra = moved(previous[name], next) - min_moves_bruteforce(members, tps, previous[name]);
                if (name == "sticky") sticky_is_minimal &= extra == 0;
                extra_moves[name] += extra;
                previous[name] = next;
            }
        }
    }
    checks.report("every partition has exactly one owner (range, round-robin, sticky)", one_owner,
                  f("60 random groups, {} membership changes", changes));
    checks.report("single-topic assignments are balanced (max - min <= 1)", balanced);
    checks.report("sticky moves exactly the brute-force minimum number of partitions", sticky_is_minimal,
                  f("moves above the minimum: range {}, round-robin {}, sticky {}", extra_moves["range"],
                    extra_moves["roundrobin"], extra_moves["sticky"]));

    GroupCoordinator coord(partitions_of("t", 2), "range", 10);
    coord.join("a", 0);
    coord.join("b", 0);
    const int old_generation = coord.generation;
    coord.heartbeat("a", 11);
    coord.expire(11);
    const bool accepted = coord.commit("b", old_generation, {"t", 0}, 42);
    checks.report("a zombie's commit with an old generation is rejected", !accepted && coord.committed.empty(),
                  f("b expired after the session timeout; generation {} -> {}", old_generation, coord.generation));
}

void check_delivery(Checks& checks) {
    checks.section("6. Delivery semantics with consumer crashes");
    int lost = 0, duplicates = 0, crashes = 0;
    bool effects_exact = true, order_ok = true;
    for (int seed = 0; seed < 12; ++seed) {
        const Consumption r =
            simulate_consumption({.n_messages = 1500, .commit_every = 10, .p_crash = 0.003, .seed = seed});
        lost += r.lost, duplicates += r.duplicates, crashes += r.crashes;
        std::set<std::pair<int, i64>> effects;  // an idempotent sink: the same record again changes nothing
        for (const Processed& p : r.processed) effects.insert({p.partition, p.offset});
        effects_exact &= std::ssize(effects) == r.total;
        order_ok &= per_key_order_violations(r.processed) == 0;
    }
    checks.report("at-least-once: no message lost despite crashes", lost == 0 && crashes > 0,
                  f("12 runs x 1,500 messages, {} crashes, 0 lost", crashes));
    checks.report("... but duplicates happen (processed, not yet committed)", duplicates > 0,
                  f("{} duplicate deliveries", duplicates));
    checks.report("idempotent consumer (dedupe by partition+offset) => exactly-once effects", effects_exact);
    checks.report("per-key order preserved (keyed partitioning, first deliveries)", order_ok);

    int lost_at_most_once = 0;
    for (int seed = 0; seed < 12; ++seed) {
        const ConsumptionOptions o = {
            .n_messages = 1500, .p_crash = 0.003, .mode = Semantics::AtMostOnce, .seed = seed};
        lost_at_most_once += simulate_consumption(o).lost;
    }
    checks.report("negative control: at-most-once (commit before processing) loses messages", lost_at_most_once > 0,
                  f("{} messages never processed", lost_at_most_once));
    int violations = 0;
    for (int seed = 0; seed < 6; ++seed)
        violations += per_key_order_violations(
            simulate_consumption({.n_messages = 1500, .p_crash = 0, .keyed = false, .seed = seed}).processed);
    checks.report("negative control: keyless (random partition) breaks per-key order", violations > 0,
                  f("{} out-of-order first deliveries", violations));
}

void check_work_queue(Checks& checks) {
    checks.section("7. Work queue: visibility timeout, redelivery, DLQ");
    WorkQueue dlq, q(10, 3, &dlq);
    q.send("job", 0);
    const Received first = q.receive(0).at(0);
    const bool hidden = q.receive(5).empty();
    const Received second = q.receive(10).at(0);
    const bool stale = !q.delete_message(first.receipt);
    checks.report("in flight = invisible; redelivered after the timeout; stale receipt can't delete",
                  hidden && second.receive_count == 2 && stale && q.messages.size() == 1);
    q.receive(20);
    q.receive(30);
    checks.report("moved to the DLQ after exactly maxReceives=3 receives",
                  q.messages.empty() && dlq.bodies() == std::vector<std::string>{"job"});

    bool accounted = true, poison_ok = true;
    for (int seed = 0; seed < 10; ++seed) {
        const WorkerResult r = simulate_workers({.n_messages = 150, .p_crash = 0.15, .poison = {3, 77}, .seed = seed});
        std::set<i64> in_dlq, ended;  // message ids
        for (const std::string& body : r.dlq) in_dlq.insert(std::stoi(split(body, "-")[1]));
        ended = in_dlq;
        for (const auto& [id, times] : r.processed) ended.insert(id);
        accounted &= ended.size() == 150 && r.remaining == 0;
        poison_ok &= in_dlq.count(3) && in_dlq.count(77) && r.attempts.at(3) == 4;
    }
    checks.report("15% worker crashes: every message processed or dead-lettered, none lost", accounted,
                  "10 runs x 150 messages");
    checks.report("poison messages end in the DLQ after 4 attempts instead of looping forever", poison_ok);

    const auto overlaps = [](double timeout) {
        int n = 0;
        for (int seed = 0; seed < 5; ++seed) {
            const WorkerOptions o = {.visibility_timeout = timeout, .max_receives = 10, .p_crash = 0, .seed = seed};
            n += simulate_workers(o).overlaps;
        }
        return n;
    };
    const int short_timeout = overlaps(3), long_timeout = overlaps(30);
    checks.report("negative control: visibility timeout < job time => concurrent double processing",
                  short_timeout > 0 && long_timeout == 0,
                  f("3 s timeout: {} overlaps, 30 s timeout: {}", short_timeout, long_timeout));

    double worst = 0;
    for (const double h : {0.25, 0.5, 1.0}) {
        const double formula = 60 * 100 / (100 * h);  // backlog / spare capacity
        const double measured = simulate_backlog({.headroom = h}).drain_time.value_or(0);
        worst = std::max(worst, std::fabs(measured - formula) / formula);
    }
    checks.report("backlog drain time == backlog / (capacity - arrival rate)", worst < 0.05,
                  f("max relative error {:.1%} for 25/50/100% headroom", worst));
}

void check_outbox(Checks& checks) {
    checks.section("8. Dual write vs transactional outbox");
    const auto sum_of_runs = [](Publish mode, bool dedupe = true) {
        OutboxCounts sum;
        for (int seed = 0; seed < 10; ++seed) {
            const OutboxCounts c = simulate_outbox(mode, {.consumer_dedupe = dedupe, .seed = seed});
            sum.missing_events += c.missing_events, sum.phantom_events += c.phantom_events;
            sum.duplicate_events += c.duplicate_events, sum.wrong_effects += c.wrong_effects, sum.crashes += c.crashes;
        }
        return sum;
    };
    const int missing = sum_of_runs(Publish::DualWrite).missing_events;
    const int phantom = sum_of_runs(Publish::DualWritePublishFirst).phantom_events;
    checks.report("negative control: dual write (save, then publish) loses events", missing > 0,
                  f("{} orders never announced in 10 runs", missing));
    checks.report("negative control: dual write (publish, then save) emits phantom events", phantom > 0,
                  f("{} events for orders that don't exist", phantom));
    for (const Publish mode : {Publish::OutboxPoll, Publish::OutboxCdc}) {
        const OutboxCounts c = sum_of_runs(mode);
        checks.report(name(mode) + ": every committed order announced, no phantom events",
                      c.missing_events == 0 && c.phantom_events == 0,
                      f("10 runs, {} crashes, {} duplicate events", c.crashes, c.duplicate_events));
        if (mode == Publish::OutboxPoll)
            checks.report("inbox table => exactly-once effects despite duplicate events", c.wrong_effects == 0);
    }
    const int wrong = sum_of_runs(Publish::OutboxPoll, false).wrong_effects;
    checks.report("negative control: consumer without inbox applies duplicates twice", wrong > 0,
                  f("{} orders with stock reserved twice or more", wrong));
}

void check_transactions(Checks& checks) {
    checks.section("9. Kafka transactions (read-process-write)");
    int exact = 0, duplicates = 0;
    for (int seed = 0; seed < 10; ++seed) {
        exact += run_pipeline(true, {.seed = seed}).exact;
        duplicates += run_pipeline(false, {.seed = seed}).duplicates;
    }
    checks.report("transactional: read_committed output == input, once each, in order", exact == 10,
                  f("{}/10 runs with 5% crashes at every step", exact));
    checks.report("negative control: non-transactional consume-produce-commit duplicates", duplicates > 0,
                  f("{} duplicate output records in 10 runs", duplicates));
    const ZombieResult fenced = zombie_scenario(true), unfenced = zombie_scenario(false);
    checks.report("zombie fenced by epoch (shared transactional.id); without fencing it duplicates",
                  fenced.fenced && fenced.output.size() == 3 && unfenced.output.size() == 6);
    TxnLog log;
    log.append("a");
    log.append("b", TxnId{1, 0});
    log.append("c");
    const bool blocked = log.values() == std::vector<std::string>{"a"};
    log.write_marker({1, 0}, Control::Abort);
    checks.report("LSO blocks read_committed behind an open txn; aborted records never visible",
                  blocked && log.values() == std::vector<std::string>{"a", "c"});
}

void check_lag(Checks& checks) {
    checks.section("10. Consumer lag model");
    double worst = 0;
    for (const int consumers : {3, 4, 5}) {
        double growth = 0;  // messages/s: the sum over consumers of (what arrives - what it can process)
        for (int i = 0; i < consumers; ++i) {
            const int partitions = 12 / consumers + (i < 12 % consumers ? 1 : 0);
            growth += std::max(0, 1000 * partitions - 2500);
        }
        worst = std::max(worst, std::fabs(simulate_lag(consumers).lag.back() - growth * 60) / (growth * 60));
    }
    checks.report("lag growth == sum over consumers of (assigned rate - capacity)+", worst < 0.01,
                  f("max relative error {:.2%} for 3/4/5 consumers", worst));
    checks.report("consumers beyond the partition count add nothing",
                  simulate_lag(12).lag.back() == 0 && simulate_lag(16).lag.back() == 0);
}

void check_offset_tracker(Checks& checks) {
    checks.section("11. Offset tracker: parallel processing of one partition");
    Random rng(11);
    bool exact = true, bounded = true;
    int acks = 0;
    for (int trial = 0; trial < 300; ++trial) {
        const i64 start = rng.randrange(0, 1000), n = rng.randrange(1, 60);
        std::vector<i64> order(static_cast<std::size_t>(n));
        std::iota(order.begin(), order.end(), start);
        rng.shuffle(order);
        for (const i64 again : rng.sample(order, n / 3)) order.push_back(again);  // duplicates
        order.push_back(start - 1 - rng.randrange(5));                            // and a stale ack
        OffsetTracker tracker(start);
        std::set<i64> done;
        for (const i64 offset : order) {
            const i64 got = tracker.ack(offset);
            done.insert(offset);
            i64 brute = start;
            while (done.count(brute)) ++brute;
            exact &= got == brute && tracker.committed == brute;
            bounded &= tracker.acked == std::set<i64>(done.lower_bound(brute), done.end());
            ++acks;
        }
    }
    checks.report("commit point == lowest un-acked offset (brute force), any ack order", exact,
                  f("300 random orders, {:,} acks incl. duplicates and stale acks", acks));
    checks.report("acked set holds only offsets above the commit point", bounded);

    int lost = 0, duplicates = 0, crashes = 0, max_replay = 0, lost_naive = 0;
    bool order_ok = true;
    for (int seed = 0; seed < 20; ++seed) {
        const PoolResult r = simulate_parallel_partition({.p_crash = 0.02, .seed = seed});
        lost += r.lost, duplicates += r.duplicates, crashes += r.crashes;
        max_replay = std::max(max_replay, r.max_replay);
        order_ok &= r.order_ok;
        lost_naive +=
            simulate_parallel_partition({.p_crash = 0.02, .rule = CommitRule::HighestAcked, .seed = seed}).lost;
    }
    checks.report("commit lowest incomplete: crashes lose nothing, per-key order holds", lost == 0 && order_ok,
                  f("20 runs x 400 records, {} crashes, {:,} duplicates", crashes, duplicates));
    checks.report("replay after a crash is bounded by the fetch window (32)", max_replay < 32,
                  f("largest replay {} records", max_replay));
    checks.report("negative control: committing the highest acked offset loses records", lost_naive > 0,
                  f("{:,} records never processed in 20 runs", lost_naive));
    const double alone = simulate_parallel_partition({.n_workers = 1, .p_crash = 0}).time;
    const double pool = simulate_parallel_partition({.n_workers = 8, .p_crash = 0}).time;
    checks.report("8 workers on one partition beat one consumer by > 4x", alone / pool > 4,
                  f("{:.0f} vs {:.0f} time units, {:.1f}x", alone, pool, alone / pool));
}

}  // namespace

int main() {
    Checks checks("Messaging");
    check_partitioning(checks);
    check_log(checks);
    check_idempotent_producer(checks);
    check_replication(checks);
    check_consumer_groups(checks);
    check_delivery(checks);
    check_work_queue(checks);
    check_outbox(checks);
    check_transactions(checks);
    check_lag(checks);
    check_offset_tracker(checks);
    return checks.finish();
}
