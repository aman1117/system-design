#pragma once
/// @file
/// Sampling a stream: a fair sample of k items from a stream of unknown length, in O(k) memory.
///
/// Builds, from scratch:
///
///   reservoir_sample(stream, k)       Algorithm R (Vitter 1985 credits it to Waterman): keep the
///                                     first k; item i (1-based, i > k) replaces a uniformly random
///                                     slot with probability k / i
///   reservoir_sample_skip(stream, k)  Algorithm L (Li 1994): jump straight to the next item that
///                                     will be kept, O(k (1 + log(n/k))) random numbers instead of n
///   weighted_sample(stream, k)        A-Res (Efraimidis & Spirakis 2006): give item i the key
///                                     u_i^(1 / w_i), u uniform in (0,1); keep the k largest keys
///                                     (a min-heap). Inclusion probability grows with w_i
///   merge_weighted(samples, k)        keys make samples MERGEABLE: the k largest keys of the union
///                                     of shard samples = the sample of the union stream
///   biased_sample(stream, k)          negative control: "replace a random slot with probability
///                                     1/2" looks plausible and is heavily biased toward the end
///
/// Key idea (Algorithm R, by induction): after i items, each has probability k/i of being in the
/// reservoir. Item i+1 enters with probability k/(i+1); an item already inside survives with
/// probability 1 - (k/(i+1)) (1/k) = i/(i+1). So it is inside with prob (k/i)(i/(i+1)) = k/(i+1).
///
/// sampling.cpp prints the inclusion frequencies of each algorithm.

#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>

#include "common/random.hpp"
#include "probabilistic/streams.hpp"

namespace probabilistic {

/// Algorithm R (Vitter 1985): one pass over any container, returns min(k, n) items. Keeps the first
/// k; item i (0-based, i >= k) replaces a uniformly chosen slot with probability k / (i + 1), so
/// every item ends up kept with probability k / n. Draw only from `rng` (determinism).
/// README section 9. Graded by probabilistic_check.cpp section 7: "Algorithm R: every item kept
/// with probability k/n".
template <class Stream>
std::vector<typename Stream::value_type> reservoir_sample(const Stream& stream, int k, Random& rng) {
    std::vector<typename Stream::value_type> reservoir;
    i64 i = 0;
    for (const auto& x : stream) {
        if (i < k) {
            reservoir.push_back(x);
        } else {
            const i64 j = rng.randrange(i + 1);  // uniform in [0, i]: keep x with probability k / (i + 1)
            if (j < k) reservoir[j] = x;
        }
        ++i;
    }
    return reservoir;
}

/// Algorithm L (Li 1994): the same distribution, but random numbers are drawn only for the items
/// that enter. Imagine a uniform key for every item and keep the k smallest keys; w is the largest
/// of them. The next item to enter is the next one with a key below w: each has that chance, so it
/// is a geometric number of items away.
template <class Stream>
std::vector<typename Stream::value_type> reservoir_sample_skip(const Stream& stream, int k, Random& rng) {
    std::vector<typename Stream::value_type> reservoir;
    auto it = stream.begin();
    for (; it != stream.end() && static_cast<int>(reservoir.size()) < k; ++it) reservoir.push_back(*it);
    if (static_cast<int>(reservoir.size()) < k) return reservoir;

    const auto largest_of_k = [&] { return std::exp(std::log(rng.random()) / k); };  // max of k uniforms: u^(1/k)
    for (double w = largest_of_k();; w *= largest_of_k()) {
        // log1p(-w) is log(1 - w), exact even when w is so small that 1 - w rounds to 1.
        double skip = std::floor(std::log(rng.random()) / std::log1p(-w));
        for (; skip > 0 && it != stream.end(); --skip) ++it;  // discarded without drawing random numbers
        if (it == stream.end()) return reservoir;
        reservoir[rng.randrange(k)] = *it++;
    }
}

struct Weighted {
    Item item;
    double weight;  ///< > 0
};
/// A sampled item with its random key: what a shard must send so that samples can be merged.
struct Keyed {
    double key;
    Item item;
};
inline bool larger_key(const Keyed& a, const Keyed& b) { return a.key > b.key; }

/// A-Res: the k items with the largest keys u^(1/weight), in no particular order.
inline std::vector<Keyed> weighted_sample(const std::vector<Weighted>& stream, int k, Random& rng) {
    std::vector<Keyed> heap;  // a min-heap: the smallest key kept so far is at the front
    for (const auto& [item, weight] : stream) {
        const double key = std::pow(rng.random(), 1.0 / weight);
        if (static_cast<int>(heap.size()) == k) {
            if (key <= heap.front().key) continue;
            std::pop_heap(heap.begin(), heap.end(), larger_key);
            heap.pop_back();
        }
        heap.push_back({key, item});
        std::push_heap(heap.begin(), heap.end(), larger_key);
    }
    return heap;
}

/// Merge per-shard A-Res samples into a sample of the union: the k largest keys of all.
inline std::vector<Keyed> merge_weighted(const std::vector<std::vector<Keyed>>& samples, std::size_t k) {
    std::vector<Keyed> all;
    for (const std::vector<Keyed>& sample : samples) all.insert(all.end(), sample.begin(), sample.end());
    std::stable_sort(all.begin(), all.end(), larger_key);
    if (all.size() > k) all.resize(k);
    return all;
}

/// Negative control: every item after the first k replaces a random slot with probability 1/2,
/// however long the stream already is.
template <class Stream>
std::vector<typename Stream::value_type> biased_sample(const Stream& stream, int k, Random& rng) {
    std::vector<typename Stream::value_type> reservoir;
    for (const auto& x : stream) {
        if (static_cast<int>(reservoir.size()) < k) reservoir.push_back(x);
        else if (rng.random() < 0.5) reservoir[rng.randrange(k)] = x;
    }
    return reservoir;
}

/// Any of the three samplers without weights, for a stream of ids.
using Sampler = std::vector<Item> (*)(const std::vector<Item>& stream, int k, Random& rng);

/// How often each of the items 0..n-1 is kept over many independent runs.
inline std::vector<i64> inclusion_counts(Sampler sampler, int n, int k, int trials, u64 seed = 0) {
    Random rng(seed);
    std::vector<Item> stream(n);
    std::iota(stream.begin(), stream.end(), 0);
    std::vector<i64> counts(n);
    for (int t = 0; t < trials; ++t)
        for (const Item x : sampler(stream, k, rng)) ++counts[x];
    return counts;
}

}  // namespace probabilistic
