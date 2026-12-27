/// How unevenly Zipf traffic loads 16 cache shards, and how far an in-process L1 or copies of the hot
/// keys even it out.
///
///     ./run caching/hot_keys
#include "caching/hot_keys.hpp"

using namespace caching;

int main() {
    print("16 shards, 100 vnodes each, 100,000 keys, Zipf 1.1, 200,000 requests at 100k QPS\n");
    print("  keys per shard, max/mean: {:.2f}  (the ring balances keys...)", key_balance());
    for (const Scheme scheme : SCHEMES) {
        const ShardLoads r = shard_loads(scheme);
        print(
            "  {:14} load max/mean {:5.2f}   hottest shard {:7,.0f} QPS (mean {:6,.0f})   absorbed by L1 {:6.1%}   "
            "hottest shard's top key = {:5.1%} of its load",
            to_string(scheme), r.max_over_mean, r.max_qps, r.mean_qps, r.absorbed, r.top_key_share_of_hot_shard);
    }
    print("\n(...but not load: key 0 alone is ~{:.0%} of all requests.)",
          shard_loads(Scheme::Baseline, {.requests = 20'000}).p_top_key);
}
