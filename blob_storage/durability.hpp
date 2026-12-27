#pragma once
/// @file
/// Durability math: how many "nines" do 3x replication, Reed-Solomon and LRC really give you?
///
/// What it builds:
///   - Scheme: a redundancy scheme as (n shards, k needed, survive[i] = P(still recoverable after one
///     more loss | i shards lost and still recoverable)). Replication and RS are MDS (survive is 1
///     up to n - k losses, then 0); the survive probabilities of LRC come from enumerating loss
///     patterns with recoverable_fraction() of reed_solomon.hpp
///   - mttdl(): the exact mean time to data loss of the birth-death Markov chain (state i = shards
///     lost now; failures at rate (n - i) * lam, repairs at rate i * mu)
///   - mttdl_approx(): the closed form f! mu^f (n-f-1)! / (n! lam^(f+1)) for MDS codes
///   - annual_loss() / nines(): P(lose a stripe in one year) = 1 - exp(-year / MTTDL)
///   - simulate_mttdl(): a Monte-Carlo (Gillespie) simulation of the same chain, the check's
///     independent estimate
///   - mttr_hours(): repair time from disk size, repair bandwidth and declustering
///   - simultaneous_loss_prob(): P(data loss) when f nodes die AT ONCE (a rack or power event), for
///     random placement vs copysets: the blind spot of the Markov model
///   - zone placement: az_cap() (shards per availability zone when a stripe is spread evenly),
///     az_extra_failures() (losses a stripe still survives after a whole AZ is gone; negative = the
///     AZ loss alone loses data), brute_az_extra_failures() (the same by enumerating loss patterns
///     with the real code's rank test), cross_az_repair_reads(), degraded_read_amplification() and
///     cross_az_read_fraction(): what spreading an erasure-coded stripe over AZs costs
///
/// Key idea: durability is a race between failure and repair. With f tolerated losses the loss rate
/// scales like lam^(f+1) / mu^f. One more parity shard multiplies MTTDL by (f+1)/(n+1) * mu/lam, and
/// mu/lam is large: ~4 x 10^5 for a 2% AFR disk repaired in 1 hour. Halving the MTTR cuts losses 2^f
/// times, almost as much as a disk that fails half as often (2^(f+1)). But models with independent
/// failures are optimistic: real losses come from correlated events (a power outage, a bad firmware
/// push, an operator command), which is why systems also spread shards across racks and availability
/// zones and keep deletes reversible.
///
///     ./run blob_storage/durability

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "blob_storage/reed_solomon.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"

namespace blob_storage {

inline constexpr double HOURS_PER_YEAR = 8766.0;  // 365.25 days

struct Scheme {
    std::string name;
    int n, k;
    std::vector<double> survive;  ///< survive[i]: chance that going from i to i + 1 lost shards loses no data
    double repair_reads;          ///< shards read to rebuild one lost shard

    double overhead() const { return static_cast<double>(n) / k; }
    /// How many losses are always survived.
    int tolerated() const {
        return static_cast<int>(std::count_if(survive.begin(), survive.end(), [](double p) { return p >= 1.0; }));
    }
};

/// Any k of the n shards are enough: every loss up to n - k is survived, the next one never.
inline Scheme mds(const std::string& name, int n, int k) {
    std::vector<double> survive(n - k, 1.0);
    survive.push_back(0.0);
    return {name, n, k, survive, static_cast<double>(k)};
}
inline Scheme replication(int r) { return mds(f("{}x replication", r), r, 1); }

/// Survive probabilities measured by enumerating every loss pattern of the real code.
inline Scheme lrc_scheme(int k = 12, int l = 2, int r = 2) {
    const LRC code(k, l, r);
    std::vector<double> recoverable = {1.0};  // recoverable[i]: fraction of the patterns of i losses
    for (int losses = 1; losses <= code.m; ++losses)
        recoverable.push_back(recoverable_fraction(code, losses).fraction());
    recoverable.push_back(0.0);  // more than m losses: fewer than k shards are left
    std::vector<double> survive;
    for (int i = 0; i <= code.m; ++i) survive.push_back(recoverable[i] > 0 ? recoverable[i + 1] / recoverable[i] : 0.0);
    return {code.name, code.n, k, survive, mean_repair_reads(code)};
}

inline std::vector<Scheme> standard_schemes() {
    return {replication(2),          replication(3),          mds("RS(6,3)", 9, 6),
            mds("RS(10,4)", 14, 10), mds("RS(17,3)", 20, 17), lrc_scheme(12, 2, 2)};
}

// ------------------------------------------------------------------ Markov chain

/// Per-hour failure rate of one disk from its annualized failure rate: a disk with a constant
/// failure rate lam survives t hours with probability exp(-lam t), so 1 - exp(-8766 lam) = AFR.
inline double rate_from_afr(double afr) { return -std::log(1.0 - afr) / HOURS_PER_YEAR; }

/// Exact mean time to data loss, in hours, of the birth-death chain. From state i (i shards lost):
///   - failure: rate a = (n - i) * lam. With probability survive[i] it leads to state i + 1,
///     otherwise the data is lost
///   - repair: rate b = i * mu (every lost shard is rebuilt independently, in parallel)
///
/// MTTDL is the sum of the climbs 0 -> 1, 1 -> 2, ..., each weighted with the chance to get that
/// far. For the climb from i to i + 1 the loop keeps two numbers:
///   lose = P(the data is lost before state i + 1 is reached)
///   time = expected hours until state i + 1 is reached or the data is lost
/// The first event comes after 1/(a+b) hours. With probability b/(a+b) it is a repair: the chain
/// is back in state i - 1 and must first climb to i again, a climb whose lose and time the loop
/// has just computed (call them lose' and time'), and then start over:
///   time = 1/(a+b) + b/(a+b) * (time' + (1 - lose') * time)
/// Solved for time (and the same equation for lose), this gives the two lines in the loop.
///
/// Why not solve the linear system of the README directly? Repairs are ~100,000 times faster than
/// failures, so elimination subtracts numbers that agree in their first 5 digits, once per state.
/// In double precision that makes its answer for RS(10,4) at MTTR 6 h mostly rounding error (wrong by
/// 85%, or by 71% if the compiler fuses x * y + z into one operation with one rounding, as it does on
/// Apple processors and on x86 with FMA). Here every number is a sum of positive terms, so the result is
/// right to about 15 digits.
inline double mttdl(const Scheme& s, double afr, double mttr_h) {
    const double lam = rate_from_afr(afr), mu = 1.0 / mttr_h;
    const int states = static_cast<int>(s.survive.size());
    double total = 0, reach = 1, lose = 0, time = 0;
    for (int i = 0; i < states; ++i) {
        const double a = (s.n - i) * lam, b = i * mu;
        const double p_up = i + 1 < states ? s.survive[i] : 0.0;
        const double leave = a + b * lose;  // rate of ending this climb for good, one way or the other
        time = (1 + b * time) / leave;
        lose = (a * (1 - p_up) + b * lose) / leave;
        total += reach * time;
        reach *= 1 - lose;
    }
    return total;
}

/// Closed form for an MDS code that tolerates f losses, valid when lam << mu:
/// MTTDL ~ f! * mu^f * (n - f - 1)! / (n! * lam^(f + 1)).
inline double mttdl_approx(const Scheme& s, double afr, double mttr_h) {
    const int n = s.n, f = s.tolerated();
    const double lam = rate_from_afr(afr), mu = 1.0 / mttr_h;
    const auto factorial = [](int x) { return std::tgamma(x + 1.0); };
    return factorial(f) * std::pow(mu, f) * factorial(n - f - 1) / (factorial(n) * std::pow(lam, f + 1));
}

/// Exact closed form for 2 replicas (derived in the README): (3 lam + mu) / (2 lam^2).
inline double mttdl_two_replicas(double afr, double mttr_h) {
    const double lam = rate_from_afr(afr), mu = 1.0 / mttr_h;
    return (3 * lam + mu) / (2 * lam * lam);
}

/// P(data loss within `years`) when losses come at the constant rate 1 / MTTDL. expm1 computes
/// e^x - 1 without losing digits when x is tiny (here x ~ 1e-15).
inline double annual_loss(double mttdl_h, double years = 1.0) { return -std::expm1(-years * HOURS_PER_YEAR / mttdl_h); }

/// Durability as a number of nines: a loss probability of 0.001 is 3 nines.
inline double nines(double p_loss) {
    return p_loss > 0 ? -std::log10(p_loss) : std::numeric_limits<double>::infinity();
}

/// Monte-Carlo: run the chain until data loss, `trials` times. Returns the loss times in hours.
inline std::vector<double> simulate_mttdl(const Scheme& s, double afr, double mttr_h, int trials, int seed = 0) {
    Random rng(seed);
    const double lam = rate_from_afr(afr), mu = 1.0 / mttr_h;
    std::vector<double> out;
    for (int trial = 0; trial < trials; ++trial) {
        double t = 0;
        for (int i = 0;;) {
            const double fail = (s.n - i) * lam, repair = i * mu;
            t += rng.expovariate(fail + repair);  // the first of the two exponential clocks rings
            if (rng.random() < fail / (fail + repair)) {
                if (rng.random() >= s.survive[i]) break;
                ++i;
            } else {
                --i;
            }
        }
        out.push_back(t);
    }
    return out;
}

// ------------------------------------------------------------------ repair time

/// Detection delay + time to rebuild one dead disk's shards when `helpers` disks each contribute
/// per_disk_mb_s of rebuild bandwidth. Every rebuilt byte needs `repair_reads` bytes read, so the
/// read side (the bottleneck) moves repair_reads x the disk's data.
inline double mttr_hours(double disk_tb, const Scheme& s, double per_disk_mb_s = 50.0, int helpers = 100,
                         double detect_h = 0.5) {
    const double bytes_to_read = disk_tb * 1e12 * s.repair_reads;
    return detect_h + bytes_to_read / (helpers * per_disk_mb_s * 1e6) / 3600.0;
}

// ------------------------------------------------------------------ correlated failures

/// P(at least one r-replica stripe has ALL its replicas on the `failed` nodes) when `failed` nodes
/// die at once. "random": each stripe picks r of the nodes uniformly. "copyset": the nodes are cut
/// into nodes / r fixed groups and every stripe lives on exactly one group.
inline double simultaneous_loss_prob(int nodes, int r, int failed, double stripes,
                                     const std::string& placement = "random") {
    if (failed < r) return 0.0;
    if (placement == "random") {
        const double p_stripe = choose(failed, r) / choose(nodes, r);  // all r replicas among the failed ones
        return -std::expm1(stripes * std::log1p(-p_stripe));           // 1 - (1 - p_stripe)^stripes
    }
    // P(at least one group lies fully inside the failed set), by inclusion-exclusion over how many
    // groups are fully failed.
    const int groups = nodes / r;
    double p = 0;
    for (int j = 1; j <= std::min(groups, failed / r); ++j) {
        const double ways = choose(groups, j) * choose(nodes - j * r, failed - j * r);
        p += (j % 2 ? 1 : -1) * ways / choose(nodes, failed);
    }
    return std::clamp(p, 0.0, 1.0);
}

/// The same by simulation: the fraction of `trials` in which some stripe loses every replica.
inline double simulate_simultaneous_loss(int nodes, int r, int failed, int stripes, const std::string& placement,
                                         int trials, int seed = 0) {
    Random rng(seed);
    std::vector<std::vector<i64>> groups(nodes / r);
    for (int i = 0; i < nodes / r * r; ++i) groups[i / r].push_back(i);
    int hits = 0;
    for (int trial = 0; trial < trials; ++trial) {
        std::vector<std::vector<i64>> layout;
        for (int s = 0; s < stripes; ++s)
            layout.push_back(placement == "random" ? rng.sample_indices(nodes, r) : rng.choice(groups));
        const std::vector<i64> dead = rng.sample_indices(nodes, failed);
        const auto is_dead = [&](i64 node) { return std::find(dead.begin(), dead.end(), node) != dead.end(); };
        hits += std::any_of(layout.begin(), layout.end(), [&](const std::vector<i64>& stripe) {
            return std::all_of(stripe.begin(), stripe.end(), is_dead);
        });
    }
    return static_cast<double>(hits) / trials;
}

// ------------------------------------------------------------------ availability zones

/// Most shards any one zone holds when n shards are spread as evenly as possible: ceil(n / zones).
constexpr int az_cap(int n, int zones) { return (n + zones - 1) / zones; }

/// For an MDS (k, m) stripe spread evenly over `zones`: how many more shard losses it survives
/// after losing its fullest zone. Negative: losing that zone alone loses data. Surviving an AZ needs
/// m >= ceil(n / zones), i.e. overhead n/k >= zones / (zones - 1).
constexpr int az_extra_failures(int k, int m, int zones) { return m - az_cap(k + m, zones); }

/// The same number by brute force for any linear code (MDS or not): shard i lives in zone
/// i % zones; find the largest d such that every (whole zone + any d other shards) loss pattern
/// still has rank k. -1 if the loss of some zone alone cannot be decoded.
inline int brute_az_extra_failures(const LinearCode& code, int zones) {
    int best = -1;
    for (int d = 0; d < code.n; ++d) {
        for (int z = 0; z < zones; ++z) {
            std::vector<int> lost_zone, rest;
            for (int i = 0; i < code.n; ++i) (i % zones == z ? lost_zone : rest).push_back(i);
            for (const auto& extra : combinations(static_cast<int>(rest.size()), d)) {
                std::vector<int> lost = lost_zone;
                for (const int j : extra) lost.push_back(rest[j]);
                if (!code.recoverable(lost)) return best;
            }
        }
        best = d;
    }
    return best;
}

/// Shard-sizes read ACROSS zones to rebuild one lost shard when every zone is full
/// ((k + m) % zones == 0): the replacement must stay in the lost shard's zone (all others are at
/// the cap), that zone has n/zones - 1 surviving helpers, the other k - (n/zones - 1) reads cross
/// zones. Replication (k = 1) copies one replica, from another zone.
constexpr int cross_az_repair_reads(int k, int m, int zones) { return k - std::min(k, (k + m) / zones - 1); }

/// Mean shards read per single-shard range read while one zone is down: a data shard in the dead
/// zone costs k reads (decode), any other costs 1; averaged over which zone is down, 1/zones of the
/// data shards are dead: 1 + (k - 1) / zones. Only if the stripe survives the zone at all
/// (az_extra_failures >= 0): otherwise these reads cannot be decoded.
constexpr double degraded_read_amplification(int k, int zones) { return 1 + (k - 1.0) / zones; }

/// Fraction of a healthy full-chunk GET read from other zones: the k data shards are spread over
/// the zones, the reader's zone holds 1/zones of them. Replication (k = 1) reads the local replica: 0.
constexpr double cross_az_read_fraction(int k, int zones) { return k == 1 ? 0.0 : 1 - 1.0 / zones; }

}  // namespace blob_storage
