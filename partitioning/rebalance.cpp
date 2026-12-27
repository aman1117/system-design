/// Minimal-move rebalancing of 256 fixed partitions, the hot spot of monotonic keys under range
/// partitioning, and a client whose partition map went stale.
///
///     ./run partitioning/rebalance
#include "partitioning/rebalance.hpp"

using namespace partitioning;

int main() {
    const int p = 256;
    const Names nodes = numbered("n", 4);
    const Assignment before = initial_assignment(p, nodes);
    print("Fixed partitions: P = {}", p);
    const std::vector<std::pair<Names, std::string>> changes = {{numbered("n", 5), "add n4 (4 -> 5 nodes)"},
                                                                {numbered("n", 6), "add n4, n5 (4 -> 6 nodes)"},
                                                                {numbered("n", 3), "remove n3 (4 -> 3 nodes)"}};
    for (const auto& [new_nodes, label] : changes) {
        const auto [after, moves] = rebalance(before, new_nodes);
        std::vector<i64> counts = partition_counts(after, new_nodes);
        std::ranges::sort(counts);
        print("  {:<28} moved {:>3} of {} partitions ({:.1%}); per-node counts {}", label, moves, p,
              moves / static_cast<double>(p), counts);
    }

    Names events;
    for (int t = 0; t < 20000; ++t) events.push_back(f("event:{:012d}", t));
    print("\nMonotonic keys (timestamps), 16 partitions, share of last 1,000 writes on the busiest partition:");
    print("  range partitioning: {:.1%}   hash partitioning: {:.1%}", hot_spot_share(events, 16, By::range, 1000),
          hot_spot_share(events, 16, By::hash, 1000));

    Cluster cluster(before);
    Client client(cluster, p);
    const int n_keys = 2000;
    for (int i = 0; i < n_keys; ++i) client.call(Op::put, f("k{}", i), std::to_string(i));
    cluster.apply(rebalance(before, numbered("n", 5)).assignment);  // the client is not told
    int wrong = 0;
    for (int i = 0; i < n_keys; ++i) wrong += client.call(Op::get, f("k{}", i)) != std::to_string(i);
    print(
        "\nRouting after a rebalance with a stale client map: {} wrong answers, {} MOVED redirects for {:,} reads "
        "(one per moved partition)",
        wrong, client.redirects, n_keys);
}
