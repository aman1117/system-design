#pragma once
/// @file
/// Percentiles from scratch: exact, fixed-bucket (Prometheus-style), HDR-like and DDSketch.
///
/// A latency SLO is a statement about a percentile ("99% of requests under 300 ms"), but a
/// monitoring system cannot keep every latency of every request on every host. It keeps a
/// *summary* that is small, cheap to update, and - the property that decides everything at
/// scale - **mergeable**: the summary of host A plus the summary of host B must equal the
/// summary of A and B together, otherwise you cannot aggregate across hosts, regions or time.
///
///   exact_quantile(xs, q)      sort and index: the reference every sketch is checked against
///   FixedBucketHistogram       Prometheus `le` buckets + histogram_quantile() interpolation:
///                              mergeable, but the error depends on where your buckets are
///   HDRHistogram               log2 "magnitudes" x 2^p linear sub-buckets: relative error
///                              <= 2^-(p+1), fixed memory for a fixed value range
///   DDSketch                   buckets of geometric width gamma = (1+a)/(1-a): relative error
///                              <= a for EVERY quantile, mergeable bucket by bucket, and a
///                              "collapse the lowest buckets" rule to cap memory
///   average_of_quantiles()     the classic mistake: the mean of per-host p99s is not a p99
///
/// Key idea: a guarantee on *relative* error (the value is within 1% of the truth) is what
/// latency needs, because latencies span 6 orders of magnitude (50 us cache hit, 30 s timeout).
/// Log-spaced buckets give it with ~1,000 buckets for that whole range.
///
///     ./run observability/sketches

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace observability {

using namespace lab;

/// The value at 0-based position floor(q * (n - 1)) of the sorted data ("lower quantile"). This is
/// the definition DDSketch's guarantee is stated against.
inline double exact_quantile(std::vector<double> xs, double q) {
    std::sort(xs.begin(), xs.end());
    return xs[static_cast<std::size_t>(std::floor(q * static_cast<double>(xs.size() - 1)))];
}

/// What a dashboard computes when it averages each host's p99: NOT a quantile of anything.
inline double average_of_quantiles(const std::vector<std::vector<double>>& groups, double q) {
    double sum = 0;
    for (const auto& g : groups) sum += exact_quantile(g, q);
    return sum / static_cast<double>(groups.size());
}

// ---------------------------------------------------------------- fixed buckets (Prometheus histogram)

inline const std::vector<double> PROMETHEUS_DEFAULT_BUCKETS = {0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5, 10};

/// `le` buckets, like a Prometheus histogram: bucket i counts the values in (bounds[i-1], bounds[i]],
/// and a last bucket, +Inf, everything above. Merging = adding bucket counts (exact, any order).
class FixedBucketHistogram {
  public:
    explicit FixedBucketHistogram(std::vector<double> bounds = PROMETHEUS_DEFAULT_BUCKETS)
        : bounds(std::move(bounds)), counts(this->bounds.size() + 1) {}

    void add(double x, i64 n = 1) {
        const auto i = std::lower_bound(bounds.begin(), bounds.end(), x) - bounds.begin();  // first bound >= x
        counts[static_cast<std::size_t>(i)] += n;
        sum += x * static_cast<double>(n);
        count += n;
    }
    void merge(const FixedBucketHistogram& other) {
        if (bounds != other.bounds) throw std::invalid_argument("only histograms with identical buckets merge");
        for (std::size_t i = 0; i < counts.size(); ++i) counts[i] += other.counts[i];
        sum += other.sum;
        count += other.count;
    }
    /// Running totals: how many values are <= each bound.
    std::vector<i64> cumulative() const {
        std::vector<i64> out;
        i64 running = 0;
        for (const i64 c : counts) out.push_back(running += c);
        return out;
    }
    /// Prometheus' histogram_quantile(): find the bucket holding rank q * count and interpolate
    /// linearly inside it (assumes the observations are spread evenly in the bucket).
    double quantile(double q) const {
        if (count == 0) return std::numeric_limits<double>::quiet_NaN();
        const double rank = q * static_cast<double>(count);
        const std::vector<i64> cum = cumulative();
        std::size_t i = 0;
        while (static_cast<double>(cum[i]) < rank) ++i;
        if (i == bounds.size()) return bounds.back();  // the rank falls in +Inf: the best answer is the top bound
        const double lower = i ? bounds[i - 1] : 0, upper = bounds[i];
        const auto below = static_cast<double>(i ? cum[i - 1] : 0), in_bucket = static_cast<double>(counts[i]);
        return lower + (upper - lower) * (rank - below) / in_bucket;
    }

    std::vector<double> bounds;
    std::vector<i64> counts;
    double sum = 0;
    i64 count = 0;
};

/// Prometheus' ExponentialBuckets(start, factor, count).
inline std::vector<double> exponential_bounds(double start, double factor, int count) {
    std::vector<double> out;
    for (int i = 0; i < count; ++i) out.push_back(start * std::pow(factor, i));
    return out;
}
/// Prometheus' LinearBuckets(start, width, count).
inline std::vector<double> linear_bounds(double start, double width, int count) {
    std::vector<double> out;
    for (int i = 0; i < count; ++i) out.push_back(start + width * i);
    return out;
}

// ---------------------------------------------------------------- HDR histogram

/// HdrHistogram's layout for non-negative integers (e.g. microseconds).
///
/// Values below 2^(p+1) get their own bucket (exact). Above, a value v with L significant bits
/// keeps its top p+1 bits: bucket = (shift, v >> shift) with shift = L - (p+1). Every bucket is
/// [m * 2^shift, (m+1) * 2^shift) with m in [2^p, 2^(p+1)), so its width / lower edge <= 2^-p and
/// reporting the midpoint gives relative error <= 2^-(p+1).
class HDRHistogram {
  public:
    explicit HDRHistogram(int precision_bits = 7, i64 highest = 3'600'000'000)
        : p_(precision_bits), highest_(highest) {}

    void add(i64 v, i64 n = 1) {
        counts[index(std::clamp<i64>(v, 0, highest_))] += n;
        count += n;
    }
    void merge(const HDRHistogram& other) {
        for (const auto& [i, c] : other.counts) counts[i] += c;
        count += other.count;
    }
    double quantile(double q) const {
        const auto rank = static_cast<i64>(std::floor(q * static_cast<double>(count - 1)));
        i64 running = 0;
        for (const auto& [i, c] : counts) {
            running += c;
            if (running > rank) {
                const auto [lo, hi] = bucket_range(i);
                return static_cast<double>(lo + hi - 1) / 2;  // the middle of the integers lo .. hi-1
            }
        }
        throw std::logic_error("quantile of an empty histogram");
    }
    /// Real HdrHistogram allocates the whole array for [1, highest] up front.
    i64 allocated_buckets() const { return index(highest_) + 1; }

    std::map<i64, i64> counts;  ///< bucket index -> count, only the buckets in use
    i64 count = 0;

  private:
    i64 index(i64 v) const {
        if (v < (i64{1} << (p_ + 1))) return v;
        const int shift = std::bit_width(static_cast<u64>(v)) - (p_ + 1);
        return ((i64{shift} + 1) << p_) + (v >> shift) - (i64{1} << p_);
    }
    /// The values [first, second) that share a bucket.
    std::pair<i64, i64> bucket_range(i64 i) const {
        if (i < (i64{1} << (p_ + 1))) return {i, i + 1};
        const i64 shift = (i >> p_) - 1, m = (i & ((i64{1} << p_) - 1)) + (i64{1} << p_);
        return {m << shift, (m + 1) << shift};
    }
    int p_;
    i64 highest_;
};

// ---------------------------------------------------------------- DDSketch

/// DDSketch (Masson, Rim & Lee, VLDB 2019) for non-negative values.
///
/// gamma = (1 + alpha) / (1 - alpha). A positive x goes to bucket k = ceil(log_gamma(x)), which
/// covers (gamma^(k-1), gamma^k]. Answering with 2 * gamma^k / (gamma + 1) is within a relative
/// error alpha of every value in the bucket. Zeros (and anything below `min_value`) are counted
/// separately. If more than `max_buckets` buckets are in use, the lowest ones are collapsed into
/// one: low quantiles lose accuracy, high ones never do.
class DDSketch {
  public:
    explicit DDSketch(double alpha = 0.01, std::optional<std::size_t> max_buckets = std::nullopt,
                      double min_value = 1e-9)
        : gamma((1 + alpha) / (1 - alpha)),
          log_gamma(std::log(gamma)),
          max_buckets_(max_buckets),
          min_value_(min_value) {}

    int key(double x) const { return static_cast<int>(std::ceil(std::log(x) / log_gamma)); }
    double value(int k) const { return 2 * std::pow(gamma, k) / (gamma + 1); }

    /// Record n copies of a value x >= 0 (throw std::invalid_argument if negative). Below min_value_:
    /// zero_count += n. Otherwise bins[key(x)] += n, with key(x) = ceil(log_gamma(x)), then
    /// maybe_collapse(). Keeps `count` equal to the total added. README section 5. Graded by
    /// observability_check.cpp section 2: "DDSketch: |estimate - exact| <= alpha * exact ...",
    /// "merge ...", "collapsing ...".
    void add(double x, i64 n = 1) {
        if (x < 0) throw std::invalid_argument("this DDSketch stores non-negative values (use two for signed data)");
        count += n;
        if (x < min_value_) {
            zero_count += n;
            return;
        }
        bins[key(x)] += n;
        maybe_collapse();
    }

    void merge(const DDSketch& other) {
        if (std::fabs(gamma - other.gamma) > 1e-15) throw std::invalid_argument("sketches must share alpha to merge");
        for (const auto& [k, c] : other.bins) bins[k] += c;
        zero_count += other.zero_count;
        count += other.count;
        maybe_collapse();
    }

    /// Value at quantile q in [0, 1] (NaN if empty), lower-rank convention: rank = floor(q (count - 1)).
    /// Walk zero_count, then bins in increasing key order; return 0 if the rank falls among the zeros,
    /// else value(k) = 2 gamma^k / (gamma + 1) of the first bin whose running count exceeds the rank:
    /// within alpha of the exact order statistic. README section 5. Graded by
    /// observability_check.cpp section 2 (the DDSketch lines).
    double quantile(double q) const {
        if (count == 0) return std::numeric_limits<double>::quiet_NaN();
        const auto rank = static_cast<i64>(std::floor(q * static_cast<double>(count - 1)));
        i64 running = zero_count;
        if (rank < running) return 0;
        for (const auto& [k, c] : bins) {
            running += c;
            if (running > rank) return value(k);
        }
        return value(bins.rbegin()->first);
    }

    std::size_t num_buckets() const { return bins.size() + (zero_count ? 1 : 0); }
    /// Buckets needed to cover [lo, hi]: log_gamma(hi / lo).
    static int buckets_for_range(double alpha, double lo, double hi) {
        return static_cast<int>(std::ceil(std::log(hi / lo) / std::log((1 + alpha) / (1 - alpha))));
    }

    double gamma, log_gamma;
    std::map<int, i64> bins;  ///< bucket key -> count, in increasing key order
    i64 zero_count = 0, count = 0;
    bool collapsed = false;

  private:
    /// Over the cap: move the counts of the lowest buckets into the lowest one that stays.
    void maybe_collapse() {
        if (!max_buckets_) return;
        while (bins.size() > *max_buckets_) {
            const auto lowest = bins.begin();
            std::next(lowest)->second += lowest->second;
            bins.erase(lowest);
            collapsed = true;
        }
    }
    std::optional<std::size_t> max_buckets_;
    double min_value_;
};

// ---------------------------------------------------------------- synthetic latencies

/// Kinds of latency distributions (values in seconds).
enum class Latency {
    Lognormal,    ///< median 50 ms, a realistic long tail
    Exponential,  ///< mean 30 ms
    Uniform,      ///< 1 ms to 1 s
    Pareto,       ///< at least 10 ms, a very heavy tail
    Bimodal       ///< cache hits at ~0.5 ms, misses at ~40 ms, a few 1 s timeouts
};

inline double draw_latency(Random& rng, Latency kind) {
    switch (kind) {
        case Latency::Lognormal:
            return std::exp(rng.gauss(std::log(0.05), 0.8));
        case Latency::Exponential:
            return rng.expovariate(1 / 0.03);
        case Latency::Uniform:
            return rng.uniform(0.001, 1.0);
        case Latency::Pareto:
            return 0.01 * rng.paretovariate(1.5);
        case Latency::Bimodal:
            break;
    }
    const double u = rng.random();
    if (u < 0.80) return std::exp(rng.gauss(std::log(0.0005), 0.3));
    if (u < 0.995) return std::exp(rng.gauss(std::log(0.04), 0.4));
    return 1.0 + rng.random() * 0.01;
}
inline std::vector<double> latency_sample(Random& rng, i64 n, Latency kind = Latency::Lognormal) {
    std::vector<double> xs(static_cast<std::size_t>(n));
    for (double& x : xs) x = draw_latency(rng, kind);
    return xs;
}

struct Fleet {
    i64 seed = 7;
    int hosts = 10, per_host = 2000;
    int bad_hosts = 1;
    double bad_share = 0.3;  ///< requests a slow host serves, relative to a healthy one
};
/// The latencies of every host: healthy ones plus a few slow ones that serve a smaller share of the
/// traffic (a degraded host typically gets fewer requests: the load balancer backs off it).
inline std::vector<std::vector<double>> fleet_latencies(const Fleet& fleet = {}) {
    Random rng(fleet.seed);
    std::vector<std::vector<double>> groups;
    for (int h = 0; h < fleet.hosts; ++h) {
        if (h >= fleet.bad_hosts) {
            groups.push_back(latency_sample(rng, fleet.per_host));
            continue;
        }
        std::vector<double> slow(static_cast<std::size_t>(fleet.per_host * fleet.bad_share));
        for (double& x : slow) x = std::exp(rng.gauss(std::log(0.4), 0.7));
        groups.push_back(slow);
    }
    return groups;
}
/// All values of all groups in one list.
inline std::vector<double> pooled(const std::vector<std::vector<double>>& groups) {
    std::vector<double> all;
    for (const auto& g : groups) all.insert(all.end(), g.begin(), g.end());
    return all;
}

inline double relative_error(double estimate, double truth) {
    return truth ? std::fabs(estimate - truth) / truth : std::fabs(estimate);
}

/// One sketch per host, merged into one: what every host should ship instead of its p99.
inline DDSketch merged_sketch(const std::vector<std::vector<double>>& groups, double alpha = 0.01) {
    DDSketch merged(alpha);
    for (const auto& g : groups) {
        DDSketch host(alpha);
        for (const double x : g) host.add(x);
        merged.merge(host);
    }
    return merged;
}

}  // namespace observability
