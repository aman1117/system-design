#pragma once
/// @file
/// What consensus costs: commit latency = the round trip to the *majority-th* closest replica.
///
/// A leader can acknowledge a write once a majority of servers has it on disk. It writes its own log
/// and sends to all followers in parallel, so every server is ready at its own time: the leader
/// after its fsync, follower f after RTT(leader, f) + its fsync. With n servers the write commits at
///
///     commit = the m-th smallest of { leader fsync } and { RTT(leader, f) + follower fsync },
///     m = floor(n/2) + 1
///
/// If the leader's disk is as fast as the others, the leader is the first of the m, and the commit
/// waits for the (m-1)-th fastest follower. Where you put the replicas therefore sets your write
/// latency, and the tail of the slow replicas does not matter as long as enough fast ones exist.
///
/// The RTTs below are *illustrative round numbers* for cloud regions, derived from distance: light
/// in fiber covers about 200 km per ms, so the floor is about 1 ms of RTT per 100 km of fiber path,
/// and real routes add 20-50%. Measure your own before deciding anything.
///
/// quorum_latency.cpp prints the cost of five placements, and the formula next to the simulation.

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "consensus/raft.hpp"

namespace consensus {

/// Approximate round-trip times in ms (order of magnitude, not a benchmark).
inline const std::map<std::pair<std::string, std::string>, double>& rtt_table() {
    static const auto table = [] {
        std::map<std::pair<std::string, std::string>, double> t;
        const auto set = [&](const std::string& a, const std::string& b, double ms) { t[{a, b}] = t[{b, a}] = ms; };
        // Same zone, same building.
        for (const char* r : {"us-east", "us-west", "eu-west", "ap-ne", "us-east-b", "us-east-c", "us-central"})
            set(r, r, 0.5);
        // Availability zones of one region.
        set("us-east", "us-east-b", 1.0);
        set("us-east", "us-east-c", 1.2);
        set("us-east-b", "us-east-c", 1.0);
        // Regions.
        set("us-east", "us-central", 25.0);
        set("us-east", "us-west", 65.0);
        set("us-central", "us-west", 40.0);
        set("us-east", "eu-west", 80.0);
        set("us-west", "eu-west", 140.0);
        set("us-central", "eu-west", 100.0);
        set("us-east", "ap-ne", 160.0);
        set("us-west", "ap-ne", 105.0);
        set("us-central", "ap-ne", 130.0);
        set("eu-west", "ap-ne", 220.0);
        return t;
    }();
    return table;
}
/// Zones b and c of us-east reach other regions about 1 ms slower than zone a.
inline double rtt(const std::string& a, const std::string& b) {
    const auto& table = rtt_table();
    if (const auto it = table.find({a, b}); it != table.end()) return it->second;
    const auto region = [](const std::string& zone) { return zone.starts_with("us-east") ? "us-east" : zone; };
    return table.at({region(a), region(b)}) + 1.0;
}

struct Placement {
    std::string name;
    Names replicas;
};
inline const std::vector<Placement>& placements() {
    static const std::vector<Placement> all = {
        {"3 zones, 1 region", {"us-east", "us-east-b", "us-east-c"}},
        {"5 replicas: 3 zones + 2 regions", {"us-east", "us-east-b", "us-east-c", "us-west", "eu-west"}},
        {"3 US regions", {"us-east", "us-central", "us-west"}},
        {"3 continents", {"us-east", "eu-west", "ap-ne"}},
        {"5 regions, global", {"us-east", "us-central", "us-west", "eu-west", "ap-ne"}},
    };
    return all;
}
/// The same replicas with number i moved to the front: the functions below take the first as leader.
inline Names led_by(std::size_t i, Names replicas) {
    std::rotate(replicas.begin(), replicas.begin() + i, replicas.begin() + i + 1);
    return replicas;
}

/// Closed form: replicas[0] is the leader, the rest are its followers. A leader with another disk
/// than the followers has its own fsync time.
inline double commit_latency(const Names& replicas, double fsync = 0, std::optional<double> leader_fsync = {}) {
    std::vector<double> ready = {leader_fsync.value_or(fsync)};  // when each server has the entry on disk
    for (std::size_t i = 1; i < replicas.size(); ++i) ready.push_back(rtt(replicas[0], replicas[i]) + fsync);
    std::sort(ready.begin(), ready.end());
    const std::size_t majority = replicas.size() / 2 + 1;
    return ready[majority - 1];
}

/// The same number measured on raft.hpp: one write on an idle, fixed-latency cluster whose first
/// replica is the leader. The client sits next to the leader (zero network delay).
inline double simulate_commit_latency(const Names& replicas, double fsync = 0,
                                      std::optional<double> leader_fsync = {}) {
    ClusterConfig c{.n = static_cast<int>(replicas.size()),
                    .raft = {.election_timeout = {1e9, 1e9}, .heartbeat = 1e8, .fsync = fsync}};
    c.net.delay_fn = [&](const std::string& src, const std::string& dst, Random&) {
        if (src[0] != 'S' || dst[0] != 'S') return 0.0;
        const auto where = [&](const std::string& server) { return replicas[std::stoul(server.substr(1)) - 1]; };
        return rtt(where(src), where(dst)) / 2;
    };
    Cluster cl(c);
    Probe probe(cl);
    cl.node("S1").fsync = leader_fsync.value_or(fsync);
    cl.node("S1").start_election();
    cl.run(2000.0);  // elected, no-op committed, no RPC in flight
    const double t0 = cl.sim.now;
    probe.submit("S1", {Kind::Put, "k", 1});
    cl.run(5000.0, [&] { return !probe.replies.empty(); });
    return cl.sim.now - t0;
}

/// How long the client farthest from replicas[0] waits for the round trip to that leader (clients sit
/// next to the replicas).
inline double farthest_client(const Names& replicas) {
    double worst = 0;
    for (const std::string& r : replicas) worst = std::max(worst, rtt(r, replicas[0]));
    return worst;
}

struct PlacementCost {
    std::string name, leader;  ///< the leader that commits fastest
    double best, worst;        ///< commit latency with that leader, and with the worst one
    double farthest;           ///< what the farthest client waits: one more round trip to reach the leader
};
inline std::vector<PlacementCost> table(double fsync = 0.5) {
    std::vector<PlacementCost> rows;
    for (const auto& [name, replicas] : placements()) {
        // If two leaders commit equally fast, the one closer to its farthest client is better.
        std::vector<std::tuple<double, double, std::string>> leaders;
        for (std::size_t i = 0; i < replicas.size(); ++i) {
            const Names order = led_by(i, replicas);
            leaders.emplace_back(commit_latency(order, fsync), farthest_client(order), order[0]);
        }
        const auto [best, far, leader] = *std::min_element(leaders.begin(), leaders.end());
        const double worst = std::get<0>(*std::max_element(leaders.begin(), leaders.end()));
        rows.push_back({name, leader, best, worst, best + far});
    }
    return rows;
}

}  // namespace consensus
