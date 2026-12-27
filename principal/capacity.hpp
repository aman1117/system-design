#pragma once
/// @file
/// Capacity planning: forecast demand with growth and seasonality, then size a fleet with headroom,
/// N+2 spares and zone-loss survival; fit growth from history; simulate failures.
///
/// What it builds:
///   - forecast()              peak demand per month = base * (1 + g)^m * seasonal[m mod 12]
///   - fit_growth()            recovers g and the 12 seasonal factors from noisy history (least
///                             squares on log demand, solved with Gauss-Jordan elimination)
///   - plan()                  servers needed at a target utilization, plus spares, plus enough per
///                             zone that losing a whole zone still serves the peak (running hotter)
///   - procurement()           capacity bought ahead of demand, given a lead time
///   - overload_probability()  P(more than `spares` servers down): binomial formula vs simulation
///
/// Key idea: capacity = demand / (per-server capacity x target utilization), rounded up, then padded
/// for the failures you promise to survive. Every padding term is a cost you can name: the headroom
/// tax. A principal answer says which constraint binds (headroom, spares, or zone loss) and what it
/// costs per month.
///
/// capacity.cpp prints a worked plan; principal_check.cpp (section 2) checks every function here.

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "common/random.hpp"
#include "common/stats.hpp"

namespace principal {

using namespace lab;

// ---------------------------------------------------------------- demand: growth x seasonality

/// Twelve multipliers on the monthly peak, January first.
using Season = std::array<double, 12>;
/// Retail-style seasonality: November and December are the big months.
inline constexpr Season SEASONAL = {0.92, 0.90, 0.95, 0.97, 0.98, 0.97, 0.96, 0.97, 1.00, 1.04, 1.25, 1.35};

/// Peak demand for each of `months` months. `base_peak` is the peak at month 0 before its seasonal
/// factor is applied; `start_month` says which calendar month that is (0 = January).
inline std::vector<double> forecast(double base_peak, double monthly_growth, int months,
                                    const Season& seasonal = SEASONAL, int start_month = 0) {
    std::vector<double> peaks;
    for (int m = 0; m < months; ++m)
        peaks.push_back(base_peak * std::pow(1 + monthly_growth, m) * seasonal[(start_month + m) % 12]);
    return peaks;
}

/// Solve A x = b by Gauss-Jordan elimination with partial pivoting (A is square).
inline std::vector<double> gauss_jordan(std::vector<std::vector<double>> a, const std::vector<double>& b) {
    const std::size_t n = b.size();
    for (std::size_t i = 0; i < n; ++i) a[i].push_back(b[i]);  // work on the rows of [A | b]
    for (std::size_t col = 0; col < n; ++col) {
        std::size_t pivot = col;  // dividing by the largest entry keeps rounding errors small
        for (std::size_t r = col + 1; r < n; ++r)
            if (std::fabs(a[r][col]) > std::fabs(a[pivot][col])) pivot = r;
        std::swap(a[col], a[pivot]);
        const double p = a[col][col];
        for (double& v : a[col]) v /= p;
        for (std::size_t r = 0; r < n; ++r) {
            if (r == col) continue;
            const double factor = a[r][col];
            for (std::size_t j = 0; j <= n; ++j) a[r][j] -= factor * a[col][j];
        }
    }
    std::vector<double> x;
    for (const auto& row : a) x.push_back(row.back());
    return x;
}

struct Growth {
    double monthly;    ///< 0.04 means 4% more every month
    Season seasonal;   ///< normalized to mean 1
    double base_peak;  ///< peak at month 0 before its seasonal factor
};

/// Fit log(y_t) = a + b t + s[t mod 12], with the twelve s adding up to 0, by least squares.
/// Growth multiplies, and a logarithm turns multiplying into adding: "x 1.04 every month" becomes
/// "+ b every month", a straight line. The growth per month is then e^b - 1.
inline Growth fit_growth(const std::vector<double>& history, int start_month = 0) {
    // The unknowns are a, b and s[0..10]; s[11] is minus the sum of the others. Every month gives one
    // equation row . unknowns = log(y), and the best fit solves (sum row row^T) x = sum row log(y).
    constexpr std::size_t K = 13;
    std::vector<std::vector<double>> ata(K, std::vector<double>(K, 0.0));
    std::vector<double> aty(K, 0.0);
    for (std::size_t t = 0; t < history.size(); ++t) {
        const std::size_t month = (static_cast<std::size_t>(start_month) + t) % 12;
        std::vector<double> row(K, month == 11 ? -1.0 : 0.0);
        row[0] = 1;
        row[1] = static_cast<double>(t);
        if (month < 11) row[2 + month] = 1;
        for (std::size_t p = 0; p < K; ++p) {
            for (std::size_t q = 0; q < K; ++q) ata[p][q] += row[p] * row[q];
            aty[p] += row[p] * std::log(history[t]);
        }
    }
    const std::vector<double> x = gauss_jordan(ata, aty);

    Season factor{};
    double rest = 0;
    for (std::size_t m = 0; m < 11; ++m) {
        factor[m] = std::exp(x[2 + m]);
        rest += x[2 + m];
    }
    factor[11] = std::exp(-rest);
    const double mean = average(factor);
    for (double& v : factor) v /= mean;
    return {std::exp(x[1]) - 1, factor, std::exp(x[0]) * mean};
}

/// A made-up history to test the fit on: the forecast with a random error of about 5% every month.
inline std::vector<double> sample_history(int months = 36, double growth = 0.04, double base = 20'000,
                                          double noise = 0.05, int seed = 7) {
    Random rng(seed);
    std::vector<double> history = forecast(base, growth, months);
    for (double& v : history) v *= std::exp(rng.gauss(0, noise));
    return history;
}

// ---------------------------------------------------------------- supply: how many servers

/// What the surviving zones may do while one zone is down.
///   A  stay at the target utilization, so the latency SLO still holds
///   B  run hotter, up to PlanOptions::emergency_util, for the hours the zone is down
enum class Policy { A, B };

struct PlanOptions {
    double target_util = 0.6;  ///< share of a server's capacity used at peak, with every server up
    int spares = 2;            ///< N+2: this many servers may be down without using the headroom
    int zones = 3;
    bool survive_zone_loss = true;
    double emergency_util = 0.85;  ///< policy B only
    Policy policy = Policy::B;
};

struct Plan {
    int total;            ///< servers to run
    int per_zone;         ///< in the largest zone
    std::string binding;  ///< what set the number: "headroom + spares", "zone loss" or "zone loss, policy A"
    double util_normal;   ///< utilization at peak with every server up
    /// Utilization at peak after losing one zone; infinite if there is only one. Policy A's spares may
    /// leave the zones one server apart: this is then for losing a smaller one.
    double util_zone_loss;
};

/// Round up to whole servers. The 1e-9 forgives rounding errors: 84.0000000001 is 84, not 85.
inline int round_up(double x) { return static_cast<int>(std::ceil(x - 1e-9)); }

/// The smallest fleet that serves `peak`, when one server handles `per_server` (README section 11).
/// Policy B (the default) spreads the servers evenly, k in every zone, with the smallest k such that
///   (a) (zones * k - spares) * per_server * target_util >= peak    (headroom + N+spares)
///   (b) (zones - 1) * k * per_server * emergency_util >= peak      (only if survive_zone_loss)
/// Spreading evenly matters: an uneven fleet loses more when its biggest zone dies.
/// Policy A (keep target_util after a zone loss) runs zones * ceil(base / (zones - 1)) + spares
/// servers, base = ceil(peak / (per_server * target_util)), the same as estimation's servers_needed().
/// With one zone, or without survive_zone_loss, only (a) counts under both policies.
/// Graded by principal_check.cpp section 2 against the smallest fleet found by counting up from 1.
inline Plan plan(double peak, double per_server, const PlanOptions& o = {}) {
    const bool zone_loss = o.survive_zone_loss && o.zones > 1;
    const int base = round_up(peak / (per_server * o.target_util));
    if (o.policy == Policy::A && zone_loss) {
        const int k = round_up(static_cast<double>(base) / (o.zones - 1));
        const int total = o.zones * k + o.spares;
        const int survivors = total - total / o.zones;
        return {total, round_up(static_cast<double>(total) / o.zones), "zone loss, policy A",
                peak / (total * per_server), peak / (survivors * per_server)};
    }
    const int normal = base + o.spares;
    const int k_headroom = round_up(static_cast<double>(normal) / o.zones);
    const int k_zone = zone_loss ? round_up(peak / ((o.zones - 1) * per_server * o.emergency_util)) : 0;
    const int k = std::max({k_headroom, k_zone, 1});
    const int total = k * o.zones;
    return {total, k, k_zone > k_headroom ? "zone loss" : "headroom + spares", peak / (total * per_server),
            o.zones > 1 ? peak / ((o.zones - 1) * k * per_server) : std::numeric_limits<double>::infinity()};
}

/// Servers in place each month when you can only order every `batch_months` months and an order takes
/// `lead_time` months to arrive: every batch must cover the highest demand until the next one lands.
inline std::vector<int> procurement(const std::vector<double>& peaks, double per_server, int lead_time,
                                    int batch_months = 3, const PlanOptions& o = {}) {
    const int n = static_cast<int>(peaks.size());
    std::vector<int> servers;
    for (int m = 0; m < n; ++m) {
        const int start = m / batch_months * batch_months, end = std::min(n, start + batch_months + lead_time);
        servers.push_back(plan(*std::max_element(peaks.begin() + start, peaks.begin() + end), per_server, o).total);
    }
    return servers;
}

// ---------------------------------------------------------------- how often the spares run out

/// P(more than `spares` of n servers are down), when each is down a share `p_down` of the time and
/// they fail independently. Exactly i are down with probability C(n, i) p^i (1 - p)^(n - i), where
/// C(n, i) counts the ways to choose them (the binomial distribution); subtract i = 0..spares from 1.
inline double overload_probability(int n, int spares, double p_down) {
    double covered = 0;
    for (int i = 0; i <= spares; ++i) covered += choose(n, i) * std::pow(p_down, i) * std::pow(1 - p_down, n - i);
    return 1 - covered;
}

/// The same by experiment: the share of simulated hours with more than `spares` servers down.
inline double simulate_overload(int n, int spares, double p_down, int hours, int seed) {
    Random rng(seed);
    int bad = 0;
    for (int h = 0; h < hours; ++h) {
        int down = 0;
        for (int i = 0; i < n; ++i) down += rng.random() < p_down;
        bad += down > spares;
    }
    return static_cast<double>(bad) / hours;
}

}  // namespace principal
