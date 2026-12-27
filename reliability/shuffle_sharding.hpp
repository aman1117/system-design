#pragma once
/// @file
/// Shuffle sharding from scratch: blast-radius math and a simulation that checks it.
///
/// The problem: n workers serve many customers. One customer sends a "poison" request (a query of
/// death, a payload that crashes the parser, a flood). Every worker that receives it goes down.
///
///   no sharding     every customer can land on every worker   -> the poison kills all n workers,
///                                                                100% of customers are down
///   cells           n/k fixed groups of k workers             -> the poison kills one cell, the
///                                                                k/n of customers in it are down
///   shuffle shards  each customer gets its own random k-subset -> another customer is down only if
///                   of the n workers (clients retry inside it)    ALL k of its workers are
///                                                                 poisoned: probability 1 / C(n, k)
///
/// The key idea: C(n, k), "n choose k", is the number of different groups of k workers out of n. It
/// grows explosively (C(8, 2) = 28, C(100, 5) = 75,287,520), so two customers rarely share their
/// whole shard. The overlap of two random shards follows the hypergeometric distribution: choose the
/// m shared workers out of the first shard, and the other k - m out of the n - k outside it:
///
///     P(overlap = m) = C(k, m) * C(n - k, k - m) / C(n, k)
///
/// shuffle_sharding.cpp prints the formulas next to simulations: ./run reliability/shuffle_sharding

#include <algorithm>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"  // choose

namespace reliability {

using namespace lab;

inline const std::vector<std::string> SCHEMES = {"none", "cells", "shuffle"};

/// P(two independent random k-subsets of n workers share exactly m workers), m = 0..k.
inline std::vector<double> overlap_pmf(int n, int k) {
    std::vector<double> p;
    for (int m = 0; m <= k; ++m) p.push_back(choose(k, m) * choose(n - k, k - m) / choose(n, k));
    return p;
}
inline double p_full_overlap(int n, int k) { return 1 / choose(n, k); }

/// The workers one customer may be routed to.
using Shard = std::vector<i64>;

/// One shard per customer.
inline std::vector<Shard> assign(const std::string& scheme, int n, int k, int customers, Random& rng) {
    Shard workers(static_cast<std::size_t>(n));
    std::iota(workers.begin(), workers.end(), 0);
    std::vector<Shard> shards;
    for (int c = 0; c < customers; ++c) {
        if (scheme == "none") {
            shards.push_back(workers);
        } else if (scheme == "cells") {
            const auto first = workers.begin() + rng.randrange(n / k) * k;
            shards.emplace_back(first, first + k);
        } else if (scheme == "shuffle") {
            shards.push_back(rng.sample(workers, k));
        } else {
            throw std::invalid_argument("unknown scheme " + scheme);
        }
    }
    return shards;
}

struct BlastRadius {
    double down = 0;      ///< fraction of OTHER customers with no healthy worker left
    double degraded = 0;  ///< fraction with at least one dead worker, but still up
};
/// The poison customer's workers all die.
inline BlastRadius blast_radius(const std::vector<Shard>& shards, std::size_t poison) {
    const std::set<i64> dead(shards[poison].begin(), shards[poison].end());
    int down = 0, degraded = 0;
    for (std::size_t c = 0; c < shards.size(); ++c) {
        if (c == poison) continue;
        const auto hit = std::count_if(shards[c].begin(), shards[c].end(), [&](i64 w) { return dead.count(w) > 0; });
        if (hit == std::ssize(shards[c])) ++down;
        else if (hit > 0) ++degraded;
    }
    const auto others = static_cast<double>(shards.size() - 1);
    return {down / others, degraded / others};
}

/// Average blast radius over `trials` independent assignments and poison customers.
inline BlastRadius simulate_blast_radius(const std::string& scheme, int n, int k, int customers = 2000, int trials = 20,
                                         u64 seed = 0) {
    Random rng(seed);
    BlastRadius sum;
    for (int i = 0; i < trials; ++i) {
        const std::vector<Shard> shards = assign(scheme, n, k, customers, rng);
        const BlastRadius r = blast_radius(shards, static_cast<std::size_t>(rng.randrange(customers)));
        sum.down += r.down, sum.degraded += r.degraded;
    }
    return {sum.down / trials, sum.degraded / trials};
}

/// Share of `pairs` random pairs of shuffle shards that have m = 0..k workers in common.
inline std::vector<double> overlap_histogram(int n, int k, int pairs, u64 seed = 0) {
    Random rng(seed);
    std::vector<double> share(static_cast<std::size_t>(k) + 1);
    for (int i = 0; i < pairs; ++i) {
        const Shard a = rng.sample_indices(n, k), b = rng.sample_indices(n, k);
        const auto common =
            std::count_if(b.begin(), b.end(), [&](i64 w) { return std::find(a.begin(), a.end(), w) != a.end(); });
        share[static_cast<std::size_t>(common)] += 1;
    }
    for (double& s : share) s /= pairs;
    return share;
}

}  // namespace reliability
