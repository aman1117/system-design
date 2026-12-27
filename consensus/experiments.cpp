/// Every table behind the README's sections 3, 4, 5 and 10 (experiments.hpp): elections against the
/// timeout spread, commit latency against cluster size, throughput against batch size, a partition,
/// and a stale read.
///
///     ./run consensus/experiments
#include "consensus/experiments.hpp"

using namespace consensus;

int main() {
    print("Election time after a leader crash (5 servers, one-way delay 1-5 ms, 200 trials)");
    print("  {:>14s} {:>8s} {:>8s} {:>8s} {:>11s} {:>12s} {:>18s}", "timeout (ms)", "median", "p99", "max",
          "mean terms", "split votes", "no leader in 10 s");
    const std::vector<Range> timeouts = {{150, 150}, {150, 151}, {150, 155}, {150, 175}, {150, 200},
                                         {150, 300}, {12, 24},   {25, 50},   {50, 100},  {100, 200}};
    std::vector<std::string> all_trials;  // medians of the settings where some trials had to be left out
    for (const Range& timeout : timeouts) {
        const Elections e = election_times(timeout);
        const std::string setting = f("({:.0f}, {:.0f})", timeout.lo, timeout.hi);
        print("  {:>14s} {:8.0f} {:8.0f} {:8.0f} {:11.2f} {:11.0%} {:18d}", setting, rank_percentile(e.times, 50),
              rank_percentile(e.times, 99), rank_percentile(e.times, 100), e.mean_terms(), e.split(), e.unresolved);
        if (e.unresolved == 0) continue;
        const double median = rank_percentile(e.capped_times(10'000.0), 50);
        all_trials.push_back(setting + (median < 10'000.0 ? f(" {:,.0f} ms", median) : " > 10 s"));
    }

    print("\nCommit latency, client next to the leader (300 sequential writes)");
    print("  {:>7s} {:>10s} {:>7s} {:>7s} {:>17s} {:>7s}", "servers", "median RTT", "p50", "p99", "wait-for-all p50",
          "p99");
    for (const double rtt : {1.0, 10.0, 50.0})
        for (const int n : {3, 5, 7, 9}) {
            const std::vector<double> raft = commit_latencies(n, rtt), all = wait_for_k_latencies(n, rtt, n - 1);
            print("  {:7d} {:8.0f} ms {:7.2f} {:7.2f} {:17.2f} {:7.2f}", n, rtt, rank_percentile(raft, 50),
                  rank_percentile(raft, 99), rank_percentile(all, 50), rank_percentile(all, 99));
        }

    print("\nThroughput while draining a backlog (RTT 0.5 ms, fsync 1 ms, 1 Gb/s leader uplink)");
    print("  {:>6s} {:>12s} {:>12s} {:>12s}", "batch", "n=3", "n=5", "n=7");
    for (const int batch : {1, 4, 16, 64, 256, 1024, 4096})
        print("  {:6d} {:10,.0f}/s {:10,.0f}/s {:10,.0f}/s", batch, drain_throughput(3, batch),
              drain_throughput(5, batch), drain_throughput(7, batch));

    const PartitionTimeline tl = partition_timeline();
    const auto mean_rate = [&](const std::vector<double>& rate, double t0, double t1) {
        return average(std::vector<double>(rate.begin() + static_cast<int>(t0 / tl.bin_ms),
                                           rate.begin() + static_cast<int>(t1 / tl.bin_ms)));
    };
    print("\nPartition: leader {} + 1 follower cut off at {:.0f} ms, healed at {:.0f} ms. Successful writes/s:",
          tl.minority[0], tl.t_cut, tl.t_heal);
    for (const auto& [side, rate] : {std::pair("minority", tl.minority_rate), std::pair("majority", tl.majority_rate)})
        print("  {:9s} before {:6.0f}   during {:6.0f}   after {:6.0f}", side, mean_rate(rate, 300, 1000),
              mean_rate(rate, 1500, 3000), mean_rate(rate, 3500, 4500));
    print("  leaders by term: {}", tl.leaders);

    if (const auto found = find_stale_read())
        print("\nUnsafe local reads: seed {} is not linearizable: {}", found->seed, found->verdict.explanation);

    print("\nThree details behind these tables");
    print("  1. Median election time when a trial without a leader counts as > 10 s: {}", join(all_trials, ", "));
    print(
        "  2. Commit latency with 100 ms between writes, so that no follower is still busy (RTT 10 ms, 3,000 writes):");
    for (const int n : {3, 5, 7, 9}) {
        const std::vector<double> raft = commit_latencies(n, 10.0, {.writes = 3000, .gap = 100.0});
        print("     {} servers: p50 {:.2f} ms, p99 {:.2f} ms", n, rank_percentile(raft, 50), rank_percentile(raft, 99));
    }
    print("  3. Throughput at batch 4,096 with a 4x longer backlog, next to what the uplink can carry:");
    for (const int n : {3, 7})
        print("     {} servers: {:,.0f}/s, uplink {:,.0f}/s", n, drain_throughput(n, 4096, {.backlog = 80 * 4096}),
              uplink_cap(n));
}
