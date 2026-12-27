/// The statistics of an experimentation platform on simulated experiments (experiments.hpp): what each
/// mistake costs (a lossy treatment, peeking, the wrong variance, many metrics) and what fixes it.
///
///     ./run observability/experiments
#include "observability/experiments.hpp"

#include "common/text.hpp"

using namespace observability;

int main() {
    print("1. Hash assignment: 100,000 users, 50/50, salt 'exp-42'");
    std::vector<i64> counts = {0, 0};
    for (int u = 0; u < 100'000; ++u) ++counts[static_cast<std::size_t>(assign(f("user{}", u), "exp-42"))];
    const TestResult split = srm_test(counts, {0.5, 0.5});
    print("   control {:,}  treatment {:,}  chi2 {:.2f}  p {:.3f}", counts[0], counts[1], split.statistic, split.p);

    print("\n2. Sample-ratio mismatch: a no-op treatment loses 2% of its users before logging");
    const SrmOutcome s = srm_scenario();
    print("   control {:,}  treatment {:,}  ratio {:.4f}", s.control, s.treatment,
          static_cast<double>(s.treatment) / static_cast<double>(s.control + s.treatment));
    print("   SRM chi2 {:.1f}, p = {:.1e}  ->  do not read the results", s.srm.statistic, s.srm.p);
    print("   naive result: lift {:+.2%}, z = {:.1f}, p = {:.1e}", s.lift, s.naive.z(), s.naive.p);

    print("\n3. Peeking: A/A tests, z-test after every day (1,000 users/arm/day, 5% conversion)");
    const std::vector<int> first = peeking_simulation();
    print("   looks  exact (recursion)  simulated (4,000 A/A tests)");
    for (const int k : {1, 2, 5, 10, 20})
        print("   {:5d}  {:17.3f}  {:9.3f}", k, crossing_probability(Values(static_cast<std::size_t>(k), Z_95)),
              false_positive_rate(first, k));
    for (const Boundary kind : {Boundary::Pocock, Boundary::OBrienFleming}) {
        const double c = group_sequential_constant(kind, 5);
        const Values bounds = boundaries(kind, 5, c);
        std::vector<std::string> shown;
        for (const double b : bounds) shown.push_back(f("{:.2f}", b));
        print("   {:15} K=5: c = {:.3f}, bounds {}; simulated false positives {:.3f}", name_of(kind), c,
              join(shown, ", "), false_positive_rate(peeking_simulation({.looks = 5, .bounds = bounds, .seed = 1}), 5));
    }

    print("\n4. CUPED: variance of the estimated effect, 500 experiments x 100 users/arm");
    print("   rho   var(CUPED)/var(plain)   1 - rho^2");
    for (const i64 tenths : {0, 3, 5, 7, 9}) {
        const double rho = static_cast<double>(tenths) / 10;
        print("   {:.1f}   {:21.3f}   {:9.3f}", rho, variance_ratio(cuped_experiments({.rho = rho, .seed = tenths})),
              1 - rho * rho);
    }
    const auto good = cuped_experiments({.rho = 0.7, .seed = 7});
    const auto bad = cuped_experiments({.rho = 0.7, .covariate = Covariate::DuringExperiment});
    print("   true effect 0.300: pre-period covariate -> mean {:.3f}; in-experiment covariate -> {:.3f}",
          average(cuped_deltas(good)), average(cuped_deltas(bad)));

    const int n = required_sample_size(3, 0.6), n_cuped = static_cast<int>(std::ceil(n * (1 - 0.49)));
    print("\n5. Sample size for sigma 3, effect 0.6: {} users/arm (16 s^2/d^2 = {:.0f}); with CUPED at rho 0.7: {}", n,
          16 * 9 / 0.36, n_cuped);
    print("   simulated power: plain at n={}: {:.2f}; CUPED at n={}: {:.2f}", n, power_simulation(n, 0.7, 0.6, false),
          n_cuped, power_simulation(n_cuped, 0.7, 0.6, true, 300, 1));

    print("\n6. Click-through per page view, randomized by user: 500 A/A tests x 1,000 users/arm");
    const RatioSummary r = summarize(ratio_aa_experiments());
    print("   CTR {:.3f}; sd of R across arms {:.4f}; delta method {:.4f}; naive binomial {:.4f}", r.mean_ratio,
          std::sqrt(r.spread), std::sqrt(r.delta_variance), std::sqrt(r.naive_variance));
    print("   A/A false positive rate, {:14}: {:.1%}", "delta method", r.delta_false_positives);
    print("   A/A false positive rate, {:14}: {:.1%}", "naive binomial", r.naive_false_positives);

    print("\n7. 20 metrics, 4 truly moved (z shift 3), 2,000 experiments, q = alpha = 5%");
    print("   correction    P(any false win)   false discovery rate   power");
    for (const auto& [rule, e] : multiple_metrics_simulation())
        print("   {:12}  {:15.1%}   {:20.1%}   {:5.1%}", rule, e.fwer, e.fdr, e.power);
}
