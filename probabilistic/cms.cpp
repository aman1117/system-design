/// Error of Count-Min, conservative update and Count sketch on a Zipf stream, against eps*N; then
/// what happens when the rows of a Count-Min sketch are not independent.
///
///     ./run probabilistic/cms
#include "probabilistic/cms.hpp"

using namespace probabilistic;

int main() {
    const std::vector<Item> stream = zipf_stream(100'000, 50'000, 1.0, Random(3));
    const Counts counts = exact_counts(stream);
    const auto n = static_cast<i64>(stream.size());
    double squares = 0;
    for (const auto& [x, c] : counts) squares += static_cast<double>(c) * static_cast<double>(c);
    print("Zipf stream: N = {:,} events, {:,} distinct, ||f||_2 = {:,.0f}", n, counts.size(), std::sqrt(squares));

    print("  {:<26} {:>6} {:>10} {:>9} {:>8} {:>14}", "sketch", "cells", "mean |err|", "max |err|", "min err",
          "P(err > eps N)");
    for (const double eps : {0.01, 0.001}) {
        for (const bool conservative : {false, true}) {
            const CountMinSketch cms = build(stream, CountMinSketch::from_error(eps, 0.01, 1, conservative));
            const ErrorSummary s = error_summary(cms, counts, n);
            const std::string name = f("{} eps={} (w={}, d={})", conservative ? "CU" : "CMS", eps, cms.w, cms.d);
            print("  {:<26} {:>6} {:>10.1f} {:>9.0f} {:>8.0f} {:>14.4f}   eps*N = {:,.0f}", name, cms.w * cms.d,
                  s.mean_abs, s.max_abs, s.min_signed, *s.frac_over_eps_n, eps * static_cast<double>(n));
        }
        const CountSketch cs = build(stream, CountSketch(static_cast<int>(std::ceil(std::numbers::e / eps)), 5, 1));
        const ErrorSummary s = error_summary(cs, counts, n);
        print("  {:<26} {:>6} {:>10.1f} {:>9.0f} {:>8.0f}", f("CountSketch w={}, d=5", cs.w), cs.w * cs.d, s.mean_abs,
              s.max_abs, s.min_signed);
    }
    print("  (CMS and CU never go below the truth: min err >= 0. Count sketch does, and is unbiased.)");

    print("\nPitfall: rows from double hashing (h1 + r*h2) are correlated (w = 272, d = 5):");
    for (const u64 seed : {1, 2, 3}) {
        const ErrorSummary good = error_summary(build(stream, CountMinSketch(272, 5, seed)), counts, n);
        const ErrorSummary bad = error_summary(build(stream, CorrelatedRowsCMS(272, 5, seed)), counts, n);
        print("  seed {}: max |err| independent rows {:>5.0f}, correlated rows {:>5.0f}", seed, good.max_abs,
              bad.max_abs);
    }
}
