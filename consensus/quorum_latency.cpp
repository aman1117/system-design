/// Commit latency of five replica placements (quorum_latency.hpp), with the best and the worst
/// leader, and the closed form next to a run of raft.hpp.
///
///     ./run consensus/quorum_latency
#include "consensus/quorum_latency.hpp"

using namespace consensus;

int main() {
    print("{:34s} {:>11s} {:>14s} {:>15s} {:>16s}", "placement", "best leader", "commit (best)", "commit (worst)",
          "farthest client");
    for (const PlacementCost& p : table())
        print("{:34s} {:>11s} {:11.1f} ms {:12.1f} ms {:13.1f} ms", p.name, p.leader, p.best, p.worst, p.farthest);
    print("\nclosed form vs raft.hpp simulation (leader = first replica, fsync 0.5 ms):");
    const auto compare = [](const std::string& name, double formula, double simulated) {
        print("  {:34s} formula {:7.2f} ms   simulated {:7.2f} ms", name, formula, simulated);
    };
    for (const auto& [name, replicas] : placements())
        compare(name, commit_latency(replicas, 0.5), simulate_commit_latency(replicas, 0.5));
    // The two followers are a majority without the leader, so its slow disk does not matter.
    const Names zones = placements()[0].replicas;
    compare("3 zones, leader's fsync 10 ms", commit_latency(zones, 0.5, 10.0),
            simulate_commit_latency(zones, 0.5, 10.0));
}
