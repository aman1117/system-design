#pragma once
/// @file
/// Availability and durability arithmetic: nines, composition, error budgets, and the probability
/// of losing data with r replicas.
///
/// What it builds:
///   - downtime(a): the "nines" table (99.9% -> 8.8 h/year, 43.2 min per 30-day month);
///   - series / parallel / k-of-n composition, and an evaluator for any block diagram written as
///     nested in_series({...}), in_parallel({...}) and quorum(k, {...}) with component names inside;
///   - brute_force(): the exact availability by enumerating all 2^n up/down states. It agrees with
///     the composition formulas when every component appears once, and exposes the formulas'
///     hidden assumption (independence) when a component is shared (e.g. one database behind two
///     "redundant" app servers);
///   - steady-state availability MTTF / (MTTF + MTTR), checked by an up/down renewal simulation;
///   - durability: mean time to data loss (MTTDL) of r replicas with repair, exactly (absorbing
///     Markov chain), approximately (MTTF^r / (r * MTTR^(r-1))) and by Monte Carlo; annual loss
///     probability; and random vs copyset placement when f machines fail at once.
///
/// Key idea: in series, availabilities multiply (30 dependencies at 99.99% each give 99.7%);
/// in parallel, unavailabilities multiply, but only if failures are independent, which is the
/// assumption that real outages break.
///
/// availability.cpp prints the tables:
///
///     ./run estimation/availability

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"

namespace estimation {

using namespace lab;

constexpr double HOURS_PER_YEAR = 8'760;

/// Allowed downtime, in seconds per period.
struct Downtime {
    double year, month, week, day;
};
/// What an availability target allows, for example 0.999 -> 86.4 s a day. A month has 30 days here.
inline Downtime downtime(double target) {
    const double day = (1 - target) * 86'400;
    return {365 * day, 30 * day, 7 * day, day};
}

// ---------------------------------------------------------------- composition

/// All parts must be up: availabilities multiply.
inline double series(const std::vector<double>& parts) {
    double up = 1;
    for (const double a : parts) up *= a;
    return up;
}
/// One part is enough: unavailabilities multiply.
inline double parallel(const std::vector<double>& parts) {
    double down = 1;
    for (const double a : parts) down *= 1 - a;
    return 1 - down;
}

/// P(at least k of n identical components are up), each up with probability a.
/// Inputs: 1 <= k <= n, 0 <= a <= 1. Returns the binomial tail sum_{i>=k} C(n,i) a^i (1-a)^(n-i).
/// Assumes independent failures (section 10.3 shows what a shared dependency does to that).
/// k = n is a series system, k = 1 a parallel one. Graded by README section 10.2 and the check
/// lines "k_of_n() == brute force (n = 1..7, all k)" and the composition-vs-brute-force line.
inline double k_of_n(int k, int n, double a) {
    double p = 0;
    for (int i = k; i <= n; ++i) p += choose(n, i) * std::pow(a, i) * std::pow(1 - a, n - i);
    return p;
}

/// A block diagram: one component, or a group of smaller diagrams.
struct Block {
    enum Kind { Component, Series, Parallel, Quorum } kind = Component;
    std::string name;          ///< of a Component
    int k = 0;                 ///< Quorum: how many parts must work
    std::vector<Block> parts;  ///< of a group

    Block(const char* component) : name(component) {}  // not explicit, so that "db" can stand for a whole diagram
    Block(const std::string& component) : name(component) {}
    Block(Kind kind, std::vector<Block> parts, int k = 0) : kind(kind), k(k), parts(std::move(parts)) {}
};
inline Block in_series(std::vector<Block> parts) { return {Block::Series, std::move(parts)}; }
inline Block in_parallel(std::vector<Block> parts) { return {Block::Parallel, std::move(parts)}; }
inline Block quorum(int k, std::vector<Block> parts) { return {Block::Quorum, std::move(parts), k}; }

/// How likely each component is to be up.
using Availabilities = std::map<std::string, double>;

/// `state` is a number with n binary digits, one per part: 0 = up, 1 = down. Counting 0, 1, 2, ...
/// up to 2^n - 1 therefore visits every combination, from "all up" to "all down".
inline bool is_up(unsigned state, std::size_t i, std::size_t n) { return (state >> (n - 1 - i) & 1U) == 0; }

/// Composition formulas applied recursively. Assumes every block fails independently.
inline double availability(const Block& b, const Availabilities& a) {
    if (b.kind == Block::Component) return a.at(b.name);
    std::vector<double> parts;
    for (const Block& part : b.parts) parts.push_back(availability(part, a));
    if (b.kind == Block::Series) return series(parts);
    if (b.kind == Block::Parallel) return parallel(parts);
    double total = 0;  // quorum of unequal parts: add up every state with at least k parts up
    const std::size_t n = parts.size();
    for (unsigned state = 0; state < 1U << n; ++state) {
        double p = 1;
        int up = 0;
        for (std::size_t i = 0; i < n; ++i) {
            up += is_up(state, i, n);
            p *= is_up(state, i, n) ? parts[i] : 1 - parts[i];
        }
        if (up >= b.k) total += p;
    }
    return total;
}

inline void collect_components(const Block& b, std::set<std::string>& names) {
    if (b.kind == Block::Component) names.insert(b.name);
    for (const Block& part : b.parts) collect_components(part, names);
}

/// Does the system work when exactly the components in `up` are up?
inline bool works(const Block& b, const std::set<std::string>& up) {
    if (b.kind == Block::Component) return up.count(b.name) > 0;
    int working = 0;
    for (const Block& part : b.parts) working += works(part, up);
    if (b.kind == Block::Series) return working == static_cast<int>(b.parts.size());
    if (b.kind == Block::Parallel) return working >= 1;
    return working >= b.k;
}

/// Exact availability: sum P(state) over all 2^n up/down states in which the system works.
/// A component that appears twice is ONE component here (that is the point).
inline double brute_force(const Block& b, const Availabilities& a) {
    std::set<std::string> distinct;
    collect_components(b, distinct);
    const std::vector<std::string> names(distinct.begin(), distinct.end());
    double total = 0;
    for (unsigned state = 0; state < 1U << names.size(); ++state) {
        std::set<std::string> up;
        double p = 1;
        for (std::size_t i = 0; i < names.size(); ++i) {
            const bool on = is_up(state, i, names.size());
            if (on) up.insert(names[i]);
            p *= on ? a.at(names[i]) : 1 - a.at(names[i]);
        }
        if (works(b, up)) total += p;
    }
    return total;
}

// ---------------------------------------------------------------- failure and repair

/// One cycle is MTTF up and MTTR down; availability is the share of the cycle spent up.
inline double steady_state(double mttf, double mttr) { return mttf / (mttf + mttr); }

/// Alternate exponential up and down periods; return the fraction of time up.
inline double simulate_uptime(double mttf, double mttr, double horizon, i64 seed) {
    Random rng(seed);
    double t = 0, up_time = 0;
    while (t < horizon) {
        const double up = rng.expovariate(1 / mttf);
        up_time += std::min(up, horizon - t);
        t += up + rng.expovariate(1 / mttr);
    }
    return up_time / horizon;
}

// ---------------------------------------------------------------- durability

/// Rates out of state k = "k replicas lost", for k = 0 .. r-1.
struct ChainRates {
    std::vector<double> fail, repair;
};
/// From state k: another replica fails at (r-k)/MTTF; a lost one is copied again at k/MTTR (or at
/// 1/MTTR if only one repair runs at a time).
inline ChainRates chain_rates(int r, double mttf, double mttr, bool parallel_repair = true) {
    ChainRates rates;
    for (int k = 0; k < r; ++k) {
        rates.fail.push_back((r - k) / mttf);
        rates.repair.push_back(k == 0 ? 0 : (parallel_repair ? k : 1) / mttr);
    }
    return rates;
}

/// Expected time until all r replicas are lost, starting with all r healthy, for the birth-death
/// chain of chain_rates(). Let tau_k be the expected time to go from k lost replicas to k + 1. To
/// leave state k you either fail forward (rate fail_k) or are repaired back to k - 1 (rate
/// repair_k) and must climb back up, which takes tau_{k-1} more:
///     tau_0 = 1 / fail_0,   tau_k = 1 / fail_k + (repair_k / fail_k) * tau_{k-1}
/// MTTDL = sum of tau_k. Every term is positive, so nothing cancels and the result stays accurate
/// even when MTTF / MTTR is 10^5 (a general linear solver would lose all precision there).
inline double mttdl_exact(int r, double mttf, double mttr, bool parallel_repair = true) {
    const auto [fail, repair] = chain_rates(r, mttf, mttr, parallel_repair);
    double tau = 0, total = 0;
    for (int k = 0; k < r; ++k) {
        tau = 1 / fail[k] + (repair[k] / fail[k]) * tau;
        total += tau;
    }
    return total;
}

/// MTTF >> MTTR, parallel repair: MTTDL ~ MTTF^r / (r * MTTR^(r-1)).
inline double mttdl_approx(int r, double mttf, double mttr) { return std::pow(mttf, r) / (r * std::pow(mttr, r - 1)); }

/// Monte Carlo of the same Markov chain (exponential failure and repair times).
inline double simulate_mttdl(int r, double mttf, double mttr, int trials, i64 seed) {
    Random rng(seed);
    const auto [fail, repair] = chain_rates(r, mttf, mttr);
    double total = 0;
    for (int trial = 0; trial < trials; ++trial) {
        double t = 0;
        for (int lost = 0; lost < r;) {
            const double any = fail[lost] + repair[lost];
            t += rng.expovariate(any);
            lost += rng.random() < fail[lost] / any ? 1 : -1;
        }
        total += t;
    }
    return total / trials;
}

/// Chance of at least one loss in a year when losses come once per MTTDL on average:
/// 1 - e^(-year / MTTDL). expm1 keeps full precision for tiny probabilities.
inline double annual_loss_probability(double mttdl_hours) { return -std::expm1(-HOURS_PER_YEAR / mttdl_hours); }

/// `failed` nodes die at once; each chunk's r replicas sit on a uniformly random r-subset.
/// A chunk is lost iff its whole replica set is inside the failed set.
inline double p_loss_random(int n_nodes, double n_chunks, int r, int failed) {
    const double p_chunk = choose(failed, r) / choose(n_nodes, r);
    return 1 - std::pow(1 - p_chunk, n_chunks);
}

/// Copyset placement: nodes are split into n/r fixed groups and every chunk lives on one whole
/// group. Data is lost iff some group is entirely inside the failed set.
inline double p_loss_copysets(int n_nodes, int r, int failed) {
    const int groups = n_nodes / r;
    double ways = 0;  // inclusion-exclusion over how many groups are fully failed
    for (int j = 1; j <= std::min(groups, failed / r); ++j)
        ways += (j % 2 ? 1 : -1) * choose(groups, j) * choose(n_nodes - j * r, failed - j * r);
    return ways / choose(n_nodes, failed);
}

/// The same two placements by simulation: kill random nodes, look for a chunk with no replica left.
inline double simulate_placement_loss(int n_nodes, int n_chunks, int r, int failed, int trials, i64 seed,
                                      bool copysets = false) {
    Random rng(seed);
    int losses = 0;
    for (int trial = 0; trial < trials; ++trial) {
        std::vector<bool> dead(n_nodes);
        for (const i64 node : rng.sample_indices(n_nodes, failed)) dead[node] = true;
        bool lost = false;
        if (copysets) {
            for (int g = 0; g < n_nodes / r && !lost; ++g)
                lost = std::all_of(dead.begin() + g * r, dead.begin() + (g + 1) * r, [](bool d) { return d; });
        } else {
            for (int chunk = 0; chunk < n_chunks && !lost; ++chunk) {  // stop at the first loss
                std::set<int> replicas;
                while (static_cast<int>(replicas.size()) < r) replicas.insert(static_cast<int>(rng.random() * n_nodes));
                lost = std::all_of(replicas.begin(), replicas.end(), [&](int node) { return dead[node]; });
            }
        }
        losses += lost;
    }
    return static_cast<double>(losses) / trials;
}

}  // namespace estimation
