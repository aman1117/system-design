/// One leader, three followers: how far they lag, how many acknowledged writes a failover loses in
/// each replication mode, and how an LSN token removes stale reads (leader_follower.hpp).
///
///     ./run replication/leader_follower
#include "replication/leader_follower.hpp"

using namespace replication;

const double INF = std::numeric_limits<double>::infinity();

/// The value that a share q of the sorted data stays below.
double quantile(const std::vector<double>& sorted, double q) {
    return sorted[static_cast<std::size_t>(static_cast<double>(sorted.size()) * q)];
}

int main() {
    print("Async replication, 3 followers, 1 write/ms, follower 0 applies 2.5x slower\n");
    const Run run = simulate({.n_writes = 20000, .slow_follower = 2.5, .seed = 1});
    for (int f = 0; f < 3; ++f) {
        std::vector<double> lag = lag_samples(run, f);
        std::sort(lag.begin(), lag.end());
        print("  follower {}: lag p50 {:6.2f} ms   p99 {:6.2f} ms   max {:6.2f} ms", f, quantile(lag, 0.5),
              quantile(lag, 0.99), lag.back());
    }

    print("\nFailover: the leader-follower link stalls at t = 9 s; at t = 10 s the leader is");
    print("declared dead and the most up-to-date follower promoted. Acked writes lost, by mode:");
    struct Setting {
        std::string name;
        Mode mode;
        double timeout_ms;
    };
    for (const Setting& s : std::vector<Setting>{{"async", Mode::Async, INF},
                                                 {"semisync (timeout 10,000 ms)", Mode::SemiSync, 10'000},
                                                 {"semisync (timeout 200 ms)", Mode::SemiSync, 200},
                                                 {"sync", Mode::Sync, INF}}) {
        const Run r = simulate({.n_writes = 20000,
                                .mode = s.mode,
                                .slow_follower = 2.5,
                                .seed = 1,
                                .stall = Stall{9000, 10000},
                                .semisync_timeout_ms = s.timeout_ms});
        const auto [lost, acked] = failover(r, 10'000);
        std::vector<double> latency;  // of the writes before the stall
        for (std::size_t i = 0; i < r.ack.size(); ++i)
            if (r.commit[i] < 9000) latency.push_back(r.ack[i] - r.commit[i]);
        std::sort(latency.begin(), latency.end());
        print("  {:>28}: lost {:>4} of {:,} acked   normal ack latency p50 {:.2f} ms, p99 {:.2f} ms", s.name, lost,
              acked, quantile(latency, 0.5), quantile(latency, 0.99));
    }
    const Run r = simulate({.n_writes = 20000,
                            .mode = Mode::SemiSync,
                            .slow_follower = 2.5,
                            .seed = 1,
                            .stall = Stall{9000, 10000, {1, 2}}});
    std::vector<i64> lost;
    for (int seed = 0; seed < 6; ++seed) lost.push_back(failover(r, 10'000, Promote::Random, seed).lost);
    print("  semisync, only the remote followers 1 and 2 stall, promote a RANDOM follower:");
    print("    lost per failover over 6 tries: {} (most up-to-date: {})", lost, failover(r, 10'000).lost);

    print("\nRead-your-writes, read 5 ms after the ack:");
    const StaleReads plain = read_your_writes(run, 5.0), token = read_your_writes(run, 5.0, true);
    print("  random follower: {:.1%} stale   LSN token: {:.1%} stale, {:.1%} of reads sent to the leader", plain.stale,
          token.stale, token.to_leader);
}
