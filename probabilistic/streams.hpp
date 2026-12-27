#pragma once
/// @file
/// Test streams: skewed (Zipf) and adversarial item streams for the frequency sketches.
///
/// Real traffic is skewed: a few URLs, users, hashtags or ad ids get most of the events. The
/// frequency of the r-th most popular item is roughly proportional to 1 / r^s (Zipf's law, s ~ 1
/// for web objects, words, queries). Sketch guarantees are worst-case, but their *typical* error
/// depends on this skew, so every check and figure in this folder runs on these streams.
///
///   zipf_weights(universe, s)          unnormalised Zipf weights 1/r^s for ranks 1..universe
///   zipf_stream(n, universe, s, rng)   n draws (item ids 0..universe-1, id 0 most popular)
///   exact_counts(stream)               the ground truth every sketch is compared against
///   adversarial_stream(n, k)           every item a little below the N/k threshold, plus one true
///                                      heavy hitter: the worst case for Misra-Gries
///
/// streams.cpp prints the head of a Zipf stream and its skew.

#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>

#include "common/dict.hpp"
#include "common/random.hpp"

namespace probabilistic {

using namespace lab;

/// An item of a stream, by its id: a URL, a user, a hashtag, an ad.
using Item = i64;
/// How often each item occurs, in the order in which the items first appear.
using Counts = Dict<Item, i64>;

inline std::vector<double> zipf_weights(i64 universe, double s = 1.0) {
    std::vector<double> w;
    for (i64 r = 1; r <= universe; ++r) w.push_back(1.0 / std::pow(static_cast<double>(r), s));
    return w;
}

/// n independent draws: pick a uniform point on the line of all weights laid end to end, then
/// binary-search the item that owns it.
inline std::vector<Item> zipf_stream(i64 n, i64 universe = 100'000, double s = 1.0, Random rng = Random(0)) {
    std::vector<double> cumulative = zipf_weights(universe, s);
    std::partial_sum(cumulative.begin(), cumulative.end(), cumulative.begin());
    const double total = cumulative.back();
    std::vector<Item> stream;
    for (i64 i = 0; i < n; ++i)
        stream.push_back(std::lower_bound(cumulative.begin(), cumulative.end(), rng.random() * total) -
                         cumulative.begin());
    return stream;
}

inline Counts exact_counts(const std::vector<Item>& stream) { return tally(stream); }

/// One item with frequency N/k + N/(4k), the rest spread so many items sit just below N/k;
/// shuffled. A heavy-hitter algorithm with k counters must still report item 0.
inline std::vector<Item> adversarial_stream(i64 n, i64 k, Random rng = Random(0)) {
    const auto size = static_cast<std::size_t>(n);
    const auto below = static_cast<std::size_t>(n / k - 1);  // one occurrence short of the threshold
    std::vector<Item> stream(n / k + n / (4 * k), 0);
    Item item = 1;
    for (; stream.size() + below <= size; ++item) stream.insert(stream.end(), below, item);
    for (; stream.size() < size; ++item) stream.push_back(item);
    rng.shuffle(stream);
    return stream;
}

}  // namespace probabilistic
