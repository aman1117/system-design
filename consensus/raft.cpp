/// A 5-server Raft cluster (raft.hpp) under partitions, crashes and message loss, once for each safe
/// read path: what happened, how fast it recovered, and whether anything unsafe was seen.
///
///     ./run consensus/raft
#include "consensus/raft.hpp"

using namespace consensus;

int main() {
    print("A 5-server Raft cluster, 3 clients, 2.5 s of partitions/crashes/loss, then heal.\n");
    for (const ReadMode mode : {ReadMode::Log, ReadMode::ReadIndex, ReadMode::Lease}) {
        const FuzzResult r = fuzz_run(7, {.raft = {.snapshot_every = 20, .read_mode = mode}});
        const auto answered =
            std::count_if(r.history.begin(), r.history.end(), [](const Op& o) { return o.response.has_value(); });
        print(
            "read_mode={:9s}  terms={:3d}  leaders={:3d}  committed={:4d}  ops answered={}/{}  crashes={}  "
            "partitions={}  snapshots installed={}",
            name(mode), r.terms, r.leaders, r.committed, answered, r.history.size(), r.crashes, r.partitions,
            r.snapshots);
        print("   messages: {{'sent': {}, 'delivered': {}, 'dropped': {}, 'duplicated': {}}}", r.net.sent,
              r.net.delivered, r.net.dropped, r.net.duplicated);
        print("   leader + commit {:.0f} ms after heal; replicas converged: {}; safety violations: {}",
              r.liveness_ms.value_or(INF), r.converged, r.violations.size());
    }
}
