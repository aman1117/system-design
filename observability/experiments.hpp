#pragma once
/// @file
/// Experimentation statistics: an A/B test is how you *measure* a change, so its statistics belong
/// next to metrics and SLOs. This file builds what an experimentation platform runs on every
/// experiment, from scratch:
///
///   assign(unit, salt, weights)        deterministic hash assignment: SHA-256("salt:unit") -> [0, 1)
///   chi2_sf(x, df)                     chi-square tail probability (regularized incomplete gamma)
///   srm_test(counts, weights)          sample-ratio mismatch: chi-square goodness of fit
///   independence_test(table)           chi-square test of independence (are two experiments'
///                                      assignments correlated?)
///   srm_scenario(...)                  a treatment that loses 2% of its users before the exposure
///                                      log fires: a "significant win" from a change that does nothing
///   crossing_probability(bounds)       exact P(|Z_k| > b_k at any of K equally spaced looks) under
///                                      H0, by numerical recursion on a grid (Armitage et al., 1969)
///   group_sequential_constant(...)     Pocock and O'Brien-Fleming boundaries by bisection
///   peeking_simulation(...)            A/A conversion tests checked every day: how often a
///                                      "significant" result appears when nothing changed
///   cuped_estimate(...)                CUPED (Deng, Xu, Kohavi, Walker, WSDM 2013):
///                                      Y - theta (X - mean X), theta = cov(X, Y) / var(X)
///   required_sample_size(sigma, delta) n per arm = 2 (z_{a/2} + z_b)^2 sigma^2 / delta^2
///                                      (about 16 sigma^2 / delta^2 at alpha 5%, power 80%)
///   delta_method_ratio(clicks, views)  variance of a per-page-view ratio when users are the
///                                      randomization unit (Deng, Knoblich, Lu, KDD 2018)
///   ratio_aa_experiments(...)          A/A tests of click-through: delta method vs the naive
///                                      per-page-view binomial variance
///   benjamini_hochberg(pvals, q)       false-discovery-rate control across many metrics
///   multiple_metrics_simulation(...)   no correction vs Bonferroni vs BH on 20 metrics
///
/// H0, the "null hypothesis", is the case where the change does nothing. An A/A test makes it true on
/// purpose: both arms get the same thing. A p-value says how often chance alone would give a
/// difference at least as large as the one observed if H0 were true.
///
///     ./run observability/experiments

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>
#include <string>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"

namespace observability {

using namespace lab;

using Values = std::vector<double>;

/// 1.96: a normal variable falls outside +-1.96 in 5% of cases.
inline constexpr double Z_95 = 1.959964;

// ---------------------------------------------------------------- assignment

/// Uniform in [0, 1), a pure function of (salt, unit): no assignment table to store, sticky across
/// sessions and servers, and independent across salts. Keeps the top 53 bits of the digest, which a
/// double holds exactly; all 64 could round up to 1.0.
inline double unit_hash(const std::string& unit, const std::string& salt) {
    const std::string digest = sha256(salt + ":" + unit);
    return static_cast<double>(from_be(digest.substr(0, 8)) >> 11) / 9007199254740992.0;  // 2^53
}

/// The arm of an experiment this unit belongs to: arm i gets weights[i] / sum of the units.
inline int assign(const std::string& unit, const std::string& salt, const Values& weights = {0.5, 0.5}) {
    const double u = unit_hash(unit, salt), sum = total(weights);
    double upper = 0;
    for (std::size_t arm = 0; arm < weights.size(); ++arm) {
        upper += weights[arm] / sum;
        if (u < upper) return static_cast<int>(arm);
    }
    return static_cast<int>(weights.size()) - 1;
}

// ---------------------------------------------------------------- distributions

inline double normal_pdf(double z) { return std::exp(-0.5 * z * z) / std::sqrt(2 * std::numbers::pi); }

/// The z that a standard normal variable stays below with probability p, by bisection on normal_cdf().
inline double normal_ppf(double p) {
    double lo = -40, hi = 40;
    for (int i = 0; i < 200; ++i) {
        const double middle = (lo + hi) / 2;
        if (normal_cdf(middle) < p) lo = middle;
        else hi = middle;
    }
    return (lo + hi) / 2;
}

/// P(chi-square with df degrees of freedom > x) = Q(df/2, x/2), the regularized upper incomplete
/// gamma function: a series for small x, a continued fraction (modified Lentz) for large x.
inline double chi2_sf(double x, int df) {
    const double a = df / 2.0, z = x / 2;
    if (z <= 0) return 1;
    const double front = std::exp(-z + a * std::log(z) - std::lgamma(a));
    if (z < a + 1) {
        double term = 1 / a, sum = term;
        for (double n = a + 1; term >= sum * 1e-16; ++n) {
            term *= z / n;
            sum += term;
        }
        return std::max(0.0, 1 - sum * front);
    }
    const double tiny = 1e-300;  // stands in for a zero denominator
    const auto nonzero = [&](double v) { return std::fabs(v) > tiny ? v : tiny; };
    double b = z + 1 - a, c = 1 / tiny, d = 1 / b, h = d;
    for (int i = 1; i < 10'000; ++i) {
        const double an = -i * (i - a);
        b += 2;
        d = 1 / nonzero(an * d + b);
        c = nonzero(b + an / c);
        h *= d * c;
        if (std::fabs(d * c - 1) < 1e-16) break;
    }
    return front * h;
}

struct TestResult {
    double statistic, p;
};

// ---------------------------------------------------------------- sample-ratio mismatch

/// Chi-square goodness of fit of the observed arm sizes `counts` to the configured split `weights`
/// (any scale): sum of (observed - expected)^2 / expected. Returns the statistic and its p-value with
/// df = arms - 1, via chi2_sf(); pure. README section 16 (SRM). Graded by observability_check.cpp
/// section 9: "hash assignment: sticky, and SRM p-values under a correct split are uniform", "SRM
/// gate catches ...".
inline TestResult srm_test(const std::vector<i64>& counts, const Values& weights) {
    const double n = total(counts), sum = total(weights);
    double statistic = 0;
    for (std::size_t arm = 0; arm < counts.size(); ++arm) {
        const double expected = n * weights[arm] / sum, off = static_cast<double>(counts[arm]) - expected;
        statistic += off * off / expected;
    }
    return {statistic, chi2_sf(statistic, static_cast<int>(counts.size()) - 1)};
}

/// Chi-square test of a table of counts, one row per arm of the first experiment and one column per arm
/// of the second. If the two are independent, a cell holds row total x column total / n on average.
inline TestResult independence_test(const std::vector<std::vector<i64>>& table) {
    Values rows(table.size()), columns(table[0].size());
    for (std::size_t i = 0; i < rows.size(); ++i)
        for (std::size_t j = 0; j < columns.size(); ++j) {
            rows[i] += static_cast<double>(table[i][j]);
            columns[j] += static_cast<double>(table[i][j]);
        }
    double statistic = 0;
    for (std::size_t i = 0; i < rows.size(); ++i)
        for (std::size_t j = 0; j < columns.size(); ++j) {
            const double expected = rows[i] * columns[j] / total(rows),
                         off = static_cast<double>(table[i][j]) - expected;
            statistic += off * off / expected;
        }
    return {statistic, chi2_sf(statistic, static_cast<int>((rows.size() - 1) * (columns.size() - 1)))};
}

/// Difference in means (first minus second), its standard error, and the two-sided p-value.
struct Comparison {
    double delta, se, p;
    double z() const { return delta / se; }
};
inline Comparison z_test(const Values& treatment, const Values& control) {
    const auto squared_error = [](const Values& v) { return variance(v, 1) / static_cast<double>(v.size()); };
    const double delta = average(treatment) - average(control);
    const double se = std::sqrt(squared_error(treatment) + squared_error(control));
    return {delta, se, 2 * (1 - normal_cdf(std::fabs(delta / se)))};
}

struct SrmOutcome {
    i64 control, treatment;  ///< users analysed in each arm
    TestResult srm;
    double lift;  ///< the naive readout: relative difference in sessions
    Comparison naive;
};
/// A treatment with NO effect that crashes for some users on slow devices before the exposure event is
/// logged. Slow devices go with low engagement, so the analysed treatment group silently loses its
/// least engaged users: `lost` of the arm, all from the bottom quarter of weekly sessions
/// (lognormal, median e = 2.7).
inline SrmOutcome srm_scenario(int n_users = 400'000, double lost = 0.02, i64 seed = 0) {
    Random rng(seed);
    Values control, treatment;
    const double bottom_quarter = std::exp(1.0 - 0.6745 * 0.8);
    for (int i = 0; i < n_users; ++i) {
        const bool treated = rng.random() >= 0.5;
        const double sessions = std::exp(rng.gauss(1.0, 0.8));
        if (treated && sessions < bottom_quarter && rng.random() < 4 * lost) continue;  // never logged as exposed
        (treated ? treatment : control).push_back(sessions);
    }
    const auto c = static_cast<i64>(control.size()), t = static_cast<i64>(treatment.size());
    const Comparison naive = z_test(treatment, control);
    return {c, t, srm_test({c, t}, {0.5, 0.5}), naive.delta / average(control), naive};
}

// ---------------------------------------------------------------- peeking

/// P(|Z_k| > bounds[k] for some k) under H0 with K equally spaced looks, where Z_k = S_k / sqrt(k)
/// and S_k is a running sum of k independent N(0, 1) steps.
///
/// Exact up to the grid: the density of S_k over the values that have not crossed yet,
/// |s| <= b_k sqrt(k), is combined with the density of one more step, look by look (the recursion of
/// Armitage, McPherson and Rowe, 1969). Grid points are multiples of h; the sum over them is the
/// trapezoid rule with the partial cell at each edge.
inline double crossing_probability(const Values& bounds, double h = 0.02) {
    const auto reach = static_cast<int>(8.5 / h);  // a longer step has probability ~0
    Values step(static_cast<std::size_t>(2 * reach + 1));
    for (int d = -reach; d <= reach; ++d) step[static_cast<std::size_t>(d + reach)] = normal_pdf(d * h);

    Values mass = {1};  // probability at each grid point -m_prev .. m_prev; before the first step, S = 0
    int m_prev = 0;
    for (std::size_t k = 0; k < bounds.size(); ++k) {
        const double limit = bounds[k] * std::sqrt(static_cast<double>(k + 1));
        const auto m = static_cast<int>(limit / h);
        Values next(static_cast<std::size_t>(2 * m + 1));
        for (int i = -m; i <= m; ++i) {
            double density = 0;
            for (int j = std::max(-m_prev, i - reach); j <= std::min(m_prev, i + reach); ++j)
                density += mass[static_cast<std::size_t>(j + m_prev)] * step[static_cast<std::size_t>(i - j + reach)];
            const double width = std::abs(i) == m ? h / 2 + (limit - m * h) : h;
            next[static_cast<std::size_t>(i + m)] = width * density;
        }
        mass = std::move(next);
        m_prev = m;
    }
    return 1 - total(mass);
}

/// Independent reference for K = 2: S_2 = z + e, so
/// P(no crossing) = integral over |z| <= b of phi(z) [Phi(b sqrt2 - z) - Phi(-b sqrt2 - z)],
/// by Simpson's rule on n intervals.
inline double two_look_reference(double b, int n = 4000) {
    const double limit = b * std::sqrt(2.0), width = 2 * b / n;
    double sum = 0;
    for (int i = 0; i <= n; ++i) {
        const double z = -b + i * width;
        const double inside = normal_pdf(z) * (normal_cdf(limit - z) - normal_cdf(-limit - z));
        sum += inside * (i == 0 || i == n ? 1 : i % 2 ? 4 : 2);
    }
    return 1 - sum * width / 3;
}

enum class Boundary { Pocock, OBrienFleming };
inline std::string name_of(Boundary b) { return b == Boundary::Pocock ? "pocock" : "obrien-fleming"; }

/// The bound on |Z| at each look: Pocock's is the same every time, O'Brien-Fleming's starts very high
/// and comes down to c.
inline Values boundaries(Boundary kind, int looks, double c) {
    Values b(static_cast<std::size_t>(looks), c);
    if (kind == Boundary::OBrienFleming)
        for (int k = 1; k <= looks; ++k)
            b[static_cast<std::size_t>(k - 1)] = c * std::sqrt(static_cast<double>(looks) / k);
    return b;
}
/// The c that makes the whole sequence of looks a test with false positive rate alpha.
inline double group_sequential_constant(Boundary kind, int looks, double alpha = 0.05) {
    double lo = 1.9, hi = 3.0;
    for (int i = 0; i < 17; ++i) {
        const double c = (lo + hi) / 2;
        if (crossing_probability(boundaries(kind, looks, c)) > alpha) lo = c;
        else hi = c;
    }
    return (lo + hi) / 2;
}

/// Exact Binomial(n, p) draws by inverting a precomputed CDF (one uniform per draw).
class BinomialSampler {
  public:
    BinomialSampler(int n, double p) {
        double pmf = std::pow(1 - p, n), sum = 0;
        for (int k = 0; k <= n; ++k) {
            cdf_.push_back(sum += pmf);
            pmf *= static_cast<double>(n - k) / (k + 1) * p / (1 - p);
        }
        cdf_.back() = 1;
    }
    int operator()(Random& rng) const {
        return static_cast<int>(std::lower_bound(cdf_.begin(), cdf_.end(), rng.random()) - cdf_.begin());
    }

  private:
    Values cdf_;
};

/// z statistic of two arms with n users each and these numbers of conversions (pooled proportion).
inline double two_proportion_z(int treatment, int control, int n) {
    const double pooled = static_cast<double>(treatment + control) / (2.0 * n),
                 se = std::sqrt(pooled * (1 - pooled) * 2 / n);
    return se > 0 ? static_cast<double>(treatment - control) / n / se : 0;
}

struct PeekingOptions {
    int looks = 20, per_day = 1000;  ///< one look a day; new users per arm per day
    double rate = 0.05;              ///< conversion rate of both arms
    int experiments = 4000;
    Values bounds = {};  ///< one per look; empty: 1.96 every day, which is "peeking"
    i64 seed = 0;
};
/// A/A tests with a two-proportion z-test after every day. Returns, per experiment, the first day
/// (from 1) whose |z| exceeded its bound, or 0 if none did.
inline std::vector<int> peeking_simulation(const PeekingOptions& o = {}) {
    Random rng(o.seed);
    const BinomialSampler conversions(o.per_day, o.rate);
    const Values bounds = o.bounds.empty() ? Values(static_cast<std::size_t>(o.looks), Z_95) : o.bounds;
    std::vector<int> first_crossing;
    for (int e = 0; e < o.experiments; ++e) {
        int treatment = 0, control = 0, first = 0;
        for (int day = 1; day <= o.looks && first == 0; ++day) {
            treatment += conversions(rng);
            control += conversions(rng);
            if (std::fabs(two_proportion_z(treatment, control, day * o.per_day)) >
                bounds[static_cast<std::size_t>(day - 1)])
                first = day;
        }
        first_crossing.push_back(first);
    }
    return first_crossing;
}
/// Share of the experiments that declared a winner within the first `looks` looks.
inline double false_positive_rate(const std::vector<int>& first_crossing, int looks) {
    const auto n =
        std::count_if(first_crossing.begin(), first_crossing.end(), [&](int day) { return day > 0 && day <= looks; });
    return static_cast<double>(n) / static_cast<double>(first_crossing.size());
}

// ---------------------------------------------------------------- CUPED

inline int required_sample_size(double sigma, double delta, double alpha = 0.05, double power = 0.8) {
    const double z = normal_ppf(1 - alpha / 2) + normal_ppf(power);
    return static_cast<int>(std::ceil(2 * z * z * sigma * sigma / (delta * delta)));
}

/// One arm: for every user a covariate x (measured before the experiment) and the metric y.
struct Arm {
    Values x, y;
};
struct CupedResult {
    double theta;
    Comparison plain, cuped;  ///< treatment minus control
};
/// Plain and CUPED difference in means (treatment minus control) with standard errors and p-values.
/// theta = cov(X, Y) / var(X) is estimated on both arms pooled, as in Deng et al. (WSDM 2013), and
/// every y becomes y - theta (x - mean x); X must be measured BEFORE the experiment (unaffected by the
/// treatment). README section 16. Graded by observability_check.cpp section 9: "CUPED: var(adjusted)
/// / var(plain) == 1 - rho^2", "CUPED stays unbiased ...", "sample-size formula gives 80% power; ...".
inline CupedResult cuped_estimate(const Arm& treatment, const Arm& control) {
    Arm all = treatment;
    all.x.insert(all.x.end(), control.x.begin(), control.x.end());
    all.y.insert(all.y.end(), control.y.begin(), control.y.end());
    const double mean_x = average(all.x), theta = covariance(all.x, all.y, 1) / variance(all.x, 1);
    const auto adjusted = [&](const Arm& arm) {
        Values y = arm.y;
        for (std::size_t i = 0; i < y.size(); ++i) y[i] -= theta * (arm.x[i] - mean_x);
        return y;
    };
    return {theta, z_test(treatment.y, control.y), z_test(adjusted(treatment), adjusted(control))};
}

/// What the covariate of the simulated users measures.
enum class Covariate {
    BeforeExperiment,  ///< right: the treatment adds its effect to y only
    DuringExperiment   ///< the mistake: the treatment works by raising x, and y moves only through x
};
/// n users with a covariate X (mean 10, sd 3) and a metric Y (sd 3), corr(X, Y) = rho. `effect` is
/// what the treatment adds to the mean of Y (0 for the control arm).
inline Arm cuped_users(Random& rng, int n, double rho, double effect, Covariate kind = Covariate::BeforeExperiment) {
    Arm arm;
    const double rest = std::sqrt(1 - rho * rho);
    for (int i = 0; i < n; ++i) {
        const double r = std::sqrt(-2 * std::log(1 - rng.random())),
                     angle = 2 * std::numbers::pi * rng.random();         // Box-Muller
        const double z1 = r * std::cos(angle), z2 = r * std::sin(angle);  // two N(0, 1)
        if (kind == Covariate::BeforeExperiment) {
            arm.x.push_back(10 + 3 * z1);
            arm.y.push_back(10 + 3 * (rho * z1 + rest * z2) + effect);
        } else {  // adjusting for x subtracts the effect too
            const double x = 10 + 3 * z1 + effect / rho;
            arm.x.push_back(x);
            arm.y.push_back(10 + rho * (x - 10) + 3 * rest * z2);
        }
    }
    return arm;
}

struct CupedOptions {
    double rho;
    int reps = 500, users = 100;  ///< experiments; users per arm
    double effect = 0.3;
    Covariate covariate = Covariate::BeforeExperiment;
    i64 seed = 0;
};
inline std::vector<CupedResult> cuped_experiments(const CupedOptions& o) {
    Random rng(o.seed);
    std::vector<CupedResult> out;
    for (int i = 0; i < o.reps; ++i) {
        const Arm treatment = cuped_users(rng, o.users, o.rho, o.effect, o.covariate);
        const Arm control = cuped_users(rng, o.users, o.rho, 0, o.covariate);
        out.push_back(cuped_estimate(treatment, control));
    }
    return out;
}
/// The estimated effect of every experiment, with or without the adjustment.
inline Values plain_deltas(const std::vector<CupedResult>& runs) {
    Values v;
    for (const CupedResult& r : runs) v.push_back(r.plain.delta);
    return v;
}
inline Values cuped_deltas(const std::vector<CupedResult>& runs) {
    Values v;
    for (const CupedResult& r : runs) v.push_back(r.cuped.delta);
    return v;
}
/// var(CUPED estimate) / var(plain estimate): the theory says 1 - rho^2.
inline double variance_ratio(const std::vector<CupedResult>& runs) {
    return variance(cuped_deltas(runs), 1) / variance(plain_deltas(runs), 1);
}

/// Share of simulated experiments that detect the effect (p < 0.05) with n users per arm.
inline double power_simulation(int n, double rho, double effect, bool use_cuped, int reps = 300, i64 seed = 0) {
    int hits = 0;
    for (const CupedResult& r :
         cuped_experiments({.rho = rho, .reps = reps, .users = n, .effect = effect, .seed = seed}))
        hits += (use_cuped ? r.cuped : r.plain).p < 0.05;
    return static_cast<double>(hits) / reps;
}

// ---------------------------------------------------------------- ratio metrics

struct Ratio {
    double r, variance;
};
/// A per-page-view metric R = sum(clicks) / sum(views) when the randomization unit is the USER: users
/// are independent, page views are not (one user's views share that user's habits). For large n,
/// R - truth is about (mean(Y) - R mean(N)) / mu_N, so its variance is that of Y - R N, divided by
/// n mu_N^2:
///     var(R) ~ (var(Y) - 2 R cov(Y, N) + R^2 var(N)) / (n mu_N^2)
/// with Y, N the per-user totals (Deng, Knoblich, Lu, KDD 2018).
inline Ratio delta_method_ratio(const Values& clicks, const Values& views) {
    const double mean_views = average(views), r = average(clicks) / mean_views;
    const double spread = variance(clicks, 1) - 2 * r * covariance(clicks, views, 1) + r * r * variance(views, 1);
    return {r, spread / (static_cast<double>(clicks.size()) * mean_views * mean_views)};
}
/// The mistake: treat every page view as an independent trial that succeeds with probability r.
inline double naive_ratio_var(double r, double views) { return r * (1 - r) / views; }

/// Users with very different habits: 20% are engaged (they click 30% of their page views, 9.5 views on
/// average), 80% casual (3%, 2.5 views). clicks ~ Binomial(views, click rate), drawn exactly.
class RatioUsers {
  public:
    RatioUsers() {
        for (int v = 0; v <= MAX_VIEWS; ++v) engaged_.emplace_back(v, 0.30), casual_.emplace_back(v, 0.03);
    }
    struct Totals {
        Values clicks, views;  ///< per user
    };
    Totals draw(Random& rng, int n) const {
        Totals out;
        for (int i = 0; i < n; ++i) {
            const bool engaged = rng.random() < 0.2;
            const double mean = engaged ? 10 : 3;
            const int v = std::min(MAX_VIEWS, 1 + static_cast<int>(-std::log(1 - rng.random()) * (mean - 1)));
            out.clicks.push_back((engaged ? engaged_ : casual_)[static_cast<std::size_t>(v)](rng));
            out.views.push_back(v);
        }
        return out;
    }

  private:
    static constexpr int MAX_VIEWS = 60;
    std::vector<BinomialSampler> engaged_, casual_;  // one sampler per number of views
};

struct RatioArm {
    Ratio ratio;            ///< with the delta-method variance
    double naive_variance;  ///< with page views as independent trials
};
struct RatioExperiment {
    RatioArm treatment, control;
};
/// A/A tests of click-through per page view, randomized by user (n users per arm).
inline std::vector<RatioExperiment> ratio_aa_experiments(int experiments = 500, int n = 1000, i64 seed = 0) {
    Random rng(seed);
    const RatioUsers users;
    const auto arm = [&] {
        const auto [clicks, views] = users.draw(rng, n);
        const Ratio r = delta_method_ratio(clicks, views);
        return RatioArm{r, naive_ratio_var(r.r, total(views))};
    };
    std::vector<RatioExperiment> out;
    for (int i = 0; i < experiments; ++i) {
        const RatioArm treatment = arm();
        const RatioArm control = arm();
        out.push_back({treatment, control});
    }
    return out;
}
/// What the A/A tests say about both variances.
struct RatioSummary {
    double mean_ratio;
    double spread;                                        ///< variance of the ratio across all arms: the truth
    double delta_variance, naive_variance;                ///< average claimed variance
    double delta_false_positives, naive_false_positives;  ///< share of A/A tests with |z| > 1.96
};
inline RatioSummary summarize(const std::vector<RatioExperiment>& runs) {
    Values ratios, delta, naive;
    double fp_delta = 0, fp_naive = 0;
    for (const auto& [t, c] : runs) {
        for (const RatioArm& a : {t, c})
            ratios.push_back(a.ratio.r), delta.push_back(a.ratio.variance), naive.push_back(a.naive_variance);
        const double gap = std::fabs(t.ratio.r - c.ratio.r);
        fp_delta += gap / std::sqrt(t.ratio.variance + c.ratio.variance) > Z_95;
        fp_naive += gap / std::sqrt(t.naive_variance + c.naive_variance) > Z_95;
    }
    const auto n = static_cast<double>(runs.size());
    return {average(ratios), variance(ratios, 1), average(delta), average(naive), fp_delta / n, fp_naive / n};
}

// ---------------------------------------------------------------- many metrics

/// Positions 0..n-1 in order of increasing p-value.
inline std::vector<std::size_t> by_p_value(const Values& pvals) {
    std::vector<std::size_t> order(pvals.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return pvals[a] < pvals[b]; });
    return order;
}

/// Step-up procedure (Benjamini and Hochberg, 1995): sort the m p-values, find the largest k with
/// p_(k) <= k q / m, reject the k smallest. Controls the false discovery rate
/// E[false rejections / rejections] at q m0 / m <= q (m0: metrics that did not move) for independent
/// (or positively dependent) tests. Returns the indices rejected, sorted.
inline std::vector<std::size_t> benjamini_hochberg(const Values& pvals, double q = 0.05) {
    std::vector<std::size_t> order = by_p_value(pvals);
    std::size_t k = 0;
    for (std::size_t rank = 1; rank <= order.size(); ++rank)
        if (pvals[order[rank - 1]] <= static_cast<double>(rank) * q / static_cast<double>(order.size())) k = rank;
    order.resize(k);
    std::sort(order.begin(), order.end());
    return order;
}

/// BH-adjusted p-values: the smallest m p_(j) / j over the ranks j from this one up, capped at 1.
/// Rejecting adjusted values <= q gives the same set as the step-up rule (the check's reference).
inline Values bh_adjusted(const Values& pvals) {
    const std::vector<std::size_t> order = by_p_value(pvals);
    Values adjusted(pvals.size());
    double best = 1;
    for (std::size_t rank = order.size(); rank > 0; --rank) {
        const std::size_t i = order[rank - 1];
        adjusted[i] = best = std::min(best, static_cast<double>(order.size()) * pvals[i] / static_cast<double>(rank));
    }
    return adjusted;
}

struct ErrorRates {
    double fwer = 0;   ///< family-wise error rate: P(any false rejection)
    double fdr = 0;    ///< false discovery rate: average share of false ones among the rejections
    double power = 0;  ///< share of the real effects found
};
/// Each experiment reads 20 independent metrics: 4 truly moved (z ~ N(3, 1)), the rest did not
/// (z ~ N(0, 1)). For no correction, Bonferroni (p < q/m) and BH at q, the error rates and the power.
inline Dict<std::string, ErrorRates> multiple_metrics_simulation(int experiments = 2000, double q = 0.05,
                                                                 i64 seed = 0) {
    const std::size_t m = 20, real = 4;  // metrics 0 to 3 are the ones that moved
    Random rng(seed);
    Dict<std::string, ErrorRates> out;
    for (int e = 0; e < experiments; ++e) {
        Values p;
        for (std::size_t i = 0; i < m; ++i)
            p.push_back(2 * (1 - normal_cdf(std::fabs(rng.gauss(i < real ? 3 : 0, 1)))));
        const auto below = [&](double limit) {
            std::vector<std::size_t> rejected;
            for (std::size_t i = 0; i < m; ++i)
                if (p[i] < limit) rejected.push_back(i);
            return rejected;
        };
        const auto score = [&](const std::string& rule, const std::vector<std::size_t>& rejected) {
            const auto all = static_cast<double>(rejected.size());
            const auto wrong = static_cast<double>(
                std::count_if(rejected.begin(), rejected.end(), [&](std::size_t i) { return i >= real; }));
            out[rule].fwer += wrong > 0;
            out[rule].fdr += wrong / std::max(1.0, all);
            out[rule].power += (all - wrong) / static_cast<double>(real);
        };
        score("none", below(q));
        score("bonf", below(q / static_cast<double>(m)));
        score("bh", benjamini_hochberg(p, q));
    }
    for (auto& [rule, r] : out) r.fwer /= experiments, r.fdr /= experiments, r.power /= experiments;
    return out;
}

}  // namespace observability
