/// Recall and error of the heavy-hitter summaries on a Zipf and an adversarial stream.
///
///     ./run probabilistic/heavy_hitters
#include "probabilistic/heavy_hitters.hpp"

using namespace probabilistic;

/// Both algorithms with parameter k against the truth.
void compare(const std::string& name, const std::vector<Item>& stream, int k) {
    const Counts counts = exact_counts(stream);
    const auto n = static_cast<i64>(stream.size());
    const MisraGries mg = build(stream, MisraGries(k));
    const SpaceSaving ss = build(stream, SpaceSaving(k));

    int heavy = 0;
    bool mg_found = true, ss_found = true;
    i64 mg_error = 0, ss_error = 0;
    for (const auto& [x, c] : counts) {
        if (c * k > n) {  // f(x) > N/k
            ++heavy;
            mg_found &= mg.counters.contains(x);
            ss_found &= ss.counters.contains(x);
        }
        mg_error = std::max(mg_error, c - mg.estimate(x));
        if (ss.counters.contains(x)) ss_error = std::max(ss_error, ss.estimate(x) - c);
    }
    print("{}: N = {:,}, k = {}, N/k = {:,}, items above N/k: {}", name, n, k, n / k, heavy);
    print("  Misra-Gries ({} counters): all heavy found = {}, max underestimate = {:,} (bound {:,}), decrements = {:,}",
          k - 1, mg_found, mg_error, n / k, mg.decrements);
    print("  Space-Saving ({} counters):   all heavy found = {}, max overestimate = {:,} (bound min_count = {:,})", k,
          ss_found, ss_error, ss.min_count);
}

int main() {
    const std::vector<Item> stream = zipf_stream(100'000, 50'000, 1.0, Random(5));
    compare("Zipf s=1.0", stream, 100);
    compare("adversarial", adversarial_stream(100'000, 100, Random(5)), 100);

    const Ranking best = exact_top_k(stream, 20);
    const std::set<Item> truth = items_of(best);
    print("\nTop-20 recall on the Zipf stream (the 20th item has {:,} occurrences):", best.back().second);
    for (const int k : {20, 100, 1000}) {
        const SpaceSaving ss = build(stream, SpaceSaving(k));
        print("  Space-Saving({:>4} counters): recall {:.0%}, min_count {:,}", k, recall(items_of(ss.top(20)), truth),
              ss.min_count);
    }
    for (const int width : {136, 544}) {
        const CountMinTopK sketch = build(stream, CountMinTopK(20, width, 4, 1));
        print("  CMS({}x4, CU) + top-20 heap: recall {:.0%}", width, recall(items_of(sketch.items()), truth));
    }
}
