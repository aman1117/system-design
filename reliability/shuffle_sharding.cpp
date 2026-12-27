/// How many customers one poison customer takes down: the formulas of shuffle_sharding.hpp next to
/// simulations.
///
///     ./run reliability/shuffle_sharding
#include "reliability/shuffle_sharding.hpp"

#include "common/fmt.hpp"

using namespace reliability;

int main() {
    print("Distinct shards C(n, k) and the chance another customer shares your whole shard:");
    for (const auto& [n, k] : {std::pair(8, 2), std::pair(100, 5), std::pair(2048, 4)})
        print("  n={:<5} k={}: C(n,k) = {:>17,}   P(full overlap) = {:.3g}", n, k, static_cast<i64>(choose(n, k)),
              p_full_overlap(n, k));

    print("\nOverlap distribution, n=8, k=2 (formula vs 200,000 random pairs):");
    const std::vector<double> formula = overlap_pmf(8, 2), simulated = overlap_histogram(8, 2, 200000);
    for (std::size_t m = 0; m < formula.size(); ++m)
        print("  share {} workers: formula {:.4f}  simulated {:.4f}", m, formula[m], simulated[m]);

    print("\nBlast radius of one poison customer, n=100 workers, k=5, 2,000 customers:");
    print("  {:<10}{:>16}{:>16}", "scheme", "customers down", "degraded (up)");
    for (const std::string& scheme : SCHEMES) {
        const BlastRadius r = simulate_blast_radius(scheme, 100, 5);
        print("  {:<10}{:>15.3f}%{:>15.2f}%", scheme, r.down * 100, r.degraded * 100);
    }
    print("  formulas: none 100%, cells k/n = {:.0%}, shuffle 1/C(100,5) = {:.2e}", 5 / 100.0, p_full_overlap(100, 5));
}
