#pragma once
/// @file
/// Metric types from scratch: counters, gauges, histograms, labels, rate() and cardinality.
///
/// A metric is a number you update in-process and a scraper samples periodically. The *type*
/// decides which math is legal on the samples afterwards:
///
///   Counter     only goes up (resets to 0 when the process restarts). Never graph it raw:
///               graph increase()/rate(), which must detect and repair resets.
///   Gauge       goes up and down (queue depth, memory). Sample it; you can average or max it.
///   Histogram   a set of counters, one per `le` bucket, plus _sum and _count. Because they are
///               counters they can be added across hosts and subtracted across time, so you
///               can compute "p99 over the last 5 minutes over the whole fleet".
///   Summary     quantiles computed inside each process: cheap to read, impossible to aggregate
///               (average_of_quantiles() in sketches.hpp shows why).
///
///   Registry::render()         the Prometheus text exposition format
///   increase(samples)          counter increase over a window with reset detection
///   series_count(labels)       cardinality = product of label value counts (the bill)
///   scrape(...)                a toy process: it restarts while a scraper samples its counter
///
/// Key idea: every distinct combination of label values is a separate time series with its
/// own memory, index entry and storage. Cardinality multiplies; it never adds.
///
///     ./run observability/metrics

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace observability {

using namespace lab;

/// Label names and values, in name order. Each distinct combination is one time series.
using Labels = std::map<std::string, std::string>;

/// {code="200",method="GET"}, or nothing when there are no labels. `le` adds the upper bound of a
/// histogram bucket as a last label.
inline std::string label_text(const Labels& labels, const std::string& le = "") {
    std::vector<std::string> parts;
    for (const auto& [name, value] : labels) parts.push_back(name + "=\"" + value + "\"");
    if (!le.empty()) parts.push_back("le=\"" + le + "\"");
    return parts.empty() ? "" : "{" + join(parts, ",") + "}";
}

// ---------------------------------------------------------------- metric types

/// Anything a registry can expose: a name, a help text and lines of `name{labels} value`.
class Metric {
  public:
    Metric(std::string name, std::string help) : name(std::move(name)), help(std::move(help)) {}
    virtual ~Metric() = default;
    virtual std::vector<std::string> render() const = 0;

    std::string name, help;

  protected:
    std::vector<std::string> header(const std::string& type) const {
        return {"# HELP " + name + " " + help, "# TYPE " + name + " " + type};
    }
    std::vector<std::string> one_line_per_series(const std::string& type,
                                                 const std::map<Labels, double>& values) const {
        std::vector<std::string> out = header(type);
        for (const auto& [labels, v] : values) out.push_back(f("{}{} {:g}", name, label_text(labels), v));
        return out;
    }
};

class Counter : public Metric {
  public:
    using Metric::Metric;
    void inc(const Labels& labels = {}, double amount = 1) {
        if (amount < 0) throw std::invalid_argument("counters only go up; use a Gauge");
        values_[labels] += amount;
    }
    std::vector<std::string> render() const override { return one_line_per_series("counter", values_); }

  private:
    std::map<Labels, double> values_;
};

class Gauge : public Metric {
  public:
    using Metric::Metric;
    void set(double value, const Labels& labels = {}) { values_[labels] = value; }
    std::vector<std::string> render() const override { return one_line_per_series("gauge", values_); }

  private:
    std::map<Labels, double> values_;
};

class Histogram : public Metric {
  public:
    /// `bounds`: the upper bound of each bucket, increasing. A last bucket, +Inf, is implicit.
    Histogram(std::string name, std::string help, std::vector<double> bounds)
        : Metric(std::move(name), std::move(help)), bounds_(std::move(bounds)) {}

    void observe(double x, const Labels& labels = {}) {
        Series& s = series_[labels];
        s.counts.resize(bounds_.size() + 1);
        const auto bucket = std::lower_bound(bounds_.begin(), bounds_.end(), x) - bounds_.begin();  // first bound >= x
        ++s.counts[static_cast<std::size_t>(bucket)];
        s.sum += x;
    }
    /// Buckets are exposed as running totals: le="0.1" counts everything up to 0.1.
    std::vector<std::string> render() const override {
        std::vector<std::string> out = header("histogram");
        for (const auto& [labels, s] : series_) {
            i64 running = 0;
            for (std::size_t i = 0; i < s.counts.size(); ++i) {
                running += s.counts[i];
                const std::string le = i < bounds_.size() ? f("{:g}", bounds_[i]) : "+Inf";
                out.push_back(f("{}_bucket{} {}", name, label_text(labels, le), running));
            }
            out.push_back(f("{}_sum{} {:g}", name, label_text(labels), s.sum));
            out.push_back(f("{}_count{} {}", name, label_text(labels), running));
        }
        return out;
    }
    /// Time series this histogram costs: per label set, one per bound, plus +Inf, _sum and _count.
    i64 series() const { return static_cast<i64>(series_.size() * (bounds_.size() + 3)); }

  private:
    struct Series {
        std::vector<i64> counts;
        double sum = 0;
    };
    std::vector<double> bounds_;
    std::map<Labels, Series> series_;
};

class Registry {
  public:
    /// Take over a metric and return a reference to update it with.
    template <class M>
    M& add(M metric) {
        auto owned = std::make_unique<M>(std::move(metric));
        M& ref = *owned;
        metrics_.push_back(std::move(owned));
        return ref;
    }
    /// The body of GET /metrics.
    std::string render() const {
        std::vector<std::string> lines;
        for (const auto& m : metrics_)
            for (const std::string& line : m->render()) lines.push_back(line);
        return join(lines, "\n") + "\n";
    }

  private:
    std::vector<std::unique_ptr<Metric>> metrics_;
};

// ---------------------------------------------------------------- querying counters

/// One scraped value of a counter.
struct Sample {
    double t, value;
};

/// Total increase of a counter over the samples, like PromQL's increase() without the
/// extrapolation to the window edges: any drop means the process restarted and the counter
/// started again from 0, so the new value is itself the increase since then.
inline double increase(const std::vector<Sample>& samples) {
    double total = 0;
    for (std::size_t i = 1; i < samples.size(); ++i) {
        const double prev = samples[i - 1].value, cur = samples[i].value;
        total += cur >= prev ? cur - prev : cur;
    }
    return total;
}

/// last - first: what you get if you forget about restarts (negative control).
inline double naive_increase(const std::vector<Sample>& samples) {
    return samples.back().value - samples.front().value;
}

struct Scrape {
    std::vector<Sample> samples;
    double served = 0;  ///< the true number of requests between the first and the last scrape
};
/// A process serving ~100 req/s whose requests_total counter is scraped every `interval` seconds;
/// it restarts `restarts` times (counter back to 0).
inline Scrape scrape(i64 seed = 3, int restarts = 3, int minutes = 120, int interval = 15) {
    Random rng(seed);
    const int steps = minutes * 60 / interval;
    std::set<i64> restart_at;
    for (const i64 i : rng.sample_indices(steps - 20, restarts)) restart_at.insert(10 + i);
    Scrape out;
    double counter = 0;
    for (int step = 0; step <= steps; ++step) {
        if (restart_at.count(step)) {
            // Requests served between the previous scrape and the crash are lost with the
            // process's memory; only the ones after the restart are visible.
            const i64 before = rng.randint(0, 100 * interval);
            out.served += 100.0 * interval;
            counter = static_cast<double>(100 * interval - before);
        } else if (step > 0) {
            const auto n = static_cast<double>(rng.randint(90 * interval, 110 * interval));
            counter += n;
            out.served += n;
        }
        out.samples.push_back({static_cast<double>(step * interval), counter});
    }
    return out;
}

// ---------------------------------------------------------------- cardinality

/// Number of time series a metric can produce: `per_series` times the number of values of every
/// label. The names do not matter, only how many values each label has.
inline i64 series_count(const Dict<std::string, i64>& label_values, i64 per_series = 1) {
    i64 n = per_series;
    for (const auto& [label, values] : label_values) n *= values;
    return n;
}

struct Rung {
    std::string added;  ///< the label added at this step
    i64 series;
    double gib;
};
/// Add labels one at a time to an HTTP latency histogram with 14 series per label set: 11 default
/// buckets + +Inf + _sum + _count.
inline std::vector<Rung> cardinality_ladder(double bytes_per_series = 4096) {
    const Dict<std::string, i64> steps = {{"service", 50}, {"instance", 20},     {"endpoint", 30}, {"status_code", 8},
                                          {"region", 6},   {"customer_tier", 4}, {"user_id", 1000}};
    Dict<std::string, i64> labels;
    const auto rung = [&](const std::string& added) {
        const i64 n = series_count(labels, 14);
        return Rung{added, n, static_cast<double>(n) * bytes_per_series / (1 << 30)};
    };
    std::vector<Rung> ladder = {rung("(none)")};
    for (const auto& [name, values] : steps) {
        labels[name] = values;
        ladder.push_back(rung(f("+{} ({})", name, values)));
    }
    return ladder;
}

}  // namespace observability
