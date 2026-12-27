/// Queues in numbers: the hockey stick, pooling, variability, and how hot a pool may run. Every
/// table puts a simulation next to the formula it should match (queue_sim.hpp has both).
///
///     ./run estimation/queue_sim
#include "estimation/queue_sim.hpp"

using namespace estimation;

int main() {
    print("1. M/M/1 hockey stick (service time 1 ms): simulated vs formula");
    print("   rho    Wq sim   Wq formula   p99 sojourn sim  p99 formula");
    for (const double rho : {0.5, 0.7, 0.8, 0.9, 0.95}) {
        const FcfsStats sim = fcfs_sim(exponential(1 / rho), exponential(1.0), 1, 300'000, 1);
        const MM1 exact = mm1(rho, 1.0);
        print("   {:.2f}  {:7.2f}   {:8.2f}     {:10.1f}      {:8.1f}", rho, sim.wait.mean, exact.Wq, sim.sojourn.p99,
              exact.p99_W);
    }

    print("\n2. Pooling at rho = 0.8: c separate M/M/1 queues vs one M/M/c (mean wait / E[S])");
    for (const PoolRow& r : pooling_table(0.8))
        print("   c = {:2d}: separate {:5.2f}   pooled {:6.3f}   P(wait) {:.3f}", r.c, r.separate, r.pooled, r.p_wait);

    print("\n3. Variability (Kingman) at rho = 0.8, Poisson arrivals, E[S] = 1");
    for (const double cs : {0.0, 0.5, 1.0, 2.0}) {
        const FcfsStats sim = fcfs_sim(exponential(1.25), with_cv(1.0, cs), 1, 300'000, 2);
        print("   cs = {:.1f}: Wq sim {:5.2f}   Kingman/P-K {:5.2f}", cs, sim.wait.mean, kingman_wq(0.8, 1.0, 1.0, cs));
    }

    print("\n4. How hot can a pool run if p99 queueing delay must stay <= 1 x E[S]?");
    for (const int c : {1, 4, 16, 64})
        print("   {:3d} servers: max utilization {:.1%}", c, max_load_for_slo(c, 1.0, 1.0, 0.99) / c);
}
