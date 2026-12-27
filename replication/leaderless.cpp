/// A Dynamo-style cluster at work (leaderless.hpp): a write and a read, two concurrent writes that
/// become siblings, a client that merges them, and how stale reads get when R + W <= N.
///
///     ./run replication/leaderless
#include "replication/leaderless.hpp"

using namespace replication;

int main() {
    const std::string cart = "cart:alice";
    print("A 5-node Dynamo-style cluster, N=3, R=2, W=2\n");
    Cluster c({.seed = 1});
    print("  home nodes of '{}': {}", cart, c.home(cart));
    const auto [ok, v1] = c.put(cart, {"book"});
    print("  put {} -> {}, version {}", v1.value, ok, v1);
    Versions got = c.get(cart).versions;
    print("  get -> {}", got);

    print("\nTwo clients update the cart concurrently from the same context:");
    const VectorClock seen = context_of(got);
    Node &first = *c.home(cart)[0], &second = *c.home(cart)[1];
    first.up = false;  // so the second home node coordinates this write
    c.put(cart, {"book", "pen"}, {.context = seen});
    first.up = true;
    second.up = false;
    c.sim.run_for(20.0);
    c.put(cart, {"book", "mug"}, {.context = seen});
    second.up = true;
    c.sim.run_for(200.0);
    got = c.get(cart, {.R = 3}).versions;
    print("  get -> {} siblings: {}", got.size(), got);
    c.put(cart, union_of(got), {.context = context_of(got)});
    got = c.get(cart, {.R = 3}).versions;
    print("  client merges (union) and writes back -> {}", got);

    print("\nPBS: P(read sees a write committed t ms earlier), N=3, exponential 1 ms latencies");
    for (const auto& quorum : std::vector<std::pair<int, int>>{{1, 1}, {1, 2}, {2, 1}, {2, 2}}) {
        const int R = quorum.first, W = quorum.second;
        const auto p = [&](double t) { return pbs_consistency(3, R, W, t, 4000, 1); };
        print("  R={} W={}: t=0 {:.3f}   t=1 ms {:.3f}   t=5 ms {:.3f}", R, W, p(0), p(1), p(5));
    }
}
