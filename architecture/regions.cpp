/// The price of writing in two regions, formula next to simulation (regions.hpp explains the code):
///   1. active-passive: writes lost when you fail over
///   2. active-active with last-writer-wins: writes silently overwritten on one hot key
///   3. write latency of the three strategies
///
///     ./run architecture/regions
#include "architecture/regions.hpp"

using namespace architecture;

int main() {
    print("1. Active-passive failover: writes lost = rate x lag");
    struct Link {
        int rate;
        double lag;
    };
    for (const Link& l : {Link{10, 0.1}, Link{100, 0.5}, Link{1000, 0.5}}) {
        const FailoverLoss loss = failover_loss(l.rate, l.lag, 400, 1);
        print("   {:5d} writes/s, mean lag {:3.1f} s: expected loss {:6.1f}, measured {:6.1f}; P(any loss) {:.3f} (formula {:.3f})", l.rate, l.lag,
              l.rate * l.lag, loss.mean, loss.p_any, 1 - std::exp(-l.rate * l.lag));
    }

    print("\n2. Active-active LWW on ONE hot key (0.5 writes/s per region), 10 hours");
    for (const double delay : {0.05, 0.2, 1.0}) {
        const Conflicts sim = lww_sim(0.5, 0.5, delay, 36000, 2), exact = lww_expected(0.5, 0.5, delay, 36000);
        print("   delay {:5.0f} ms: concurrent pairs {:4.0f} (formula {:6.1f}), lost writes {:4.0f} (formula {:6.1f})", delay * 1000, sim.pairs,
              exact.pairs, sim.lost, exact.lost);
    }

    print("\n3. Write latency for a user in region B, local 5 ms, cross-region RTT 70 ms");
    for (const WriteStrategy s : {WriteStrategy::ActivePassive, WriteStrategy::ActiveActive, WriteStrategy::SingleHome}) {
        const std::string note = s == WriteStrategy::SingleHome ? " (90% of keys homed locally)" : "";
        print("   {:48} {:5.1f} ms", describe(s) + note, write_latency(s, 5, 70, 0.9));
    }
}
