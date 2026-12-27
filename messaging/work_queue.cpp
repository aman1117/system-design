/// The work queue (work_queue.hpp) at work: a message that is lent, comes back and ends in the DLQ;
/// workers that crash; the backlog after an outage; and a worker pool on one log partition.
///
///     ./run messaging/work_queue
#include "messaging/work_queue.hpp"

using namespace messaging;

/// [('job', 2), ...]: the body and the receive count of each message.
std::string shown(const std::vector<Received>& got) {
    std::vector<std::pair<std::string, int>> out;
    for (const Received& r : got) out.push_back({r.body, r.receive_count});
    return repr(out);
}

int main() {
    WorkQueue dlq, q(30, 3, &dlq);
    q.send("resize photo 17", 0);
    q.send("send welcome email", 0, 10);
    print("t=0  receive -> {}", shown(q.receive(0, 10)));
    print("t=5  receive -> {} (the photo is in flight, the email is delayed)", shown(q.receive(5, 10)));
    const std::vector<Received> got = q.receive(31, 10);
    print("t=31 receive -> {} (visibility timeout expired: redelivered)", shown(got));
    const Received& email = got[0].body.starts_with("send") ? got[0] : got[1];
    print("     delete email -> {}", q.delete_message(email.receipt));
    for (const int t : {62, 93, 124}) print("t={} receive -> {}", t, shown(q.receive(t, 10)));
    print("     DLQ now holds: {}", dlq.bodies());

    print("\n200 jobs, 4 workers, 10% crash mid-job, poison messages 7 and 42, maxReceives 4:");
    WorkerResult r = simulate_workers({.poison = {7, 42}, .seed = 1});
    std::sort(r.dlq.begin(), r.dlq.end());
    const auto more_than_once = [](const std::map<i64, int>& count) {
        return std::count_if(count.begin(), count.end(), [](const auto& c) { return c.second > 1; });
    };
    print("  processed {}, DLQ {}, remaining {}, messages worked on more than once: {}, processed twice: {}",
          r.processed.size(), r.dlq, r.remaining, more_than_once(r.attempts), more_than_once(r.processed));
    for (const double timeout : {3.0, 30.0})
        print("  visibility timeout {:4.0f} s with ~5 s jobs: {} concurrent double-processing events", timeout,
              simulate_workers({.visibility_timeout = timeout, .max_receives = 10, .p_crash = 0, .seed = 2}).overlaps);

    print("\nBacklog after a 60 s outage at 100 msg/s (FIFO):");
    for (const double h : {0.1, 0.25, 0.5, 1.0}) {
        const BacklogResult b = simulate_backlog({.headroom = h});
        print("  headroom {:4.0%}: drained after {} s, {:.0%} served within 30 s", h, *b.drain_time, b.within_sla);
    }

    print("\nOne partition, 400 records, 16 keys, a pool with one record in flight per key:");
    const double alone = simulate_parallel_partition({.n_workers = 1, .p_crash = 0}).time;
    for (const int workers : {4, 8, 16}) {
        const double t = simulate_parallel_partition({.n_workers = workers, .p_crash = 0}).time;
        print("  {:2} workers, window 32: {:6.1f} time units vs {:.1f} sequential ({:.1f}x)", workers, t, alone,
              alone / t);
    }
    OffsetTracker tracker(100);
    const i64 a = tracker.ack(102), b = tracker.ack(101), c = tracker.ack(100);
    print("  OffsetTracker(100): ack 102 -> {}  ack 101 -> {}  ack 100 -> {}  (acked set now {} )", a, b, c,
          std::vector<i64>(tracker.acked.begin(), tracker.acked.end()));
    for (const CommitRule rule : {CommitRule::LowestIncomplete, CommitRule::HighestAcked}) {
        const PoolResult p = simulate_parallel_partition({.p_crash = 0.02, .rule = rule, .seed = 3});
        print("  2% crash after each record, commit {:17}: {} crashes, lost {}, duplicates {}, largest replay {}",
              name(rule), p.crashes, p.lost, p.duplicates, p.max_replay);
    }
}
