/// Which datastore for a payments ledger, and what would have to be true for the answer to change
/// (tradeoff_matrix.hpp): the matrix, the flip points, the tornado and a Monte Carlo.
///
///     ./run principal/tradeoff_matrix
#include "principal/tradeoff_matrix.hpp"

#include "common/fmt.hpp"
#include "common/text.hpp"

using namespace principal;

void print_matrix(const Decision& d) {
    std::string header, scores;
    for (const std::string& o : d.options) header += f("{:>14}", utf8_prefix(o, 12));
    for (const double x : d.totals()) scores += f("{:14.2f}", x);
    print("  {:32} {:>6}{}", "criterion", "weight", header);
    for (std::size_t k = 0; k < d.criteria.size(); ++k) {
        std::string row;
        for (const auto& option : d.scores) row += f("{:14.0f}", option[k]);
        print("  {:32} {:6.1f}{}", d.criteria[k], d.weights[k], row);
    }
    print("  {:32} {:6}{}", "weighted score", "", scores);
}

int main() {
    const Decision d = ledger_decision();
    print("Decision: {}\n", d.title);
    print_matrix(d);
    print("\n  winner: {}\n", d.options[d.winner()]);

    print("  Flip points (one weight at a time, others fixed):");
    for (int k = 0; k < static_cast<int>(d.criteria.size()); ++k) {
        const FlipInterval r = flip_interval(d, k);
        std::vector<std::string> flips;
        if (r.lo_winner) flips.push_back(f("below {:.2f} -> {}", r.lo, d.options[*r.lo_winner]));
        if (r.hi_winner) flips.push_back(f("above {:.2f} -> {}", r.hi, d.options[*r.hi_winner]));
        print("    {:32} now {:.0f}: {}", d.criteria[k], d.weights[k],
              flips.empty() ? "never flips" : join(flips, "; "));
    }

    print("\n  Tornado (winner's margin when one weight swings -50% / +50%):");
    std::vector<Swing> swings = tornado(d);
    std::stable_sort(swings.begin(), swings.end(), [](const Swing& a, const Swing& b) {
        return std::fabs(a.high - a.low) > std::fabs(b.high - b.low);
    });
    for (const Swing& s : swings) print("    {:32} {:+.3f} .. {:+.3f}", s.criterion, s.low, s.high);

    for (const double noise : {0.0, 0.75}) {
        const std::vector<double> p = win_probability(d, {.sigma = 0.35, .score_noise = noise});
        std::vector<std::string> shares;
        for (std::size_t i = 0; i < p.size(); ++i) shares.push_back(f("{} {:.1f}%", d.options[i], 100 * p[i]));
        print("\n  Win probability, weights x exp(N(0,0.35)), score noise {}: {}", noise, join(shares, ", "));
    }
}
