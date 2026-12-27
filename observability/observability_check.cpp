/// Correctness checks for everything in observability/: every sketch, encoder, sampler and
/// alert rule is compared with a brute-force reference, a closed-form formula or an invariant,
/// over seeded random trials. Negative controls show that the broken variants fail.
///
///   1. Percentiles and histograms: bucket merge == histogram of the union; histogram_quantile
///      lands in the right bucket; the mean of per-host p99s is NOT the p99 (negative control)
///   2. DDSketch and HDR: relative error <= alpha for every quantile of 5 distributions;
///      merge == sketch of the union; collapsing keeps the tail exact-to-alpha; fixed buckets
///      break the relative-error bound (negative control)
///   3. Gorilla: decode(encode(x)) == x bit for bit (NaN payloads, -0.0, inf, every timestamp
///      code), compression ratios on realistic series
///   4. Metrics: increase() survives counter resets (last - first does not); exposition format
///      invariants; cardinality == brute-force enumeration
///   5. Tracing: traceparent round trip and validation; propagation forms one tree per trace;
///      critical path from timestamps == brute-force longest path; head vs tail sampling;
///      independent per-service sampling breaks traces (negative control)
///   6. SLOs: the SRE workbook burn-rate table; budget consumed = burn * window / period;
///      detection time == closed form; no page on a noisy healthy month (the naive threshold
///      pages dozens of times: negative control); multiwindow alerts reset fast
///   7. Wide events: dynamic sampling keeps every error, weighted counts are right on average, and
///      only it finds the needle
///   8. Logging pipeline: scrub() removes every planted secret and keeps look-alikes (the naive
///      patterns do neither: negative control); full-text and label-only queries == grep; the chunk
///      compressor gives back every byte
///   9. Experiments: chi-square tail == closed forms; hash assignment is uniform and independent
///      across salts (a reused salt is not: negative control); the SRM gate catches a lossy
///      treatment; peeking false positives == the grid recursion == simulation (and are far
///      above 5%: negative control); Pocock/O'Brien-Fleming constants == published tables;
///      CUPED variance == (1 - rho^2) x plain, unbiased, while an in-experiment covariate erases
///      the effect (negative control); the sample-size formula delivers 80% power; the delta-method
///      variance of a per-page-view ratio == its simulated spread, while a per-page-view binomial
///      SE inflates A/A false positives (negative control); Benjamini-Hochberg == adjusted-p
///      reference and holds the FDR, while 20 uncorrected metrics find false wins (negative control)
///
///     ./run observability/observability_check
#include <cmath>
#include <limits>
#include <map>
#include <set>

#include "common/check.hpp"
#include "observability/compress.hpp"
#include "observability/events.hpp"
#include "observability/experiments.hpp"
#include "observability/gorilla.hpp"
#include "observability/logs.hpp"
#include "observability/metrics.hpp"
#include "observability/sketches.hpp"
#include "observability/slo.hpp"
#include "observability/tracing.hpp"

using namespace observability;

namespace {

const Values QUANTILES = {0.0, 0.01, 0.1, 0.25, 0.5, 0.75, 0.9, 0.95, 0.99, 0.999, 1.0};
const std::vector<Latency> KINDS = {Latency::Lognormal, Latency::Exponential, Latency::Uniform, Latency::Pareto,
                                    Latency::Bimodal};

/// Feed every value to any sketch that has add().
template <class Sketch>
Sketch filled(Sketch sketch, const Values& xs) {
    for (const double x : xs) sketch.add(x);
    return sketch;
}
double ratio(std::size_t part, std::size_t whole) { return static_cast<double>(part) / static_cast<double>(whole); }

// ---------------------------------------------------------------- 1

void check_histograms(Checks& checks) {
    checks.section("1. Percentiles and fixed-bucket histograms");
    Random rng(1);
    bool same = true, in_bucket = true;
    int trials = 0;
    for (int trial = 0; trial < 30; ++trial) {
        FixedBucketHistogram merged;
        Values all;
        for (const Latency kind : {Latency::Lognormal, Latency::Exponential, Latency::Bimodal}) {
            const i64 n = rng.randint(50, 500);
            const Values part = latency_sample(rng, n, kind);
            merged.merge(filled(FixedBucketHistogram(), part));
            all.insert(all.end(), part.begin(), part.end());
        }
        const FixedBucketHistogram whole = filled(FixedBucketHistogram(), all);
        same &= merged.counts == whole.counts && merged.count == whole.count;
        const auto bucket = [&](double x) {
            return std::lower_bound(whole.bounds.begin(), whole.bounds.end(), x) - whole.bounds.begin();
        };
        for (const double q : {0.5, 0.9, 0.99}) {
            // Interpolation stays inside the bucket that holds the true quantile (or its neighbour,
            // since rank q*n and floor(q*(n-1)) can straddle a bucket edge).
            in_bucket &= std::abs(bucket(whole.quantile(q)) - bucket(exact_quantile(all, q))) <= 1;
            ++trials;
        }
    }
    checks.report("merged bucket counts == histogram of the union", same, "30 trials x 3 hosts");
    checks.report("histogram_quantile() lands in the true quantile's bucket", in_bucket,
                  f("{} quantiles; error is bounded by the bucket width, not by alpha", trials));

    const auto hosts = fleet_latencies();
    const double mean = average_of_quantiles(hosts, 0.99), truth = exact_quantile(pooled(hosts), 0.99),
                 merged = merged_sketch(hosts).quantile(0.99);
    checks.report("negative control: mean of per-host p99s is not the fleet p99",
                  relative_error(mean, truth) > 0.10 && relative_error(merged, truth) <= 0.01,
                  f("mean of p99s {:.0f} ms vs true {:.0f} ms ({:.0%} off); merged sketches {:.0f} ms", mean * 1e3,
                    truth * 1e3, relative_error(mean, truth), merged * 1e3));
}

// ---------------------------------------------------------------- 2

void check_sketches(Checks& checks) {
    checks.section("2. DDSketch and HDR histogram");
    Random rng(2);
    double worst = 0;
    int quantiles = 0;
    for (const double alpha : {0.005, 0.01, 0.05})
        for (const Latency kind : KINDS) {
            const Values xs = latency_sample(rng, 5000, kind);
            const DDSketch s = filled(DDSketch(alpha), xs);
            for (const double q : QUANTILES) {
                worst = std::max(worst, relative_error(s.quantile(q), exact_quantile(xs, q)) / alpha);
                ++quantiles;
            }
        }
    checks.report("DDSketch: |estimate - exact| <= alpha * exact for every quantile", worst <= 1 + 1e-9,
                  f("{} quantiles, 5 distributions, alpha 0.5%/1%/5%: worst = {:.3f} alpha", quantiles, worst));

    bool equal = true;
    for (int trial = 0; trial < 20; ++trial) {
        std::vector<DDSketch> parts;
        Values all;
        for (int i = 0; i < 4; ++i) {
            const i64 n = rng.randint(1, 800);
            const Values part = latency_sample(rng, n, rng.choice(KINDS));
            parts.push_back(filled(DDSketch(0.01), part));
            all.insert(all.end(), part.begin(), part.end());
        }
        rng.shuffle(parts);
        DDSketch merged(0.01);
        for (const DDSketch& s : parts) merged.merge(s);
        const DDSketch whole = filled(DDSketch(0.01), all);
        equal &= merged.bins == whole.bins && merged.count == whole.count;
    }
    checks.report("DDSketch: merge (any order) == sketch of the union, bucket for bucket", equal,
                  "20 trials x 4 sketches");

    Values xs = latency_sample(rng, 20'000);
    const DDSketch full = filled(DDSketch(0.01), xs), capped = filled(DDSketch(0.01, 120), xs);
    const auto error = [&](const auto& sketch, double q) {
        return relative_error(sketch.quantile(q), exact_quantile(xs, q));
    };
    bool tail_ok = true;
    for (const double q : {0.75, 0.9, 0.99, 0.999}) tail_ok &= error(capped, q) <= 0.01;
    checks.report(
        "DDSketch collapsing: 120 buckets keep p75..p99.9 within alpha, p1 pays",
        tail_ok && capped.collapsed && error(capped, 0.01) > 0.01,
        f("{} -> {} buckets, p1 error {:.0%}", full.num_buckets(), capped.num_buckets(), error(capped, 0.01)));

    double worst_hdr = 0;
    for (const int p : {5, 7, 10}) {
        HDRHistogram h(p);
        Values us;  // whole microseconds
        for (const double x : latency_sample(rng, 5000, Latency::Pareto)) us.push_back(std::floor(x * 1e6));
        for (const double v : us) h.add(static_cast<i64>(v));
        for (const double q : QUANTILES)
            worst_hdr =
                std::max(worst_hdr, relative_error(h.quantile(q), exact_quantile(us, q)) / std::pow(2, -(p + 1)));
    }
    checks.report("HDR: relative error <= 2^-(p+1) for every quantile", worst_hdr <= 1,
                  f("p = 5, 7, 10 on Pareto latencies in us: worst = {:.3f} x bound", worst_hdr));

    xs = latency_sample(rng, 20'000, Latency::Pareto);
    const FixedBucketHistogram prom = filled(FixedBucketHistogram(), xs);
    const DDSketch dd = filled(DDSketch(0.01), xs);
    checks.report("negative control: default Prometheus buckets break a 1% relative-error bound",
                  std::max(error(prom, 0.99), error(prom, 0.999)) > 0.05,
                  f("Pareto tail: p99 off {:.0%}, p99.9 off {:.0%}; DDSketch {:.2%}", error(prom, 0.99),
                    error(prom, 0.999), error(dd, 0.999)));
}

// ---------------------------------------------------------------- 3

/// Equal down to the last bit: unlike ==, this tells -0.0 from 0.0 and compares NaNs.
bool same_bits(const std::vector<Point>& a, const std::vector<Point>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const Point& p, const Point& q) {
        return p.t == q.t && float_to_bits(p.value) == float_to_bits(q.value);
    });
}

void check_gorilla(Checks& checks) {
    checks.section("3. Gorilla compression");
    Random rng(3);
    const double inf = std::numeric_limits<double>::infinity();
    Values specials = {0.0, -0.0, inf, -inf};
    specials.push_back(std::numeric_limits<double>::denorm_min());
    specials.push_back(std::numeric_limits<double>::max());
    specials.insert(specials.end(), {bits_to_float(0x7FF8000000000001), bits_to_float(0xFFF0000000DEAD01), 1.0, 1.0});
    const std::vector<i64> jumps = {0, 0, 0, 1, -1, 50, -60, 200, -250, 2000, -2000, 100'000};
    bool exact = true;
    CodeStats st;
    std::size_t n_points = 0;
    for (int trial = 0; trial < 60; ++trial) {
        i64 t = rng.randrange(i64{1} << 40);
        std::vector<Point> points;
        const i64 n = rng.randint(1, 300);
        for (i64 i = 0; i < n; ++i) {
            double v;
            if (rng.random() < 0.2) {
                v = rng.choice(specials);
            } else {
                const Values candidates = {rng.random(), static_cast<double>(rng.randint(0, 9)), rng.gauss(0, 1e6)};
                v = rng.choice(candidates);
            }
            points.push_back({t, v});
            const i64 jump = rng.choice(jumps);
            t += i == 0 ? 60 + rng.randint(-5, 5) : std::max<i64>(0, 60 + jump);
        }
        exact &= same_bits(decode(encode(points, &st)), points);
        n_points += points.size();
    }
    checks.report("decode(encode(x)) == x bit for bit (NaN payloads, -0.0, inf, subnormals)", exact,
                  f("60 blocks, {:,} points", n_points));
    checks.report("every timestamp and value code path exercised",
                  st.dod_zero && st.dod_7bit && st.dod_9bit && st.dod_12bit && st.dod_32bit && st.value_same &&
                      st.value_reuse_window && st.value_new_window,
                  f("dod_zero={}, dod_7bit={}, dod_9bit={}, dod_12bit={}, dod_32bit={}", st.dod_zero, st.dod_7bit,
                    st.dod_9bit, st.dod_12bit, st.dod_32bit));

    Dict<std::string, double> bits;
    double timestamp_bits = 0;
    for (const auto& [name, points] : realistic_series()) {
        const Measured m = bits_per_point(points);
        bits[split(name, " (")[0]] = m.bits_per_point;
        // All series have the same timestamps, so any of them will do.
        timestamp_bits = static_cast<double>(m.stats.timestamp_bits) / static_cast<double>(points.size() - 1);
    }
    const bool ok = bits.at("constant") < 4 && bits.at("integer gauge") < 8 && bits.at("counter") < 32 &&
                    bits.at("random float64") > 50 && timestamp_bits < 2.5;
    Strings shown;
    for (const auto& [name, b] : bits) shown.push_back(f("{} {:.1f}", name, b));
    checks.report("compression on realistic series (raw = 128 bits/point)", ok,
                  f("{} bits/pt; timestamps {:.2f} bits", join(shown, ", "), timestamp_bits));
}

// ---------------------------------------------------------------- 4

void check_metrics(Checks& checks) {
    checks.section("4. Metric types, counter resets and cardinality");
    double worst_good = 0, best_bad = 1;
    for (int seed = 0; seed < 10; ++seed) {
        const Scrape s = scrape(seed, 1 + seed % 4);
        worst_good = std::max(worst_good, relative_error(increase(s.samples), s.served));
        best_bad = std::min(best_bad, relative_error(naive_increase(s.samples), s.served));
    }
    checks.report("increase() with reset detection matches the requests served", worst_good < 0.01,
                  f("10 scrapes, 1-4 restarts: worst error {:.2%} (crash-lost requests)", worst_good));
    checks.report("negative control: last - first ignores restarts", best_bad > 0.2,
                  f("best case still {:.0%} off", best_bad));

    Registry reg;
    Counter& requests = reg.add(Counter("req_total", "r"));
    auto& latency = reg.add(observability::Histogram("lat_seconds", "l", {0.1, 0.5, 1.0}));
    Random rng(4);
    std::map<std::string, i64> served;
    for (int i = 0; i < 500; ++i) {
        const std::string svc(1, rng.choice("ab"));
        ++served[svc];
        requests.inc({{"svc", svc}});
        latency.observe(rng.expovariate(2.0), {{"svc", svc}});
    }
    const std::string text = reg.render();
    const Strings lines = split_lines(text);
    bool monotone = true, inf_ok = true;
    for (const auto& [svc, n] : served) {
        std::vector<i64> buckets;
        for (const std::string& line : lines)
            if (line.starts_with("lat_seconds_bucket") && contains(line, "svc=\"" + svc + "\""))
                buckets.push_back(std::stoll(split(line).back()));
        monotone &= std::is_sorted(buckets.begin(), buckets.end());
        inf_ok &= buckets.back() == n && contains(text, f("req_total{{svc=\"{}\"}} {}\n", svc, n)) &&
                  contains(text, f("lat_seconds_count{{svc=\"{}\"}} {}\n", svc, n));
    }
    checks.report("exposition: cumulative buckets monotone, +Inf == _count == counter", monotone && inf_ok,
                  f("{} lines, {} histogram series", lines.size(), latency.series()));

    const Dict<std::string, i64> labels = {{"service", 3}, {"endpoint", 4}, {"status", 5}, {"region", 2}};
    std::set<std::vector<i64>> combinations = {{}};  // enumerate every combination of label values
    for (const auto& [label, values] : labels) {
        std::set<std::vector<i64>> longer;
        for (std::vector<i64> c : combinations)
            for (i64 v = 0; v < values; ++v) {
                c.push_back(v);
                longer.insert(c);
                c.pop_back();
            }
        combinations = longer;
    }
    checks.report(
        "cardinality == product of label cardinalities", series_count(labels) == static_cast<i64>(combinations.size()),
        f("{} series; one more label of 1,000 values -> {:,}", combinations.size(), series_count(labels) * 1000));
}

// ---------------------------------------------------------------- 5

bool one_tree(const Trace& trace) {
    std::set<u64> ids;
    int roots = 0;
    for (const Span& s : trace) ids.insert(s.span_id), roots += !s.parent_id;
    return roots == 1 && trace.size() == 10 && std::all_of(trace.begin(), trace.end(), [&](const Span& s) {
               return s.trace_id == trace[0].trace_id && (!s.parent_id || ids.count(*s.parent_id));
           });
}

void check_tracing(Checks& checks) {
    checks.section("5. Tracing: propagation, critical path and sampling");
    Random rng(5);
    bool round_trip = true;
    for (int i = 0; i < 500; ++i) {
        SpanContext ctx;
        ctx.trace_id.lo = rng.getrandbits(64) | 1;
        ctx.trace_id.hi = rng.getrandbits(64);
        ctx.span_id = rng.getrandbits(64) | 1;
        ctx.sampled = rng.random() < 0.5;
        round_trip &= parse_traceparent(format_traceparent(ctx)) == ctx;
    }
    const Strings bad = {"00-" + std::string(32, '0') + "-00f067aa0ba902b7-01",
                         "00-4bf92f3577b34da6a3ce929d0e0e4736-" + std::string(16, '0') + "-01",
                         "ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
                         "00-4BF92F3577B34DA6A3CE929D0E0E4736-00f067aa0ba902b7-01",
                         "00-4bf92f3577b34da6a3ce929d0e0e473-00f067aa0ba902b7-01",
                         "garbage"};
    const bool rejected =
        std::none_of(bad.begin(), bad.end(), [](const std::string& h) { return parse_traceparent(h).has_value(); });
    checks.report("traceparent: 500 round trips; malformed headers rejected", round_trip && rejected,
                  f("{} invalid: zero ids, version ff, uppercase, short id, garbage", bad.size()));

    const std::vector<Trace> traces = simulate_traces(3000, 6).traces;
    checks.report("propagation: one root, one trace id, every parent exists",
                  std::all_of(traces.begin(), traces.end(), one_tree), f("{:,} traces x 10 spans", traces.size()));

    bool same_length = true, same_spans = true;
    std::vector<std::size_t> sizes;
    for (int i = 0; i < 150; ++i) {
        Random r(100 + i);
        const CallNode tree = random_call_tree(r, 3, 2, 2);
        const PlanNode plan = instantiate(tree, r);
        Tracer tracer(i);
        execute(plan, 0, "", tracer);
        const PlanPath longest = longest_path_bruteforce(plan);
        double length = 0;
        for (const Segment& s : critical_path(tracer.spans)) length += s.length();
        same_length &= std::fabs(length - longest.length) < 1e-9 &&
                       std::fabs(root_of(tracer.spans).duration() - longest.length) < 1e-9;
        same_spans &= critical_path_nodes(tracer.spans) == std::set<int>(longest.nodes.begin(), longest.nodes.end());
        sizes.push_back(tracer.spans.size());
    }
    const auto [fewest, most] = std::minmax_element(sizes.begin(), sizes.end());
    checks.report("critical path length == brute-force longest path == root duration", same_length,
                  f("150 random call trees, {}-{} spans", *fewest, *most));
    checks.report("critical path spans == brute-force longest path spans", same_spans,
                  "uses span timestamps only, no knowledge of the call graph");

    const auto n = static_cast<double>(traces.size()), errors = static_cast<double>(count_errors(traces));
    const double slow = p99_duration(traces), p = 0.25;
    const std::vector<Trace> head = head_sample(traces, p);
    const auto kept = static_cast<double>(head.size()), kept_errors = static_cast<double>(count_errors(head));
    const auto within_4_sigma = [&](double got, double of) {
        return std::fabs(got - of * p) < 4 * std::sqrt(of * p * (1 - p));
    };
    checks.report("head sampling keeps ~p of traces and ~p of error traces",
                  within_4_sigma(kept, n) && within_4_sigma(kept_errors, errors),
                  f("p = {}: {:.1%} of traces, {}/{} errors", p, kept / n, count_errors(head), count_errors(traces)));
    const std::vector<Trace> tail = tail_sample(traces, 0.01, slow);
    const auto slower = [&](const std::vector<Trace>& ts) {
        return std::count_if(ts.begin(), ts.end(), [&](const Trace& t) { return root_of(t).duration() > slow; });
    };
    checks.report("tail sampling keeps 100% of error and slow traces",
                  count_errors(tail) == count_errors(traces) && slower(tail) == slower(traces),
                  f("{}/{} errors, {}/{} slower than p99 {:.0f} ms, at {:.1%} of the volume", count_errors(tail),
                    count_errors(traces), slower(tail), slower(traces), slow, static_cast<double>(tail.size()) / n));
    const Coins coins = independent_sample(traces, 0.5);
    const double complete = static_cast<double>(coins.complete) / n, any = static_cast<double>(coins.any_kept) / n;
    checks.report("negative control: per-service coin flips leave almost no complete trace",
                  complete < 0.005 && any > 0.99,
                  f("{:.2%} complete (0.5^10 = {:.2%}), {:.1%} partial", complete, std::pow(0.5, 10), any));
}

// ---------------------------------------------------------------- 6

void check_slo(Checks& checks) {
    checks.section("6. SLOs, error budgets and burn-rate alerts");
    struct Row {
        double fraction;
        int window;
        double burn;
    };
    bool ok = true;
    Strings cells;
    for (const Row& r : {Row{0.02, 60, 14.4}, Row{0.05, 360, 6}, Row{0.10, 3 * 1440, 1}}) {
        ok &= std::fabs(burn_rate_for(r.fraction, r.window) - r.burn) < 1e-9;
        cells.push_back(f("{:.0%}*720h/{}h = {:g}", r.fraction, r.window / 60, burn_rate_for(r.fraction, r.window)));
    }
    checks.report("SRE workbook table: 2% in 1h -> 14.4x, 5% in 6h -> 6x, 10% in 3d -> 1x", ok, join(cells, " | "));

    double worst = 0;
    for (const auto& [burn, window] : std::vector<std::pair<double, int>>{{14.4, 60}, {6, 360}, {1, 4320}, {100, 5}}) {
        const Incident incident{5000, window, burn * BUDGET};
        const Timeline tl = make_timeline({.background = 0, .incidents = {incident}, .noise = false});
        worst =
            std::max(worst, std::fabs(tl.budget_used(incident.start, incident.end()) - budget_consumed(burn, window)));
    }
    checks.report("budget consumed in the simulation == burn * window / period", worst < 1e-12,
                  f("4 burn/window pairs, worst difference {:.1e}", worst));

    const AlertRule rule = WORKBOOK_PAGE[0];
    ok = true;
    cells.clear();
    for (const double e : {1.0, 0.1, 0.03}) {
        const Incident incident{2000, 300, e};
        const Timeline tl = make_timeline({.minutes = 4000, .background = 0, .incidents = {incident}, .noise = false});
        const std::vector<Episode> pages = episodes(evaluate(tl, {rule}));
        const int measured = pages.empty() ? 0 : pages[0].start - incident.start + 1;  // minute m covers [m, m+1)
        const double expected = detection_time_formula(rule.burn, rule.long_min, e);
        ok &= std::ceil(expected - 1e-9) == measured;
        cells.push_back(f("{:.0%}: {} min (formula {:.2f}), budget {:.1%}", e, measured, expected,
                          tl.budget_used(incident.start, incident.start + measured)));
    }
    checks.report("1h/5m @14.4x detection time == ceil(14.4 * 0.1% * 60 min / e)", ok, join(cells, "; "));

    const Timeline healthy = make_timeline({.seed = 11});
    const auto pages = [&](const std::string& strategy) {
        return episodes(evaluate(healthy, STRATEGIES.at(strategy))).size();
    };
    const std::size_t workbook = pages("workbook: 1h/5m@14.4 + 6h/30m@6"), naive = pages("ratio > SLO over 5m");
    checks.report("healthy but noisy month (diurnal traffic, deploy blips): workbook rules never page", workbook == 0,
                  f("{:.0%} of budget used by background errors and blips", healthy.budget_used()));
    checks.report("negative control: 'error ratio > 0.1% over 5 min' pages on that same month", naive >= 30,
                  f("{} pages in 30 days, none of them actionable", naive));

    const Incident incident{3000, 90, 0.05};
    const Timeline tl = make_timeline({.minutes = 6000, .background = 0.0001, .incidents = {incident}, .noise = false});
    const auto keeps_paging = [&](const Rules& rules) {
        const std::vector<Episode> e = episodes(evaluate(tl, rules));
        return e.empty() ? -1 : e.back().end - incident.end();
    };
    const int multi = keeps_paging({rule}), single = keeps_paging({{"1h", 60, 0, 14.4}});
    checks.report("short window makes the alert reset fast after the incident ends",
                  0 <= multi && multi <= rule.short_min && single >= 30,
                  f("1h/5m stops {} min after the fix; 1h alone keeps paging {} min", multi, single));
}

// ---------------------------------------------------------------- 7

void check_events(Checks& checks) {
    checks.section("7. Wide events and dynamic sampling");
    const std::vector<Event> events = make_events(), dynamic = dynamic_sample(events, 200),
                             uniform = uniform_sample(events, 20);
    const std::size_t errors = failures(events).size(), kept_dynamic = failures(dynamic).size(),
                      kept_uniform = failures(uniform).size();
    checks.report("dynamic sampling keeps every error at ~the cost of uniform 1/20",
                  kept_dynamic == errors && ratio(dynamic.size(), uniform.size()) < 1.2,
                  f("dynamic {:,} events, {}/{} errors; uniform {:,} events, {}/{} errors", dynamic.size(),
                    kept_dynamic, errors, uniform.size(), kept_uniform, errors));
    const auto estimate = estimate_counts(dynamic, "endpoint");
    const double total_error = relative_error(total_weight(dynamic), static_cast<double>(events.size()));
    double worst = 0;
    for (const auto& [endpoint, n] : exact_counts(events, "endpoint"))
        if (n > 5000) worst = std::max(worst, relative_error(estimate.at(endpoint), n));
    checks.report("sum of sample_rate estimates counts (unbiased)", total_error < 0.03 && worst < 0.2,
                  f("total off {:.1%}; worst busy endpoint off {:.1%}", total_error, worst));
    const std::vector<Suspect> found = find_needle(dynamic), missed = find_needle(uniform);
    bool blind = true;
    for (std::size_t i = 0; i < std::min<std::size_t>(3, missed.size()); ++i)
        blind &= missed[i].value != NEEDLE_CUSTOMER;
    checks.report("only the dynamically sampled events find the needle customer",
                  found[0].value == NEEDLE_CUSTOMER && blind,
                  f("dynamic: {}={} lift {:.0f}x; uniform top: {}={}", found[0].field, found[0].value, found[0].lift,
                    missed[0].field, missed[0].value));
}

// ---------------------------------------------------------------- 8

void check_compressor(Checks& checks, const std::string& log_text) {
    Random rng(7);
    const std::string noise = rng.randbytes(50'000), block = noise.substr(0, 20'000);
    std::string every_byte;
    for (int i = 0; i < 256; ++i) every_byte += static_cast<char>(i);
    Strings texts = {"", "a", "abc", "aaaa", std::string(100'000, 'x'), repeat("level=info ", 9000), log_text};
    texts.insert(texts.end(), {every_byte, every_byte + every_byte, noise, block + block});
    texts.push_back(noise + noise);  // a repeat, but further back than the window reaches
    bool same = true;
    for (const std::string& t : texts) same &= decompress(compress(t)) == t;

    // Fibonacci counts give the deepest Huffman tree. The codes must still respect the length limit and
    // use up all bit patterns: a code of b bits takes a share 2^-b of them.
    std::vector<i64> fibonacci = {1, 1};
    while (fibonacci.size() < 40) fibonacci.push_back(fibonacci.end()[-1] + fibonacci.end()[-2]);
    const std::vector<int> bits = code_lengths(fibonacci);
    double patterns = 0;
    for (const int b : bits) patterns += std::pow(2, -b);
    same &= *std::max_element(bits.begin(), bits.end()) <= MAX_BITS && patterns == 1;

    const double logs = ratio(log_text.size(), compress(log_text).size()),
                 random = ratio(noise.size(), compress(noise).size());
    checks.report(
        "chunk compressor: decompress(compress(x)) == x; logs shrink, random bytes do not",
        same && logs > 4 && random < 1.01,
        f("{} texts, among them empty, one long run, random bytes; logs {:.1f}x smaller, random bytes {:.2f}x",
          texts.size(), logs, random));
}

void check_logs(Checks& checks) {
    checks.section("8. Logging pipeline: scrubbing at the agent, full-text vs label-only indexes");
    const Logs logs = make_logs(8000, 3);
    const Strings lines = logs.lines();
    const ScrubQuality good = scrub_quality(logs, scrub), bad = scrub_quality(logs, naive_scrub);
    checks.report(
        "scrub() removes every planted secret and keeps every Luhn-invalid order id",
        good.leaked == 0 && good.decoys_kept == good.decoys,
        f("leaked {}/{:,}, order ids kept {:,}/{:,}", good.leaked, good.planted, good.decoys_kept, good.decoys));
    checks.report("negative control: the naive regex leaks PII AND redacts order ids",
                  bad.leaked > 0 && bad.decoys_kept == 0,
                  f("leaked {:,}/{:,} (IPs, spaced cards, tokens); order ids kept {}/{:,}", bad.leaked, bad.planted,
                    bad.decoys_kept, bad.decoys));

    const FullTextIndex full(lines);
    const LabelIndex label(logs.records, 16 * 1024);
    Random rng(4);
    Strings needles;
    for (int i = 0; i < 30; ++i) needles.push_back(split(split(rng.choice(lines), "req=")[1])[0]);
    needles.insert(needles.end(), {"upstream timeout", "status=500", "route=/api/v1/pay", "svc=auth level=warn"});
    bool same_full = true, same_label = true;
    for (const std::string& needle : needles) {
        const LineIds truth = grep(lines, needle);
        same_full &= full.search(needle).ids == truth;
        for (const Labels& selector : {Labels{}, Labels{{"svc", "auth"}}, Labels{{"level", "error"}}}) {
            LineIds want;
            for (const int id : truth) {
                const Labels& has = logs.records[static_cast<std::size_t>(id)].labels;
                if (std::all_of(selector.begin(), selector.end(),
                                [&](const auto& l) { return has.at(l.first) == l.second; }))
                    want.push_back(id);
            }
            same_label &= label.query(selector, needle).ids == want;
        }
    }
    checks.report("full-text search and label-select + grep both equal brute-force grep", same_full && same_label,
                  f("{} needles x 3 label selectors", needles.size()));

    const auto raw = static_cast<double>(raw_bytes(lines)), label_size = static_cast<double>(label.index_bytes()),
               full_size = static_cast<double>(full.index_bytes());
    const auto scan = static_cast<double>(label.query({}, needles[0]).scanned);
    checks.report(
        "label-only: tiny index, but an unlabelled needle scans every byte",
        label_size < 0.01 * full_size && scan >= raw - static_cast<double>(lines.size()) && full_size > 0.2 * raw,
        f("label index {:.1f} KB vs inverted index {:.2f} MB ({:.0%} of raw); needle: {} B of postings vs {:.2f} MB "
          "scanned",
          label_size / 1e3, full_size / 1e6, full_size / raw, full.search(needles[0]).bytes_read, scan / 1e6));
    check_compressor(checks, join(Strings(lines.begin(), lines.begin() + 1000), "\n"));
}

// ---------------------------------------------------------------- 9

void check_assignment(Checks& checks) {
    double worst = 0;
    for (int i = 1; i < 400; ++i) {
        const double x = i * 0.1, e = std::exp(-x / 2);
        worst = std::max({worst, std::fabs(chi2_sf(x, 1) - std::erfc(std::sqrt(x / 2))), std::fabs(chi2_sf(x, 2) - e),
                          std::fabs(chi2_sf(x, 4) - e * (1 + x / 2))});
    }
    checks.report("chi2_sf (incomplete gamma) == closed forms for df 1, 2, 4", worst < 1e-12,
                  f("max abs error {:.1e} over x in (0, 40)", worst));

    Values pvals;
    bool sticky = true;
    for (int s = 0; s < 120; ++s) {
        const std::string salt = f("exp{}", s);
        std::vector<i64> counts = {0, 0};
        for (int u = 0; u < 1500; ++u) ++counts[static_cast<std::size_t>(assign(f("u{}", u), salt))];
        pvals.push_back(srm_test(counts, {0.5, 0.5}).p);
        sticky &= assign("u7", salt) == assign("u7", salt);
    }
    // Kolmogorov-Smirnov distance: the largest gap between the p-values' distribution and the uniform one.
    std::sort(pvals.begin(), pvals.end());
    const auto n = static_cast<double>(pvals.size());
    double ks = 0;
    for (std::size_t i = 0; i < pvals.size(); ++i) {
        const auto below = static_cast<double>(i);
        ks = std::max({ks, std::fabs((below + 1) / n - pvals[i]), std::fabs(below / n - pvals[i])});
    }
    checks.report("hash assignment: sticky, and SRM p-values under a correct split are uniform",
                  sticky && ks < 1.63 / std::sqrt(n),
                  f("120 experiments x 1,500 users: KS distance {:.3f} (1% critical {:.3f}); {} below 0.05", ks,
                    1.63 / std::sqrt(n), std::count_if(pvals.begin(), pvals.end(), [](double p) { return p < 0.05; })));

    std::vector<std::vector<i64>> fresh(2, std::vector<i64>(2)), reused = fresh;
    for (int u = 0; u < 20'000; ++u) {
        const std::string user = f("u{}", u);
        const auto arm = [&](const std::string& salt) { return static_cast<std::size_t>(assign(user, salt)); };
        ++fresh[arm("exp-A")][arm("exp-B")];
        ++reused[arm("exp-A")][arm("exp-A")];
    }
    const TestResult independent = independence_test(fresh), same_salt = independence_test(reused);
    checks.report("different salts give independent assignments; a reused salt does not (negative control)",
                  independent.p > 0.01 && same_salt.p < 1e-100,
                  f("2x2 chi-square p = {:.2f} with two salts; reused salt chi2 = {:,.0f}, every treatment user of A "
                    "is in treatment of B",
                    independent.p, same_salt.statistic));

    const SrmOutcome s = srm_scenario();
    checks.report("SRM gate catches a no-op treatment that silently loses 2% of its users",
                  s.srm.p < 1e-3 && s.naive.p < 0.05 && s.lift > 0,
                  f("{:,} vs {:,}: SRM p = {:.1e}; without the gate you would ship a 'win' of {:+.2%} (p = {:.0e})",
                    s.control, s.treatment, s.srm.p, s.lift, s.naive.p));
}

void check_peeking(Checks& checks) {
    const auto peek = [](int looks) { return crossing_probability(Values(static_cast<std::size_t>(looks), Z_95)); };
    const double one = peek(1), two = peek(2), two_reference = two_look_reference(Z_95);
    checks.report("grid recursion == closed form (1 look) and direct integral (2 looks)",
                  std::fabs(one - 2 * (1 - normal_cdf(Z_95))) < 3e-4 && std::fabs(two - two_reference) < 5e-4,
                  f("1 look {:.4f} vs 0.0500; 2 looks {:.4f} vs {:.4f}", one, two, two_reference));

    const std::vector<int> first = peeking_simulation();
    const auto tests = static_cast<double>(first.size());
    bool within = true;
    Strings rows;
    for (const int k : {5, 10, 20}) {
        const double exact = peek(k), simulated = false_positive_rate(first, k);
        within &= std::fabs(simulated - exact) < 3 * std::sqrt(exact * (1 - exact) / tests);
        rows.push_back(f("{} looks {:.3f} vs {:.3f}", k, simulated, exact));
    }
    checks.report("peeking: simulated A/A false positives == recursion (within 3 sigma)", within, join(rows, "; "));
    checks.report("negative control: checking daily at 1.96 for 20 days is not a 5% test",
                  false_positive_rate(first, 20) > 4 * 0.05,
                  f("{:.1%} of A/A tests declared a winner", false_positive_rate(first, 20)));

    struct Published {
        Boundary kind;
        int looks;
        double constant;
    };
    bool ok = true;
    rows.clear();
    for (const Published& p : {Published{Boundary::Pocock, 2, 2.178}, Published{Boundary::Pocock, 5, 2.413},
                               Published{Boundary::OBrienFleming, 5, 2.040}}) {
        const double c = group_sequential_constant(p.kind, p.looks);
        ok &= std::fabs(c - p.constant) < 0.005;
        rows.push_back(f("{} K={} {:.3f} ({})", name_of(p.kind), p.looks, c, p.constant));
    }
    const Values pocock = boundaries(Boundary::Pocock, 5, group_sequential_constant(Boundary::Pocock, 5));
    const double simulated = false_positive_rate(peeking_simulation({.looks = 5, .bounds = pocock, .seed = 1}), 5);
    checks.report("Pocock / O'Brien-Fleming constants == published tables; simulated alpha ~5%",
                  ok && std::fabs(simulated - 0.05) < 3 * std::sqrt(0.05 * 0.95 / 4000),
                  f("{}; Pocock K=5 simulated {:.3f}", join(rows, ", "), simulated));
}

void check_cuped(Checks& checks) {
    bool ok = true;
    int covered = 0;
    Strings rows;
    Values estimates;
    for (const i64 tenths : {0, 5, 7, 9}) {
        const double rho = static_cast<double>(tenths) / 10, theory = 1 - rho * rho;
        const auto runs = cuped_experiments({.rho = rho, .reps = 2000, .seed = 100 + tenths});
        ok &= std::fabs(variance_ratio(runs) - theory) < 0.02 + 0.12 * theory;
        rows.push_back(f("rho {}: {:.2f} vs {:.2f}", rho, variance_ratio(runs), theory));
        for (const CupedResult& r : runs) {
            covered += std::fabs(r.cuped.delta - 0.3) < 1.96 * r.cuped.se;
            estimates.push_back(r.cuped.delta);
        }
    }
    checks.report("CUPED: var(adjusted) / var(plain) == 1 - rho^2", ok, join(rows, "; "));
    const auto n_estimates = static_cast<double>(estimates.size());
    const double mean = average(estimates), se = std::sqrt(variance(estimates, 1) / n_estimates),
                 coverage = covered / n_estimates;
    checks.report("CUPED stays unbiased and its 95% intervals cover the true effect",
                  std::fabs(mean - 0.3) < 3 * se && 0.93 <= coverage && coverage <= 0.97,
                  f("mean of {:,} estimates {:.4f} +- {:.4f} (truth 0.300, {:+.1f} sigma), coverage {:.1%}",
                    estimates.size(), mean, se, (mean - 0.3) / se, coverage));
    const double erased =
        average(cuped_deltas(cuped_experiments({.rho = 0.7, .covariate = Covariate::DuringExperiment})));
    checks.report("negative control: an in-experiment covariate erases the effect it mediates", erased < 0.1,
                  f("true effect 0.300, CUPED on in-experiment sessions estimates {:.3f}", erased));

    const int n = required_sample_size(3, 0.6), n_cuped = static_cast<int>(std::ceil(n * (1 - 0.7 * 0.7)));
    const double plain = power_simulation(n, 0.7, 0.6, false),
                 cuped = power_simulation(n_cuped, 0.7, 0.6, true, 300, 1);
    checks.report(
        "sample-size formula gives 80% power; CUPED needs (1 - rho^2) of the users",
        std::fabs(plain - 0.8) < 0.07 && std::fabs(cuped - 0.8) < 0.07,
        f("n = {}/arm (16 s^2/d^2 = 400): power {:.2f}; CUPED at rho 0.7, n = {}: {:.2f}", n, plain, n_cuped, cuped));
}

void check_ratio_metrics(Checks& checks) {
    const auto runs = ratio_aa_experiments(400);
    const RatioSummary s = summarize(runs);
    const auto n = static_cast<double>(runs.size());
    const double sigma = std::sqrt(0.05 * 0.95 / n);
    checks.report(
        "delta method: variance of a per-page-view ratio == its spread over 800 simulated arms; A/A false positives "
        "~5%",
        std::fabs(s.delta_variance / s.spread - 1) < 3 * std::sqrt(2 / (2 * n)) &&
            std::fabs(s.delta_false_positives - 0.05) < 3 * sigma,
        f("delta / empirical variance {:.3f}; A/A false positives {:.1%} over {} tests", s.delta_variance / s.spread,
          s.delta_false_positives, runs.size()));
    checks.report("negative control: treating page views as independent trials inflates A/A false positives",
                  s.naive_false_positives > 0.05 + 6 * sigma,
                  f("binomial SE is {:.2f}x the delta-method SE: {:.1%} false positives",
                    std::sqrt(s.naive_variance / s.delta_variance), s.naive_false_positives));
}

void check_many_metrics(Checks& checks) {
    Random rng(91);
    bool same = true;
    for (int trial = 0; trial < 2000; ++trial) {
        const i64 m = rng.randrange(1, 30);
        Values p;
        for (i64 i = 0; i < m; ++i) {
            const double u = rng.random();
            p.push_back(std::pow(u, rng.choice(std::vector<int>{1, 3})));  // cubing makes some of them small
        }
        const double q = rng.choice(Values{0.01, 0.05, 0.1});
        const Values adjusted = bh_adjusted(p);
        std::vector<std::size_t> reference;
        for (std::size_t i = 0; i < p.size(); ++i)
            if (adjusted[i] <= q) reference.push_back(i);
        same &= benjamini_hochberg(p, q) == reference;
    }
    const auto rules = multiple_metrics_simulation();
    const ErrorRates &none = rules.at("none"), &bonferroni = rules.at("bonf"), &bh = rules.at("bh");
    checks.report(
        "Benjamini-Hochberg == adjusted-p reference (2,000 random sets); FDR <= q, power above Bonferroni",
        same && bh.fdr <= 0.05 + 3 * std::sqrt(0.05 / 2000) && bh.power > bonferroni.power + 0.05,
        f("20 metrics, 4 real: FDR {:.1%}, power {:.0%} vs Bonferroni {:.0%}", bh.fdr, bh.power, bonferroni.power));
    checks.report(
        "negative control: 20 uncorrected metrics at 5% 'find' a false win in most experiments", none.fwer > 0.4,
        f("P(any false win) {:.0%} (1 - 0.95^16 = {:.0%}), FDR {:.1%}", none.fwer, 1 - std::pow(0.95, 16), none.fdr));
}

}  // namespace

int main() {
    Checks checks("Observability");
    check_histograms(checks);
    check_sketches(checks);
    check_gorilla(checks);
    check_metrics(checks);
    check_tracing(checks);
    check_slo(checks);
    check_events(checks);
    check_logs(checks);
    checks.section("9. Experimentation statistics: assignment, SRM, peeking, CUPED");
    check_assignment(checks);
    check_peeking(checks);
    check_cuped(checks);
    check_ratio_metrics(checks);
    check_many_metrics(checks);
    return checks.finish();
}
