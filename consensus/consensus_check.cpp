/// Correctness checks for everything in consensus/: each mechanism against an invariant, a
/// brute-force oracle or a closed form, over many seeded random trials, plus negative controls that
/// break one rule on purpose and show the same test catching it.
///
///   1. Raft safety under fire: 300 random runs (3 or 5 servers, partitions, isolated leaders,
///      crashes/restarts, 0-10% message loss, duplicates, stragglers that reorder, snapshots on half
///      the runs, three read paths): Election Safety, Log Matching, Leader Completeness, State
///      Machine Safety, converged replicas
///   2. Raft liveness: once the network heals, a leader commits within a bounded time
///   3. Client histories through Raft are linearizable (per the checker of section 5)
///   4. Negative controls for Raft: no election restriction, the Figure 8 commit rule broken,
///      votedFor not persisted, reads served locally by the leader
///   5. The linearizability checker == brute force on random histories; it rejects the classic
///      anomalies
///   6. Locks: lease + fencing tokens are safe under GC pauses; no fencing (or fencing writes only)
///      loses acknowledged updates
///   7. Two-phase commit: atomic under random coordinator/participant crashes; blocking when the
///      coordinator dies; two classic bugs break atomicity
///   8. Commit latency: the closed form (RTT to the majority-th closest replica) == simulation, also
///      when the leader's disk is slow
///
///     ./run consensus/consensus_check
///     ./run consensus/consensus_check --seeds 30000      (100 times as many random Raft runs)
#include "common/args.hpp"
#include "common/check.hpp"
#include "consensus/linearizability.hpp"
#include "consensus/lock.hpp"
#include "consensus/quorum_latency.hpp"
#include "consensus/raft.hpp"
#include "consensus/two_pc.hpp"

using namespace consensus;

namespace {

/// Seeds cycle through cluster sizes, read paths and snapshots.
FuzzOptions fuzz_config(int seed) {
    const ReadMode mode =
        std::vector{ReadMode::Log, ReadMode::ReadIndex, ReadMode::Lease}[static_cast<std::size_t>(seed % 3)];
    return {.n = seed % 2 ? 3 : 5,
            .raft = {.snapshot_every = seed % 4 < 2 ? 20 : 0, .read_mode = mode},
            .fault_ms = 1500.0};
}
/// The same cluster sizes with one rule changed.
FuzzOptions fuzz_config(int seed, const RaftConfig& raft) {
    return {.n = seed % 2 ? 3 : 5, .raft = raft, .fault_ms = 1500.0};
}

/// Which safety property of the paper a violation breaks.
std::string property(const std::string& violation) {
    for (const char* p : {"Election Safety", "Leader Completeness", "Log Matching"})
        if (violation.starts_with(p)) return p;
    return "State Machine Safety";  // two entries committed/applied at one index, or overwritten
}

void check_raft_fuzz(Checks& checks, int n_seeds) {
    checks.section(f("1-3. Raft under partitions, crashes, loss and reordering ({} seeds)", n_seeds));
    std::map<std::string, i64> broken;
    FuzzResult sum;
    i64 ops = 0, open_ops = 0, max_states = 0;
    int nonlinear = 0, converged = 0;
    std::vector<double> live;
    for (int seed = 0; seed < n_seeds; ++seed) {
        const FuzzResult r = fuzz_run(seed, fuzz_config(seed));
        for (const std::string& v : r.violations) ++broken[property(v)];
        sum.net.sent += r.net.sent, sum.net.dropped += r.net.dropped, sum.net.duplicated += r.net.duplicated;
        sum.terms += r.terms, sum.crashes += r.crashes, sum.partitions += r.partitions;
        sum.snapshots += r.snapshots, sum.committed += r.committed;
        converged += r.converged;
        if (r.liveness_ms) live.push_back(*r.liveness_ms);
        const Verdict v = check_history(r.history);
        nonlinear += !v.ok;
        ops += std::ssize(r.history);
        for (const Op& o : r.history) open_ops += !o.response;
        max_states = std::max(max_states, v.states_explored);
    }
    print("     faults injected: {} partitions, {} crashes, {:,} of {:,} messages lost, {:,} duplicated; "
          "{} snapshots installed",
          sum.partitions, sum.crashes, sum.net.dropped, sum.net.sent, sum.net.duplicated, sum.snapshots);
    checks.report("Election Safety: at most one leader per term", broken["Election Safety"] == 0,
                  f("{} violations over {:,} terms", broken["Election Safety"], sum.terms));
    checks.report("Log Matching: same index+term => identical prefixes", broken["Log Matching"] == 0,
                  f("{} violations, all server pairs, end of every run", broken["Log Matching"]));
    checks.report("Leader Completeness: new leaders hold every committed entry", broken["Leader Completeness"] == 0,
                  f("{} violations at every election", broken["Leader Completeness"]));
    checks.report("State Machine Safety: one command per index, committed entries never overwritten",
                  broken["State Machine Safety"] == 0,
                  f("{} violations, {:,} entries committed", broken["State Machine Safety"], sum.committed));
    checks.report("replicas converge to identical state machines after healing", converged == n_seeds,
                  f("{}/{} runs", converged, n_seeds));

    std::sort(live.begin(), live.end());
    const double median = live.empty() ? INF : live[live.size() / 2], slowest = live.empty() ? INF : live.back();
    checks.report("liveness: a leader commits within 1,500 ms of the network healing",
                  std::ssize(live) == n_seeds && slowest <= 1500.0,
                  f("{}/{} runs; median {:.0f} ms, max {:.0f} ms", live.size(), n_seeds, median, slowest));
    checks.report(
        "client histories through Raft are linearizable (log, ReadIndex, lease reads)", nonlinear == 0,
        f("{} violations; {:,} ops, {} never answered; max {:,} search states", nonlinear, ops, open_ops, max_states));
}

void check_raft_negative(Checks& checks) {
    checks.section("4. Negative controls: remove one rule, watch safety break");
    int hit = 0;
    std::string example;
    for (int seed = 0; seed < 100; ++seed) {
        const FuzzResult r = fuzz_run(seed, fuzz_config(seed, {.election_restriction = false}));
        if (r.violations.empty()) continue;
        ++hit;
        if (example.empty()) example = r.violations[0];
    }
    checks.report("without the election restriction, safety is violated", hit > 0,
                  f("{}/100 runs, e.g. '{}'", hit, example));

    std::vector<std::string> good = figure8_scenario(true), bad = figure8_scenario(false);
    const auto lost =
        std::find_if(bad.begin(), bad.end(), [](const std::string& v) { return v.starts_with("State Machine"); });
    checks.report("Figure 8: committing an old-term entry by counting replicas loses it",
                  good.empty() && lost != bad.end(),
                  f("correct rule: {} violations; broken rule: {}, incl. '{}'", good.size(), bad.size(),
                    lost != bad.end() ? *lost : ""));

    good = forgotten_vote_scenario(true), bad = forgotten_vote_scenario(false);
    checks.report("votedFor must survive a restart", good.empty() && !bad.empty(),
                  f("persisted: {} violations; forgotten: '{}'", good.size(), bad.empty() ? "" : bad[0]));

    hit = 0, example.clear();
    for (int seed = 0; seed < 100; ++seed) {
        const FuzzResult r = fuzz_run(seed, fuzz_config(seed, {.read_mode = ReadMode::Local}));
        const Verdict v = check_history(r.history);
        if (v.ok) continue;
        ++hit;
        if (example.empty()) example = v.explanation;
    }
    checks.report("a leader answering reads from local state is NOT linearizable", hit > 0,
                  f("{}/100 runs; {}", hit, utf8_prefix(example, 90)));
}

void check_linearizability_checker(Checks& checks) {
    checks.section("5. The linearizability checker");
    Random rng(42);
    const int total = 1500;
    int agree = 0, linearizable = 0;
    for (int i = 0; i < total; ++i) {
        const int n_ops = static_cast<int>(rng.randint(3, 7));
        const std::vector<Op> h = random_history(rng, {.n_ops = n_ops});
        const bool truth = brute_force(h);
        agree += check_history(h).ok == truth;
        linearizable += truth;
    }
    checks.report("checker == brute-force definition on random histories", agree == total,
                  f("{}/{} agree; {} linearizable, {} not", agree, total, linearizable, total - linearizable));
    const auto accepted = [](const std::vector<Example>& examples) {
        return std::count_if(examples.begin(), examples.end(),
                             [](const Example& e) { return check_history(e.ops).ok; });
    };
    const std::vector<Example> bad = known_bad_histories(), good = known_good_histories();
    checks.report("rejects the classic anomalies (stale read, time travel, double CAS, ...)", accepted(bad) == 0,
                  f("{}/{} rejected", std::ssize(bad) - accepted(bad), bad.size()));
    checks.report("accepts concurrent and unanswered operations correctly", accepted(good) == std::ssize(good),
                  f("{}/{} accepted", accepted(good), good.size()));
}

void check_locks(Checks& checks) {
    checks.section("6. Leases and fencing tokens (4 workers, lease 1,000 ms, 10% of steps pause up to 1,500 ms)");
    const auto run = [](Fencing fencing) {
        LockStats sum;
        for (int seed = 0; seed < 6; ++seed) {
            const LockStats s = simulate(fencing, 1500.0, {.seed = seed, .pause_prob = 0.1, .duration = 40'000.0});
            sum.lost += s.lost, sum.acked += s.acked, sum.fenced += s.fenced;
        }
        return sum;
    };
    const auto story_ends = [](const std::string& word, Fencing fencing, bool new_holder_pauses) {
        return contains(gc_pause_story(fencing, new_holder_pauses).back(), word);
    };
    const LockStats none = run(Fencing::None), writes = run(Fencing::Writes), all = run(Fencing::All);
    checks.report("lease without fencing: a paused holder overwrites the new holder",
                  none.lost > 0 && story_ends("LOST", Fencing::None, false),
                  f("{} of {} acknowledged increments lost", none.lost, none.acked));
    checks.report("fencing only the writes is not enough (read, pause, write before the new holder)",
                  writes.lost > 0 && story_ends("LOST", Fencing::Writes, true),
                  f("{} of {} lost, {} rejected", writes.lost, writes.acked, writes.fenced));
    checks.report(
        "fencing tokens on every access: no lost update",
        all.lost == 0 && story_ends("correct", Fencing::All, false) && story_ends("correct", Fencing::All, true),
        f("{} of {} lost; {} stale operations rejected", all.lost, all.acked, all.fenced));
}

void check_two_pc(Checks& checks) {
    checks.section("7. Two-phase commit (3 participants, random crashes, 10% NO votes)");
    int mixed = 0, invalid = 0, undecided = 0, commits = 0, impatient = 0, early = 0;
    for (int seed = 0; seed < 1500; ++seed) {
        const TransactionResult r = run_transaction(seed);
        mixed += !r.atomic, invalid += !r.valid, undecided += r.undecided;
        commits += std::count(r.states.begin(), r.states.end(), "commit") == 3;
        impatient += !run_transaction(seed, {.impatient = true}).atomic;
        early += !run_transaction(seed, {.log_before_send = false}).atomic;
    }
    checks.report(
        "atomicity: never some commit and some abort", mixed == 0 && invalid == 0,
        f("1,500 transactions, {} committed, {} mixed, {} commits despite a NO vote", commits, mixed, invalid));
    checks.report("every participant eventually decides (the coordinator recovers from its log)", undecided == 0,
                  f("{} undecided at the end", undecided));
    const double blocked = blocking_demo(CrashPoint::BeforeDecision, 1000.0, true).lock_hold_ms;
    const double alone = blocking_demo(CrashPoint::AfterFirstSend, 1000.0, false).lock_hold_ms;
    const double helped = blocking_demo(CrashPoint::AfterFirstSend, 1000.0, true).lock_hold_ms;
    checks.report("blocking: prepared participants hold locks for the coordinator's whole downtime",
                  blocked >= 1000.0 && alone >= 1000.0,
                  f("down 1,000 ms -> locks held {:.0f} ms even with cooperative termination", blocked));
    checks.report("cooperative termination helps only if a peer knows the outcome", helped < 200.0,
                  f("one peer got COMMIT: {:.0f} ms -> {:.0f} ms", alone, helped));
    checks.report("BUG: a prepared participant that times out and aborts breaks atomicity", impatient > 0,
                  f("{}/1,500 transactions mixed", impatient));
    checks.report("BUG: sending COMMIT before forcing it to the log breaks atomicity", early > 0,
                  f("{}/1,500 transactions mixed", early));
}

void check_quorum_latency(Checks& checks) {
    checks.section("8. Commit latency = RTT to the majority-th closest replica (+ fsync)");
    std::vector<double> equal_disks, slow_leader;  // |formula - simulation|
    const auto error = [](const Names& replicas, double fsync, double leader_fsync) {
        return std::abs(commit_latency(replicas, fsync, leader_fsync) -
                        simulate_commit_latency(replicas, fsync, leader_fsync));
    };
    for (const auto& [name, replicas] : placements())
        for (std::size_t i = 0; i < replicas.size(); ++i) {
            const Names order = led_by(i, replicas);
            for (const double fsync : {0.0, 2.0}) equal_disks.push_back(error(order, fsync, fsync));
            slow_leader.push_back(error(order, 2.0, 500.0));
        }
    const double worst = *std::max_element(equal_disks.begin(), equal_disks.end());
    checks.report("closed form == raft.hpp simulation for every placement and leader", worst < 1e-6,
                  f("{} cases, max difference {:.1e} ms", equal_disks.size(), worst));
    const double worst_slow = *std::max_element(slow_leader.begin(), slow_leader.end());
    checks.report("a leader with a slow disk (500 ms) does not hold a write back: its followers are a majority",
                  worst_slow < 1e-6, f("{} cases, max difference {:.1e} ms", slow_leader.size(), worst_slow));
}

}  // namespace

int main(int argc, char** argv) {
    Args args(argc, argv, "Check Raft, the linearizability checker, fencing, 2PC and the commit-latency formula.");
    const int n_seeds = static_cast<int>(args.integer("--seeds", 300, "random Raft runs in sections 1-3"));
    args.done();
    Checks checks("Consensus");
    check_raft_fuzz(checks, n_seeds);
    check_raft_negative(checks);
    check_linearizability_checker(checks);
    check_locks(checks);
    check_two_pc(checks);
    check_quorum_latency(checks);
    return checks.finish();
}
