#pragma once
/// @file
/// A weighted decision matrix with sensitivity analysis: which weight change flips the decision?
///
/// What it builds:
///   - Decision           options x criteria scores (1-5) and criterion weights, with
///                        totals() and ranking(): the weighted average score per option
///   - flip_interval()    for one criterion, the exact range of its weight in which the current winner
///                        stays the winner (closed form), and who wins outside it
///   - brute_flip()       the same found by scanning the weight (used by the check)
///   - tornado()          the winner's margin when each weight swings +/-50%
///   - win_probability()  Monte Carlo over uncertain weights: how often does each option win?
///
/// Key idea: a decision matrix is not there to compute the answer; it is there to find out what you
/// would have to believe for the answer to change. Vary one weight w_k and keep the others fixed.
/// Then the gap between the winner * and a challenger j is
///
///     gap(w_k) = [(A_* - A_j) + w_k (s_k* - s_kj)] / (W + w_k)
///
/// where A is an option's weighted sum over the other criteria, W the total weight of those, and s_k
/// its score on criterion k. The denominator is positive, so the sign of the gap is the sign of a
/// LINEAR function of w_k, which crosses zero at most once: at w_k = (A_* - A_j) / (s_kj - s_k*).
/// It never does if both options score the same on k, and a negative crossing point cannot be
/// reached by a weight. Say it in the meeting: "Postgres wins unless you weight 5-year scale headroom
/// above 5.7 out of 5."
///
/// tradeoff_matrix.cpp prints the analysis; principal_check.cpp (section 3) checks it.

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

#include "common/random.hpp"

namespace principal {

using namespace lab;

struct Decision {
    std::string title;
    std::vector<std::string> options;
    std::vector<std::string> criteria;
    std::vector<double> weights;              ///< one per criterion, >= 0
    std::vector<std::vector<double>> scores;  ///< scores[option][criterion], 1..5

    /// Weighted average score of every option, under these weights or under others.
    std::vector<double> totals() const { return totals(weights); }
    std::vector<double> totals(const std::vector<double>& w) const {
        const double all = std::accumulate(w.begin(), w.end(), 0.0);
        std::vector<double> out;
        for (const auto& row : scores) out.push_back(std::inner_product(w.begin(), w.end(), row.begin(), 0.0) / all);
        return out;
    }
    /// Position of the best option; the one listed first wins a tie.
    int winner() const { return winner(weights); }
    int winner(const std::vector<double>& w) const {
        const std::vector<double> t = totals(w);
        return static_cast<int>(std::max_element(t.begin(), t.end()) - t.begin());
    }
    /// Positions of the options, best first.
    std::vector<int> ranking() const { return ranking(weights); }
    std::vector<int> ranking(const std::vector<double>& w) const {
        const std::vector<double> t = totals(w);
        std::vector<int> order(t.size());
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return t[a] > t[b]; });
        return order;
    }
};

struct FlipInterval {
    double lo = 0;                                        ///< 0 if no smaller weight changes the winner
    double hi = std::numeric_limits<double>::infinity();  ///< infinite if no larger weight does
    std::optional<int> lo_winner, hi_winner;              ///< who takes over just outside, if anybody
};
/// The range lo < w_k < hi in which today's winner stays the winner while weight k moves alone.
/// Every challenger j gives one candidate, the root of (A_* - A_j) + w_k (s_k* - s_kj) = 0 (see the top
/// of this file). It is an upper limit if the winner scores lower than j on k, a lower limit if it
/// scores higher, and none if they score the same. Keep the tightest limit on each side, and the option
/// that takes over there; without one, lo stays 0, hi stays infinite and the winner stays empty.
/// Graded by principal_check.cpp section 3 against a brute-force scan of the weight.
inline FlipInterval flip_interval(const Decision& d, int k) {
    const int star = d.winner(), n_options = static_cast<int>(d.options.size());
    FlipInterval range;
    for (int j = 0; j < n_options; ++j) {
        if (j == star) continue;
        double lead = 0;  // A_* - A_j: how far ahead the winner is on the other criteria
        for (int i = 0; i < static_cast<int>(d.weights.size()); ++i)
            if (i != k) lead += d.weights[i] * (d.scores[star][i] - d.scores[j][i]);
        const double slope = d.scores[star][k] - d.scores[j][k];
        if (slope == 0) continue;
        const double point = -lead / slope;   // where lead + w_k * slope = 0
        if (slope < 0 && point < range.hi) {  // the winner loses ground as w_k grows
            range.hi = point;
            range.hi_winner = j;
        } else if (slope > 0 && point > range.lo) {  // the winner loses ground as w_k shrinks
            range.lo = point;
            range.lo_winner = j;
        }
    }
    return range;
}

struct FlipPoints {
    std::optional<double> down, up;  ///< the first weight below and above today's that changes the winner
};
/// The same by brute force: move w_k away from its current value in steps of `step` until the winner
/// changes, then halve the last step until it is shorter than `tol`. The scan stops at `top`. Weights
/// stay > 0 (a zero weight means dropping the criterion, where ties appear).
inline FlipPoints brute_flip(const Decision& d, int k, double step = 0.05, double top = 20, double tol = 1e-7) {
    const int star = d.winner();
    const auto wins = [&](double x) {
        std::vector<double> w = d.weights;
        w[k] = x;
        return d.winner(w) == star;
    };
    const auto bisect = [&](double inside, double outside) {
        while (std::fabs(outside - inside) > tol) {
            const double middle = (inside + outside) / 2;
            (wins(middle) ? inside : outside) = middle;
        }
        return outside;
    };
    FlipPoints found;
    for (double x = d.weights[k]; x < top && !found.up; x += step)
        if (!wins(x + step)) found.up = bisect(x, x + step);
    const double smallest = 1e-9;
    for (double x = d.weights[k]; x > smallest && !found.down;) {
        const double next = std::max(smallest, x - step);
        if (!wins(next)) found.down = bisect(x, next);
        x = next;
    }
    return found;
}

/// The winner's score minus the best other option's score (negative: it loses) when one weight is
/// multiplied by 1 - swing and by 1 + swing.
struct Swing {
    std::string criterion;
    double low, high;
};
inline std::vector<Swing> tornado(const Decision& d, double swing = 0.5) {
    const int star = d.winner();
    const auto margin = [&](std::size_t k, double factor) {
        std::vector<double> w = d.weights;
        w[k] *= factor;
        std::vector<double> t = d.totals(w);
        const double mine = t[star];
        t.erase(t.begin() + star);
        return mine - *std::max_element(t.begin(), t.end());
    };
    std::vector<Swing> out;
    for (std::size_t k = 0; k < d.criteria.size(); ++k)
        out.push_back({d.criteria[k], margin(k, 1 - swing), margin(k, 1 + swing)});
    return out;
}

/// How unsure you are of the numbers in the matrix.
struct Uncertainty {
    double sigma = 0.35;     ///< every weight is multiplied by e^Z, Z normal with this standard deviation
    double score_noise = 0;  ///< standard deviation of an error added to every score
    int trials = 20'000;
    int seed = 1;
};
/// Share of random trials each option wins. The factor e^Z of a weight is above 0 and as likely to be
/// x 1.4 as x 1/1.4: with sigma 0.35, "I might be off by ~35% on any weight" (a log-normal factor).
inline std::vector<double> win_probability(const Decision& d, const Uncertainty& u = {}) {
    Random rng(u.seed);
    std::vector<double> wins(d.options.size(), 0.0);
    Decision trial = d;
    for (int t = 0; t < u.trials; ++t) {
        for (std::size_t i = 0; i < d.weights.size(); ++i)
            trial.weights[i] = d.weights[i] * std::exp(rng.gauss(0, u.sigma));
        if (u.score_noise > 0)
            for (std::size_t o = 0; o < d.scores.size(); ++o)
                for (std::size_t i = 0; i < d.scores[o].size(); ++i)
                    trial.scores[o][i] = d.scores[o][i] + rng.gauss(0, u.score_noise);
        ++wins[trial.winner()];
    }
    for (double& w : wins) w /= u.trials;
    return wins;
}

/// Illustrative scores for choosing the primary datastore of a new payments ledger (~2k writes/s
/// today, 5-year plan). The judgement is in the scores; the matrix only makes the judgement explicit
/// and testable.
inline Decision ledger_decision() {
    return {.title = "Primary datastore for a payments ledger",
            .options = {"Postgres + replicas", "DynamoDB-style KV", "Spanner-style NewSQL"},
            .criteria = {"Correctness (multi-row ACID)", "Team familiarity / operability", "5-year scale headroom",
                         "Cost at current scale", "Reversibility / lock-in", "Multi-region readiness"},
            .weights = {5, 4, 3, 3, 2, 2},
            .scores = {{5, 5, 2, 5, 4, 2}, {3, 3, 5, 3, 2, 4}, {5, 2, 5, 2, 3, 5}}};
}

}  // namespace principal
