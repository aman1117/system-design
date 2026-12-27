/// Inclusion frequencies: does each algorithm keep every item equally often?
///
///     ./run probabilistic/sampling
#include "probabilistic/sampling.hpp"

#include "common/text.hpp"

using namespace probabilistic;

int main() {
    const int n = 20, k = 5, trials = 20'000;
    print("Sample k = {} of n = {} items, {:,} trials: how often is each item kept? (fair = {:,})", k, n, trials,
          trials * k / n);
    struct Row {
        std::string name;
        Sampler sampler;
    };
    for (const auto& [name, sampler] :
         {Row{"Algorithm R", reservoir_sample}, Row{"Algorithm L (skip)", reservoir_sample_skip},
          Row{"biased (p = 1/2)", biased_sample}}) {
        const std::vector<i64> c = inclusion_counts(sampler, n, k, trials);
        const auto [fewest, most] = std::minmax_element(c.begin(), c.end());
        print("  {:<19} first {:>6,}  middle {:>6,}  last {:>6,}   min {:>6,}  max {:>6,}", name, c.front(), c[n / 2],
              c.back(), *fewest, *most);
    }

    Random rng(1);
    std::vector<Weighted> items;
    for (int i = 0; i < 10; ++i) items.push_back({i, i + 1.0});
    std::vector<i64> counts(items.size());
    for (int t = 0; t < trials; ++t) ++counts[weighted_sample(items, 1, rng)[0].item];
    const double total_weight = 55;  // 1 + 2 + ... + 10
    std::vector<std::string> cells;
    for (const auto& [item, weight] : items)
        cells.push_back(f("{:.3f}/{:.3f}", static_cast<double>(counts[item]) / trials, weight / total_weight));
    print("\nA-Res with k = 1, weights 1..10: observed vs w_i / sum(w)");
    print("  {}", join(cells, "  "));
}
