#pragma once
/// @file
/// SLOs, error budgets and multi-window multi-burn-rate alerting, from scratch.
///
/// An SLO turns "is the service healthy?" into arithmetic. With a 99.9% availability SLO over
/// 30 days, the **error budget** is 0.1% of the period's requests; the **burn rate** is how fast
/// you spend it relative to plan:
///
///     burn rate = error ratio / (1 - SLO)          (1.0 = budget exactly used up in 30 days)
///     budget consumed in a window = burn rate * window / period
///
/// Paging on "error ratio > 0.1% over 5 minutes" pages on every blip; paging on the 30-day
/// ratio pages days late. The Google SRE workbook's answer is to page when the budget is being
/// burned fast enough to matter, measured over a long window (significance) AND a short window
/// (the problem is still happening, so the alert resets quickly):
///
///     severity  long  short  burn rate  budget consumed when it fires
///     page      1 h   5 m    14.4       2%   = 14.4 * 1 / 720
///     page      6 h   30 m   6          5%   = 6 * 6 / 720
///     ticket    3 d   6 h    1          10%  = 1 * 72 / 720
///
///   Timeline / make_timeline()    requests and errors per minute for 30 days: diurnal traffic,
///                                 background errors, deploy blips, injected incidents
///   AlertRule / evaluate()        multi-window burn-rate rules evaluated every minute with
///                                 prefix sums (O(1) per window)
///   detection_time_formula()      closed form: t = burn * (1 - SLO) * window / error ratio
///   score()                       precision, recall, detection time and reset time of a rule
///                                 set against the incidents that really happened
///
///     ./run observability/slo

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"

namespace observability {

using namespace lab;

inline constexpr int MINUTES_PER_DAY = 1440, PERIOD_DAYS = 30;
inline constexpr int PERIOD_MIN = PERIOD_DAYS * MINUTES_PER_DAY;  // 43,200 minutes
inline constexpr double SLO = 0.999, BUDGET = 1 - SLO;

/// Burn rate that consumes `budget_fraction` of the period's budget in `window_min` minutes.
inline double burn_rate_for(double budget_fraction, double window_min) {
    return budget_fraction * PERIOD_MIN / window_min;
}
/// Fraction of the period's budget that this burn rate consumes in `window_min` minutes.
inline double budget_consumed(double burn, double window_min) { return burn * window_min / PERIOD_MIN; }

/// Minutes after a step to `error_ratio` (from ~0) until the window's average error ratio reaches
/// burn * budget, assuming flat traffic. Infinity if it never does.
///
/// t minutes in, the window holds t bad minutes, so its average is error_ratio * t / window.
inline double detection_time_formula(double burn, double window_min, double error_ratio) {
    const double threshold = burn * BUDGET;
    if (error_ratio < threshold) return std::numeric_limits<double>::infinity();
    return threshold * window_min / error_ratio;
}

struct AlertRule {
    std::string name;
    int long_min, short_min;  ///< window lengths in minutes; short_min = 0: a single-window rule
    double burn;
    double threshold() const { return burn * BUDGET; }
};
using Rules = std::vector<AlertRule>;

inline const Rules WORKBOOK_PAGE = {{"1h/5m @14.4x", 60, 5, 14.4}, {"6h/30m @6x", 360, 30, 6}};
inline const Rules WORKBOOK_TICKET = {{"3d/6h @1x", 3 * MINUTES_PER_DAY, 360, 1}};

inline const Dict<std::string, Rules> STRATEGIES = {
    {"ratio > SLO over 5m", {{"5m @1x", 5, 0, 1}}},
    {"ratio > 10x SLO over 5m", {{"5m @10x", 5, 0, 10}}},
    {"1h @14.4x (single window)", {{"1h @14.4x", 60, 0, 14.4}}},
    {"1h/5m @14.4x", {WORKBOOK_PAGE[0]}},
    {"workbook: 1h/5m@14.4 + 6h/30m@6", WORKBOOK_PAGE},
};

// ---------------------------------------------------------------- synthetic timelines

struct Incident {
    int start, duration;  ///< minutes
    double error_ratio;
    int end() const { return start + duration; }
};

/// Requests and errors per minute, with prefix sums so any window costs two subtractions.
class Timeline {
  public:
    Timeline(std::vector<double> requests, std::vector<double> errors, std::vector<Incident> incidents = {})
        : requests(std::move(requests)), errors(std::move(errors)), incidents(std::move(incidents)) {
        for (std::size_t m = 0; m < this->requests.size(); ++m) {
            requests_before_.push_back(requests_before_.back() + this->requests[m]);
            errors_before_.push_back(errors_before_.back() + this->errors[m]);
        }
    }
    int minutes() const { return static_cast<int>(requests.size()); }

    /// Error ratio over the `window` minutes ending at minute m (inclusive).
    double ratio(int m, int window) const {
        const int from = std::max(0, m + 1 - window);
        const double n = between(requests_before_, from, m + 1);
        return n ? between(errors_before_, from, m + 1) / n : 0;
    }
    /// Fraction of the 30-day error budget consumed by minutes [from, to).
    double budget_used(int from, int to) const {
        const double allowed = BUDGET * requests_before_.back() * PERIOD_MIN / minutes();
        return between(errors_before_, from, to) / allowed;
    }
    double budget_used() const { return budget_used(0, minutes()); }

    std::vector<double> requests, errors;
    std::vector<Incident> incidents;

  private:
    static double between(const std::vector<double>& before, int from, int to) {
        return before[static_cast<std::size_t>(to)] - before[static_cast<std::size_t>(from)];
    }
    std::vector<double> requests_before_{0}, errors_before_{0};  // totals of the minutes before each one
};

/// Number of random events when `mean` are expected: multiply uniforms until the product drops
/// below e^-mean (Knuth); for a large mean, round a normal with the same mean and variance.
inline i64 poisson(Random& rng, double mean) {
    if (mean >= 30) return std::max<i64>(0, round_even(rng.gauss(mean, std::sqrt(mean))));
    const double limit = std::exp(-mean);
    i64 k = 0;
    for (double p = rng.random(); p > limit; p *= rng.random()) ++k;
    return k;
}

struct TimelineOptions {
    i64 seed = 0;
    int minutes = PERIOD_MIN;
    double background = 0.0002;  ///< error ratio when nothing is wrong
    std::vector<Incident> incidents = {};
    /// false: exact expected counts, flat traffic and no blips (for closed-form checks)
    bool noise = true;
};
/// Per-minute traffic around 6,000 requests (+-60% over the day), background errors, two short
/// deploy blips a day (1-3 min of 1-5% errors: real but not page-worthy) and incidents.
inline Timeline make_timeline(const TimelineOptions& o = {}) {
    const double per_minute = 6000, swing = 0.6;
    const int blips_per_day = 2;
    Random rng(o.seed);
    std::vector<double> ratio(static_cast<std::size_t>(o.minutes), o.background);
    const auto at = [](int m) { return static_cast<std::size_t>(m); };
    if (o.noise)
        for (int i = 0; i < blips_per_day * o.minutes / MINUTES_PER_DAY; ++i) {
            const auto start = static_cast<int>(rng.randrange(o.minutes)), length = static_cast<int>(rng.randint(1, 3));
            for (int m = start; m < std::min(o.minutes, start + length); ++m)
                ratio[at(m)] = std::max(ratio[at(m)], rng.uniform(0.01, 0.05));
        }
    for (const Incident& inc : o.incidents)
        for (int m = inc.start; m < std::min(o.minutes, inc.end()); ++m)
            ratio[at(m)] = std::max(ratio[at(m)], inc.error_ratio);

    std::vector<double> requests, errors;
    for (int m = 0; m < o.minutes; ++m) {
        if (!o.noise) {
            requests.push_back(per_minute);
            errors.push_back(per_minute * ratio[at(m)]);
            continue;
        }
        const double time_of_day = 2 * std::numbers::pi * (m % MINUTES_PER_DAY) / MINUTES_PER_DAY;
        const i64 n = poisson(
            rng, per_minute * (1 + swing * std::sin(time_of_day - std::numbers::pi / 2)));  // lowest at midnight
        requests.push_back(static_cast<double>(n));
        errors.push_back(static_cast<double>(std::min(n, poisson(rng, static_cast<double>(n) * ratio[at(m)]))));
    }
    return Timeline(std::move(requests), std::move(errors), o.incidents);
}

/// Log-uniform severity (0.05% .. 30% errors) and duration (3 min .. 6 h), spaced apart: each
/// incident gets its own 12-hour slot.
inline std::vector<Incident> random_incidents(Random& rng, int n, int minutes = PERIOD_MIN) {
    const int slot_min = 720;
    std::vector<i64> slots = rng.sample_indices(minutes / slot_min - 2, n);
    std::sort(slots.begin(), slots.end());
    std::vector<Incident> out;
    for (const i64 s : slots) {
        const double ratio = std::exp(rng.uniform(std::log(0.0005), std::log(0.3)));
        const auto duration = static_cast<int>(std::exp(rng.uniform(std::log(3.0), std::log(360.0))));
        out.push_back({static_cast<int>((s + 1) * slot_min + rng.randrange(300)), duration, ratio});
    }
    return out;
}

// ---------------------------------------------------------------- alert evaluation and scoring

/// Firing state per minute: any rule whose long AND short window exceed its threshold.
inline std::vector<bool> evaluate(const Timeline& tl, const Rules& rules) {
    std::vector<bool> firing;
    for (int m = 0; m < tl.minutes(); ++m)
        firing.push_back(std::any_of(rules.begin(), rules.end(), [&](const AlertRule& r) {
            return tl.ratio(m, r.long_min) >= r.threshold() &&
                   (r.short_min == 0 || tl.ratio(m, r.short_min) >= r.threshold());
        }));
    return firing;
}

/// One page: the alert fires during minutes [start, end).
struct Episode {
    int start, end;
};
inline std::vector<Episode> episodes(const std::vector<bool>& firing) {
    std::vector<Episode> out;
    const auto n = static_cast<int>(firing.size());
    for (int m = 0; m < n; ++m) {
        if (!firing[static_cast<std::size_t>(m)]) continue;
        const int start = m;
        while (m < n && firing[static_cast<std::size_t>(m)]) ++m;
        out.push_back({start, m});
    }
    return out;
}

struct Score {
    int pages = 0, true_pages = 0, significant = 0, detected = 0;
    std::vector<double> detect_minutes, reset_minutes;
    double missed_budget = 0;  ///< budget consumed by significant incidents that never paged

    /// Of the pages, how many were real. Of the significant incidents, how many paged.
    double precision() const { return pages ? static_cast<double>(true_pages) / pages : 1; }
    double recall() const { return significant ? static_cast<double>(detected) / significant : 1; }

    Score& operator+=(const Score& o) {
        pages += o.pages;
        true_pages += o.true_pages;
        significant += o.significant;
        detected += o.detected;
        detect_minutes.insert(detect_minutes.end(), o.detect_minutes.begin(), o.detect_minutes.end());
        reset_minutes.insert(reset_minutes.end(), o.reset_minutes.begin(), o.reset_minutes.end());
        missed_budget += o.missed_budget;
        return *this;
    }
};

/// A page is "true" if it starts during an incident or within `grace` minutes after one. An incident
/// is significant if it consumed at least `significant_budget` of the 30-day budget; it is detected
/// if a page starts during it or within `grace` minutes after it ends.
inline Score score(const Timeline& tl, const Rules& rules, double significant_budget = 0.02, int grace = 60) {
    const auto belongs = [&](const Episode& e, const Incident& i) {
        return i.start <= e.start && e.start < i.end() + grace;
    };
    const std::vector<Episode> pages = episodes(evaluate(tl, rules));
    Score s;
    s.pages = static_cast<int>(pages.size());
    for (const Episode& e : pages)
        s.true_pages +=
            std::any_of(tl.incidents.begin(), tl.incidents.end(), [&](const Incident& i) { return belongs(e, i); });
    for (const Incident& inc : tl.incidents) {
        const double spent = tl.budget_used(inc.start, inc.end());
        if (spent < significant_budget) continue;
        ++s.significant;
        std::vector<Episode> hits;
        for (const Episode& e : pages)
            if (belongs(e, inc)) hits.push_back(e);
        if (hits.empty()) {
            s.missed_budget += spent;
            continue;
        }
        ++s.detected;
        s.detect_minutes.push_back(hits.front().start - inc.start);
        s.reset_minutes.push_back(std::max(0, hits.back().end - inc.end()));
    }
    return s;
}

/// The same random months for every strategy; scores are summed over the months.
inline Dict<std::string, Score> compare_strategies(int months = 6, int incidents_per_month = 12) {
    Dict<std::string, Score> totals;
    for (int seed = 0; seed < months; ++seed) {
        Random rng(1000 + seed);
        const Timeline tl = make_timeline({.seed = seed, .incidents = random_incidents(rng, incidents_per_month)});
        for (const auto& [name, rules] : STRATEGIES) totals[name] += score(tl, rules);
    }
    return totals;
}

/// The middle value after sorting (the upper one of the two when the count is even).
inline double middle_value(std::vector<double> xs) {
    if (xs.empty()) return std::numeric_limits<double>::quiet_NaN();
    std::sort(xs.begin(), xs.end());
    return xs[xs.size() / 2];
}

}  // namespace observability
