/// The nines, dependencies in series, redundancy and its hidden assumption, and how likely
/// replicated data is to be lost (the formulas are in availability.hpp).
///
///     ./run estimation/availability
#include "estimation/availability.hpp"

using namespace estimation;

int main() {
    print("1. The nines");
    print("   availability   down/year      down/month(30d)  down/week   down/day");
    for (const double a : {0.9, 0.99, 0.995, 0.999, 0.9995, 0.9999, 0.99999}) {
        const Downtime d = downtime(a);
        print("   {:9.3f}%   {:8.2f} h   {:10.2f} min   {:7.2f} min  {:7.1f} s", a * 100, d.year / 3600, d.month / 60,
              d.week / 60, d.day);
    }

    print("\n2. Dependencies multiply: a service that needs ALL of n dependencies at 99.99%");
    for (const int n : {1, 5, 10, 30, 100}) {
        const double a = series(std::vector<double>(n, 0.9999));
        print("   n = {:3d}: {:.4%}  ({:5.1f} h/year down)", n, a, downtime(a).year / 3600);
    }

    print("\n3. Redundancy: two replicas at 99% each");
    print("   independent:              {:.4%}", parallel({0.99, 0.99}));
    const Block shared = in_parallel({in_series({"app1", "db"}), in_series({"app2", "db"})});
    const Availabilities a = {{"app1", 0.99}, {"app2", 0.99}, {"db", 0.999}};
    print("   both behind one 99.9% DB: formula {:.4%}, exact {:.4%}", availability(shared, a), brute_force(shared, a));
    print("   2-of-3 quorum at 99%:     {:.4%}", k_of_n(2, 3, 0.99));

    print("\n4. Durability of 3 replicas (AFR 2% -> MTTF ~ 50 years), parallel repair");
    const double mttf = HOURS_PER_YEAR / 0.02;
    for (const int mttr : {1, 24, 24 * 7}) {
        const double m = mttdl_exact(3, mttf, mttr);
        print("   MTTR {:4d} h: MTTDL {:9.3g} years per replica group, annual loss probability {:.2e}", mttr,
              m / HOURS_PER_YEAR, annual_loss_probability(m));
    }

    print("\n5. 1% of a 1,000-node cluster fails at once (e.g. a power event), r = 3");
    for (const int chunks : {10'000, 1'000'000, 100'000'000})
        print("   {:>11,} chunks, random placement: P(lose some data) = {:.3f}", chunks,
              p_loss_random(1'000, chunks, 3, 10));
    print("   copyset placement (333 fixed groups): P(lose some data) = {:.5f}", p_loss_copysets(999, 3, 10));
}
