#pragma once
/// @file
/// Cell-based architecture and blast radius, from scratch.
///
/// What it builds:
///   - CellRouter: the thin, boring layer in front of the cells. It owns one table, tenant -> cell;
///     it places new tenants on the least-loaded cell with room, routes every request by table
///     lookup, and can move a tenant (copy, then flip the pointer).
///   - Rollout plans: a deploy goes out in waves (one canary cell, then more cells), with a bake
///     time between waves. A bad change is detected a random time X after the first cell gets it
///     (exponential, mean D); the rollout stops and everything rolls back in R minutes.
///     expected_blast() gives the closed form, simulate_rollouts() measures it.
///   - Shared fleet vs cells: in a shared fleet every tenant's requests are spread over all hosts,
///     so a bad wave touches EVERY tenant a little; in cells it touches a few tenants completely.
///     Same error-minutes, very different "how many customers call support".
///   - Poison tenants and shuffle sharding: a tenant whose requests crash servers takes down
///     whatever it touches. Shared fleet: everything. Cells: one cell. Shuffle sharding (each tenant
///     gets k of n workers): another tenant is fully down only if its k workers are exactly the
///     poison tenant's k workers, probability 1 / C(n, k).
///
/// Key idea: you cannot make every deploy safe, so you limit how much of the system any one deploy,
/// tenant, or bug can reach, and you make that limit a number you can compute.
///
/// The program is cells.cpp: ./run architecture/cells

#include <bit>
#include <cmath>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"

namespace architecture {

using namespace lab;

// ---------------------------------------------------------------- the router

/// tenant -> cell placement and routing. In production this table lives in a small, highly available
/// store and is cached at the edge; it must be the most reliable thing in the system, because it is
/// the only thing all cells share.
class CellRouter {
  public:
    CellRouter(std::vector<std::string> cell_names, int capacity) : cells(std::move(cell_names)), capacity(capacity) {
        for (const std::string& c : cells) load[c] = 0;
    }

    /// Return the tenant's cell, assigning a new tenant to the least-loaded cell with room (ties by
    /// cell name); throws std::runtime_error if no cell fits. Sticky: a placed tenant never moves
    /// here (moves are explicit). Keeps load[c] == the sum of its tenants' weights <= capacity.
    /// README section 10; graded by architecture_check.cpp section 4 ("router: every tenant in
    /// exactly one cell, capacity respected after a move").
    std::string place(const std::string& tenant, int weight = 1) {
        if (const auto it = table.find(tenant); it != table.end()) return it->second;
        const std::string* best = nullptr;
        for (const std::string& c : cells) {
            if (load.at(c) + weight > capacity) continue;
            if (!best || std::tie(load.at(c), c) < std::tie(load.at(*best), *best)) best = &c;
        }
        if (!best) throw std::runtime_error("all cells full: time to add a cell");
        table[tenant] = *best;
        weights[tenant] = weight;
        load[*best] += weight;
        return *best;
    }

    /// Every request does this: one table lookup.
    const std::string& route(const std::string& tenant) const { return table.at(tenant); }

    /// Point the tenant at another cell. Real moves copy the tenant's data, catch up, freeze briefly
    /// and only then flip this pointer (the recipe of migration.hpp, one tenant at a time).
    void move(const std::string& tenant, const std::string& to_cell) {
        const int w = weights.at(tenant);
        if (load.at(to_cell) + w > capacity) throw std::runtime_error("target cell full");
        load[table.at(tenant)] -= w;
        load[to_cell] += w;
        table[tenant] = to_cell;
    }

    void add_cell(const std::string& name) {
        cells.push_back(name);
        load[name] = 0;
    }

    std::vector<std::string> tenants_in(const std::string& cell) const {
        std::vector<std::string> out;
        for (const auto& [tenant, c] : table)
            if (c == cell) out.push_back(tenant);
        return out;
    }

    std::vector<std::string> cells;
    int capacity;                    ///< most units of load one cell may carry
    Dict<std::string, std::string> table;  ///< tenant -> cell
    Dict<std::string, int> load;     ///< cell -> units in use
    Dict<std::string, int> weights;  ///< tenant -> its units
};

// ---------------------------------------------------------------- rollouts and blast radius

/// How a deploy goes out: which share of the cells (or hosts) each wave updates, and how long each
/// wave bakes before the next one starts.
struct Plan {
    std::string name;
    std::vector<double> waves;  ///< share of cells (or hosts) in each wave; they sum to 1
    double bake;                ///< minutes between wave starts

    /// Minute at which each wave starts.
    std::vector<double> starts() const {
        std::vector<double> at(waves.size());
        for (std::size_t i = 0; i < at.size(); ++i) at[i] = static_cast<double>(i) * bake;
        return at;
    }
};

inline const Plan GLOBAL{"all at once", {1.0}, 0};
inline const Plan WAVES{"waves 1/2/4/6/7 cells, 60 min bake", {1.0 / 20, 2.0 / 20, 4.0 / 20, 6.0 / 20, 7.0 / 20}, 60};
/// A shared fleet rolled out by HOSTS: the weights are shares of hosts, i.e. of requests. Every
/// tenant's requests are spread over all hosts, so every exposed wave touches every tenant;
/// expected_blast() then gives the expected share of requests exposed, not of tenants.
inline const Plan HOST_WAVES{"waves 1/4/15/80% of hosts, 60 min bake", {0.01, 0.04, 0.15, 0.80}, 60};

/// What a bad deploy costs, as an average over all tenants.
struct Blast {
    double affected = 0;  ///< share of tenants that saw errors
    double minutes = 0;   ///< minutes of errors per tenant
};

/// Closed form, with X ~ Exponential(mean D) measured from the first wave.
/// A wave that starts at a_i is exposed only if the bug is still unnoticed then: P(X > a_i) =
/// exp(-a_i / D). The exponential has no memory, so from a_i on detection takes D more minutes on
/// average, and the wave is bad for D + R minutes:
///     E[share of tenants affected] = sum_i w_i exp(-a_i / D)
///     E[error minutes per tenant]  = sum_i w_i exp(-a_i / D) (D + R)
inline Blast expected_blast(const Plan& plan, double mean_detect, double rollback) {
    const std::vector<double> start = plan.starts();
    double affected = 0;
    for (std::size_t i = 0; i < start.size(); ++i) affected += plan.waves[i] * std::exp(-start[i] / mean_detect);
    return {affected, affected * (mean_detect + rollback)};
}

/// The same two numbers for ONE incident, detected x minutes after the first wave.
inline Blast blast_for(const Plan& plan, double x, double rollback) {
    const std::vector<double> start = plan.starts();
    Blast b;
    for (std::size_t i = 0; i < start.size(); ++i) {
        if (x <= start[i]) continue;  // the rollout stopped before this wave
        b.affected += plan.waves[i];
        b.minutes += plan.waves[i] * (x - start[i] + rollback);
    }
    return b;
}

/// Average blast_for() over many incidents with random detection times.
inline Blast simulate_rollouts(const Plan& plan, double mean_detect, double rollback, int trials, int seed) {
    Random rng(seed);
    Blast sum;
    for (int i = 0; i < trials; ++i) {
        const Blast b = blast_for(plan, rng.expovariate(1 / mean_detect), rollback);
        sum.affected += b.affected;
        sum.minutes += b.minutes;
    }
    return {sum.affected / trials, sum.minutes / trials};
}

/// Share of tenants seeing errors at t = 0, step, 2 step, ... up to `horizon` minutes, for one
/// incident detected at x.
/// cells = true: a tenant is affected only if its own cell runs the bad version.
/// cells = false (shared fleet): a tenant is affected as soon as ANY host runs it, because its
/// requests are spread over all hosts, so the curve jumps to 1 with the first wave.
inline std::vector<double> affected_over_time(const Plan& plan, double x, double rollback, double horizon, bool cells,
                                              double step = 1) {
    const std::vector<double> start = plan.starts();
    std::vector<double> out;
    for (double t = 0; t <= horizon; t += step) {
        double live = 0;
        for (std::size_t i = 0; i < start.size(); ++i)
            if (start[i] < x && start[i] <= t && t < x + rollback) live += plan.waves[i];
        out.push_back(cells ? live : live > 0 ? 1.0 : 0.0);
    }
    return out;
}

// ---------------------------------------------------------------- poison tenants, shuffle sharding

/// An exact fraction in lowest terms, such as 13/28. Probabilities that come from counting need no
/// rounding, so a brute-force count and a formula can be compared with ==.
struct Fraction {
    i64 num, den;
    Fraction(i64 a, i64 b) : num(a / std::gcd(a, b)), den(b / std::gcd(a, b)) {}
    double value() const { return static_cast<double>(num) / static_cast<double>(den); }
    std::string str() const { return den == 1 ? std::to_string(num) : f("{}/{}", num, den); }
    friend bool operator==(const Fraction&, const Fraction&) = default;
};

/// C(n, k): how many different sets of k workers can be chosen from n. Each step stays a whole
/// number, because after i steps the value is C(n - k + i, i).
inline i64 binomial(i64 n, i64 k) {
    if (k > n) return 0;
    i64 c = 1;
    for (i64 i = 1; i <= k; ++i) c = c * (n - k + i) / i;
    return c;
}

/// P(a random k-subset is exactly the poison tenant's k-subset): 1 of the C(n, k) shards.
inline Fraction p_full_overlap(i64 n, i64 k) { return {1, binomial(n, k)}; }

/// P(a random k-subset shares at least one worker with the poison tenant's): all shards except
/// those chosen entirely from the n - k healthy workers.
inline Fraction p_any_overlap(i64 n, i64 k) { return {binomial(n, k) - binomial(n - k, k), binomial(n, k)}; }

/// How a tenant's shard meets the poisoned one: all k workers shared, or at least one of them.
struct ShardOverlap {
    Fraction full, any;
    friend bool operator==(const ShardOverlap&, const ShardOverlap&) = default;
};

/// Count every possible shard against a fixed poison shard. Bit i of a number stands for worker i,
/// so the shards are the numbers below 2^n that have exactly k ones.
inline ShardOverlap brute_force_overlap(int n, int k) {
    const u32 poison = (1u << k) - 1;  // workers 0 .. k-1
    i64 shards = 0, full = 0, any = 0;
    for (u32 s = 0; s < 1u << n; ++s) {
        if (std::popcount(s) != k) continue;
        ++shards;
        full += s == poison;
        any += (s & poison) != 0;
    }
    return {Fraction(full, shards), Fraction(any, shards)};
}

struct ShardHits {
    int full = 0, any = 0;  ///< other tenants with every worker poisoned / with at least one
};
/// Give every tenant a random shard, poison tenant 0, and count the other tenants it hits.
inline ShardHits shuffle_shard_sim(int n, int k, int tenants, int seed) {
    Random rng(seed);
    std::vector<std::set<i64>> shards;
    for (int t = 0; t < tenants; ++t) {
        const std::vector<i64> workers = rng.sample_indices(n, k);
        shards.emplace_back(workers.begin(), workers.end());
    }
    ShardHits hits;
    for (std::size_t t = 1; t < shards.size(); ++t) {
        int shared = 0;
        for (const i64 worker : shards[t]) shared += shards[0].count(worker) != 0;
        hits.full += shared == k;
        hits.any += shared > 0;
    }
    return hits;
}

/// Expected share of the OTHER tenants that are fully down when one tenant is poison.
/// `model` is "shared fleet", "cells" or "shuffle sharding".
inline double poison_blast(const std::string& model, int n_workers, int k, int n_cells) {
    if (model == "shared fleet") return 1.0;
    if (model == "cells") return 1.0 / n_cells;
    return p_full_overlap(n_workers, k).value();
}

}  // namespace architecture
