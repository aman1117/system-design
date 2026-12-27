/// How skewed traffic (Zipf) defeats perfect hashing, how a sketch with 64 counters finds the hot
/// keys, and what salting them fixes and costs.
///
///     ./run partitioning/hotkeys
#include "common/text.hpp"
#include "partitioning/hotkeys.hpp"

using namespace partitioning;

int main() {
    const int shards = 16, n_keys = 100000, n_requests = 200000;
    print("Zipf workload: {:,} keys, {:,} requests, {} shards (hash mod S)\n", n_keys, n_requests, shards);
    for (const double alpha : {0.6, 0.8, 1.0, 1.2}) {
        const std::vector<i64> load = shard_loads(zipf_requests(n_keys, alpha, n_requests, 1), shards);
        print("  alpha={}: top key = {:6.2%} of traffic, max/mean shard load = {:.2f}", alpha,
              Zipf(n_keys, alpha).probs[0], imbalance(load));
    }

    const double alpha = 1.1;
    const Names requests = zipf_requests(n_keys, alpha, n_requests, 1);
    SpaceSaving sketch(64);
    for (const std::string& k : requests) sketch.add(k);
    Names hot;
    for (const auto& [key, count] : sketch.top(8)) hot.push_back(key);
    print("\nalpha={}: hot keys found by SpaceSaving(k=64): {}", alpha, join(hot, ", "));
    print("  before salting: max/mean = {:.2f}", imbalance(shard_loads(requests, shards)));
    print(
        "  salt top-8 keys into {} sub-keys: max/mean = {:.2f}, "
        "but a read of every key now costs {:.2f} shard requests on average",
        shards, imbalance(shard_loads(salted_requests(requests, hot, shards, 2), shards)),
        read_cost(requests, hot, shards));
}
