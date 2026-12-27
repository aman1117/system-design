/// The head of a Zipf stream and its skew: how much of the traffic do the top items take?
///
///     ./run probabilistic/streams
#include "probabilistic/streams.hpp"

#include "common/text.hpp"

using namespace probabilistic;

int main() {
    const std::vector<Item> stream = zipf_stream(200'000, 100'000, 1.0, Random(7));
    const auto ranked = most_common(exact_counts(stream));
    print("Zipf(s=1.0) stream: {:,} events, {:,} distinct items", stream.size(), ranked.size());
    std::vector<std::string> top;
    for (std::size_t i = 0; i < 10; ++i) top.push_back(f("#{}:{:,}", ranked[i].first, ranked[i].second));
    print("  top 10: {}", join(top, ", "));
    for (const std::size_t share : {1, 10, 100, 1000}) {
        i64 covered = 0;
        for (std::size_t i = 0; i < share; ++i) covered += ranked[i].second;
        print("  top {:>4} items = {:.1%} of all events", share,
              static_cast<double>(covered) / static_cast<double>(stream.size()));
    }
}
