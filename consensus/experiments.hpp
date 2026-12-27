#pragma once
/// @file
/// Measurements on the from-scratch implementations, used for the README's numbers and by
/// make_figures.cpp: how long elections take and why timeouts are randomized, what a commit costs
/// as clusters grow and replicas move apart, how batching buys throughput, what a partition does
/// to clients on each side, and the anomaly an unsafe read produces.
///
/// Every number comes from simulated time in raft.hpp (deterministic seeds), not wall-clock.
/// experiments.cpp prints every table.

#include <algorithm>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"
#include "consensus/linearizability.hpp"
#include "consensus/raft.hpp"

namespace consensus {

/// The value at position p% of the sorted data: always one of the measured values (lab::percentile
/// interpolates between two of them).
inline double rank_percentile(std::vector<double> xs, double p) {
    std::sort(xs.begin(), xs.end());
    return xs[std::min(xs.size() - 1, static_cast<std::size_t>(p / 100.0 * static_cast<double>(xs.size())))];
}

// ---------------------------------------------------------------- elections

struct ElectionTrial {
    std::optional<double> ms;  ///< from the crash to a new leader; empty: none within the limit
    i64 terms = 0;             ///< how many terms it took (so far)
};
/// Crash a steady leader and wait for the next one.
inline ElectionTrial election_trial(i64 seed, Range timeout, int n = 5, Range delay = {1.0, 5.0},
                                    double limit = 10'000.0) {
    const double heartbeat = std::min(50.0, timeout.lo / 3);
    Cluster cl({.n = n, .seed = seed, .raft = {.heartbeat = heartbeat}, .net = {.delay = delay}});
    cl.run(30'000.0, [&] { return cl.stable_leader() != nullptr; });
    cl.cfg.election_timeout = timeout;  // the timeouts under test, from now on
    cl.run(2 * std::max(heartbeat, timeout.hi) + Random(seed).uniform(0, heartbeat));
    const std::string old_leader = cl.leader()->id;
    const i64 old_term = cl.leader()->current_term;
    cl.crash(old_leader);
    const double t0 = cl.sim.now;
    const auto new_leader = [&] { return cl.leader() && cl.leader()->current_term > old_term; };
    if (cl.run(limit, new_leader)) return {cl.sim.now - t0, cl.leader()->current_term - old_term};
    i64 last_term = 0;
    for (const RaftNode& nd : cl.nodes) last_term = std::max(last_term, nd.current_term);
    return {{}, last_term - old_term};
}

struct Elections {
    std::vector<double> times;  ///< of the trials that elected a leader
    std::vector<double> terms;  ///< used by every trial
    int unresolved = 0;         ///< trials without a leader within the limit

    /// One time per trial, with `limit` in place of the unresolved ones: leaving the slowest trials out
    /// would make a bad setting look good.
    std::vector<double> capped_times(double limit) const {
        std::vector<double> all = times;
        all.insert(all.end(), static_cast<std::size_t>(unresolved), limit);
        return all;
    }
    /// Fraction of the trials that needed more than one term (a split vote).
    double split() const {
        return static_cast<double>(std::count_if(terms.begin(), terms.end(), [](double t) { return t > 1; })) /
               static_cast<double>(terms.size());
    }
    double mean_terms() const { return average(terms); }
};
inline Elections election_times(Range timeout, int trials = 200) {
    Elections e;
    for (int s = 0; s < trials; ++s) {
        const ElectionTrial t = election_trial(1000 + s, timeout);
        e.terms.push_back(static_cast<double>(t.terms));
        if (t.ms) e.times.push_back(*t.ms);
        else ++e.unresolved;
    }
    return e;
}

// ---------------------------------------------------------------- commit latency

/// A cluster that S1 leads for ever, with nothing in flight.
inline std::unique_ptr<Cluster> idle_cluster(int n, RaftConfig raft, NetworkConfig net) {
    raft.election_timeout = {1e9, 1e9};
    raft.heartbeat = 1e8;
    auto cl = std::make_unique<Cluster>(ClusterConfig{.n = n, .raft = raft, .net = std::move(net)});
    cl->node("S1").start_election();
    cl->run(5'000.0);
    return cl;
}

struct WriteOptions {
    int writes = 300;
    double gap = 0;  ///< ms between an answer and the next write
    double sigma = 0.5;
    i64 seed = 0;
};
/// Sequential writes from a client next to the leader. One-way delays are lognormal (their logarithm
/// follows a bell curve, so they are never negative and sometimes much longer than usual) with
/// median rtt/2, so a round trip has a median of about rtt (a little more).
///
/// With gap = 0 a write also waits for followers that are still busy with the previous one, because
/// the leader keeps one RPC in flight per follower.
inline std::vector<double> commit_latencies(int n, double rtt, const WriteOptions& o = {}) {
    const auto delay = [&](const std::string& src, const std::string& dst, Random& rng) {
        const bool servers = src[0] == 'S' && dst[0] == 'S';
        return servers ? rtt / 2 * rng.lognormvariate(0.0, o.sigma) : 0.0;
    };
    const auto cl = idle_cluster(n, {}, {.delay_fn = delay});
    cl->net.rng = Random(o.seed);
    Probe probe(*cl);
    std::vector<double> out;
    for (int i = 0; i < o.writes; ++i) {
        const double t0 = cl->sim.now;
        probe.submit("S1", {Kind::Put, "k", i});
        cl->run(10'000.0, [&] { return std::ssize(probe.replies) > i; });
        out.push_back(cl->sim.now - t0);
        if (o.gap > 0) cl->run(o.gap);
    }
    return out;
}

/// Monte Carlo of the same delay model: time until k of the n-1 followers answered.
inline std::vector<double> wait_for_k_latencies(int n, double rtt, int k, int samples = 4000, double sigma = 0.5,
                                                i64 seed = 1) {
    Random rng(seed);
    std::vector<double> out;
    for (int i = 0; i < samples; ++i) {
        std::vector<double> rtts;
        for (int f = 1; f < n; ++f)
            rtts.push_back(rtt / 2 * (rng.lognormvariate(0, sigma) + rng.lognormvariate(0, sigma)));
        std::sort(rtts.begin(), rtts.end());
        out.push_back(rtts[static_cast<std::size_t>(k - 1)]);
    }
    return out;
}

// ---------------------------------------------------------------- throughput

struct DrainOptions {
    double rtt = 0.5, fsync = 1.0;  ///< ms, inside one data center
    double bandwidth = 125'000.0;   ///< the leader's uplink in bytes per ms: 1 Gb/s
    int backlog = 0;                ///< entries to commit; 0 = 20 batches, at least 1,500 entries
};
/// Commits per second while the leader drains a backlog, with at most `batch` entries per
/// AppendEntries, one RPC in flight per follower, a disk fsync per append, and an uplink shared by
/// all followers.
inline double drain_throughput(int n, int batch, const DrainOptions& o = {}) {
    const int backlog = o.backlog ? o.backlog : std::max(1500, 20 * batch);
    const auto delay = [&](const std::string&, const std::string&, Random&) { return o.rtt / 2; };
    const auto cl =
        idle_cluster(n, {.max_batch = batch, .fsync = o.fsync}, {.delay_fn = delay, .bandwidth = o.bandwidth});
    RaftNode& lead = cl->node("S1");
    const double t0 = cl->sim.now;
    i64 last = 0;
    for (int i = 0; i < backlog; ++i) last = lead.propose({"bench", i + 1, {Kind::Put, "k", i}});
    cl->run(1e7, [&] { return lead.commit_index >= last; });
    return backlog / (cl->sim.now - t0) * 1000.0;
}
/// Entries per second that fit through the leader's uplink: it sends each one to n - 1 followers.
inline double uplink_cap(int n, const DrainOptions& o = {}) { return o.bandwidth / (ENTRY_BYTES * (n - 1)) * 1000.0; }

// ---------------------------------------------------------------- partitions

struct PartitionTimeline {
    double t_cut = 1000.0, t_heal = 3000.0, t_end = 4500.0, bin_ms = 100.0;
    Names minority, majority;                          ///< servers on each side; minority[0] is the old leader
    std::vector<double> minority_rate, majority_rate;  ///< successful writes/s of each side's clients, per bin
    Dict<i64, std::string> leaders;                    ///< by term
    Dict<i64, double> elected_at;
};
/// 5 servers; at t_cut the leader and one follower are cut off together with two clients; three
/// servers with two other clients form the majority. Clients only write, start on the servers of
/// their side, follow redirects, and give up on an operation after 300 ms.
inline PartitionTimeline partition_timeline(i64 seed = 4) {
    PartitionTimeline tl;
    Cluster cl({.seed = seed, .net = {.delay = {1.0, 5.0}}});
    cl.run(tl.t_cut, [&] { return cl.stable_leader() != nullptr; });
    const std::string lead = cl.leader()->id;
    tl.majority = cl.ids;
    std::erase(tl.majority, lead);
    tl.minority = {lead, tl.majority.front()};
    tl.majority.erase(tl.majority.begin());

    ClientConfig writer{.retry = 50.0, .deadline = 300.0, .think = {0.0, 5.0}, .gets = 0, .puts = 1};
    std::deque<Client> minority_clients, majority_clients;
    writer.servers = tl.minority;
    for (int i = 0; i < 2; ++i)
        minority_clients.emplace_back("m" + std::to_string(i), cl, Random(seed * 10 + i), writer);
    writer.servers = tl.majority;
    for (int i = 0; i < 2; ++i)
        majority_clients.emplace_back("M" + std::to_string(i), cl, Random(seed * 20 + i), writer);
    for (Client& c : minority_clients) c.start();
    for (Client& c : majority_clients) c.start();

    cl.run(tl.t_cut - cl.sim.now);
    std::vector<Names> sides = {tl.minority, tl.majority};
    for (const Client& c : minority_clients) sides[0].push_back(c.id);
    for (const Client& c : majority_clients) sides[1].push_back(c.id);
    cl.partition(sides);
    cl.run(tl.t_heal - cl.sim.now);
    cl.heal();
    cl.run(tl.t_end - cl.sim.now);

    const auto rate = [&](const std::deque<Client>& clients) {
        std::vector<double> per_second(static_cast<std::size_t>(tl.t_end / tl.bin_ms));
        for (const Client& c : clients)
            for (const Op& op : c.done) {
                const auto bin = static_cast<std::size_t>(*op.response / tl.bin_ms);
                per_second[std::min(per_second.size() - 1, bin)] += 1000.0 / tl.bin_ms;
            }
        return per_second;
    };
    tl.minority_rate = rate(minority_clients);
    tl.majority_rate = rate(majority_clients);
    tl.leaders = cl.monitor.leaders;
    tl.elected_at = cl.monitor.elected_at;
    return tl;
}

// ---------------------------------------------------------------- unsafe reads

struct StaleRead {
    i64 seed;
    std::vector<Op> history;
    Verdict verdict;
};
/// The first fuzz run whose history (leader answers reads locally) is not linearizable.
inline std::optional<StaleRead> find_stale_read(int max_seed = 100) {
    for (int seed = 0; seed < max_seed; ++seed) {
        const FuzzResult r =
            fuzz_run(seed, {.n = seed % 2 ? 3 : 5, .raft = {.read_mode = ReadMode::Local}, .fault_ms = 1500.0});
        const Verdict v = check_history(r.history);
        if (!v.ok) return StaleRead{seed, r.history, v};
    }
    return {};
}

}  // namespace consensus
