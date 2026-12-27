/// Cells, rollout waves and shuffle sharding in numbers (cells.hpp explains the code):
///   1. a router places 1,000 tenants into 20 cells
///   2. a bad deploy: all at once vs waves of cells, closed form next to simulation
///   3. a poison tenant: how many OTHER tenants it takes down
///
///     ./run architecture/cells
#include "architecture/cells.hpp"

#include <algorithm>

using namespace architecture;

int main() {
    print("1. Router: 1,000 tenants (a few big ones) into 20 cells of capacity 80 units");
    std::vector<std::string> names;
    for (int i = 0; i < 20; ++i) names.push_back(f("cell-{:02d}", i));
    CellRouter router(names, 80);
    Random rng(1);
    for (int t = 0; t < 1000; ++t) router.place(f("t{:04d}", t), rng.random() < 0.02 ? 10 : 1);
    std::vector<int> loads = router.load.values();
    std::sort(loads.begin(), loads.end());
    print("   cell load min/max: {}/{} units; route('t0042') -> {}", loads.front(), loads.back(), router.route("t0042"));

    print("\n2. Bad deploy blast radius (detection ~ Exp(mean 30 min), rollback 15 min)");
    for (const Plan& plan : {GLOBAL, WAVES}) {
        const Blast exact = expected_blast(plan, 30, 15), sim = simulate_rollouts(plan, 30, 15, 20000, 2);
        print("   {:35} tenants affected {:6.1%} (sim {:6.1%}), tenant-minutes {:5.1f} x N (sim {:5.1f})", plan.name, exact.affected,
              sim.affected, exact.minutes, sim.minutes);
    }

    print("\n3. Poison tenant: fraction of other tenants fully down");
    for (const char* model : {"shared fleet", "cells", "shuffle sharding"}) print("   {:17} {:.2e}", model, poison_blast(model, 100, 5, 20));
    const ShardHits hits = shuffle_shard_sim(100, 5, 20000, 3);
    print("   shuffle sharding n=100, k=5, 20,000 tenants: fully down {}, degraded (>= 1 shared worker) {} (expected {:.0f})", hits.full,
          hits.any, p_any_overlap(100, 5).value() * 19999);
    print("   Builders' Library example n=8, k=2: {} shards, P(full) = {}", binomial(8, 2), p_full_overlap(8, 2).str());
}
