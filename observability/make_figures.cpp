/// Draw every figure in observability/README.md from the module's own code (real simulation
/// results, deterministic seeds). Writes observability/images/*.svg in about 2 s.
///
///     ./run observability/make_figures
#include <cmath>
#include <limits>

#include "common/plot.hpp"
#include "observability/experiments.hpp"
#include "observability/gorilla.hpp"
#include "observability/metrics.hpp"
#include "observability/sketches.hpp"
#include "observability/slo.hpp"
#include "observability/tracing.hpp"

using namespace observability;
using namespace lab::plot;

const std::string BLUE = "C0", ORANGE = "C1", GREEN = "C2", RED = "C3", PURPLE = "C4", GRAY = "C7", BLACK = "#1a1a1a";

void save(Figure& fig, const std::string& name) { fig.save("observability/images/" + name + ".svg"); }

/// 0, 1, ..., n-1
Vec positions(std::size_t n) {
    Vec v;
    for (std::size_t i = 0; i < n; ++i) v.push_back(static_cast<double>(i));
    return v;
}
Vec scaled(Vec v, double factor) {
    for (double& x : v) x *= factor;
    return v;
}
/// Tick labels: 0.25 -> "25%". Adding 0.0 turns a tick at -0.0 into plain 0.
std::string percent(double v) { return f("{:g}%", round_to(v * 100, 6) + 0.0); }
/// Two significant digits are enough on a bar: 41, 5.5, 2.1.
std::string short_number(double v) { return v < 10 ? f("{:.1f}", v) : f("{:,.0f}", v); }

// ---------------------------------------------------------------- 1. averaging percentiles

void fig_averaged_percentiles() {
    const auto hosts = fleet_latencies();
    Vec p99s;
    std::vector<std::string> names, fills;
    for (std::size_t h = 0; h < hosts.size(); ++h) {
        p99s.push_back(exact_quantile(hosts[h], 0.99) * 1e3);
        names.push_back(f("h{}\n{:,}", h, hosts[h].size()));
        fills.push_back(h == 0 ? RED : BLUE);
    }
    const double mean = average_of_quantiles(hosts, 0.99) * 1e3, truth = exact_quantile(pooled(hosts), 0.99) * 1e3;
    Figure fig(12.5, 4.8);
    const auto axes = fig.subplots(1, 2);
    Axes &left = *axes[0], &right = *axes[1];
    left.bar(names, p99s, 0.8, colors(fills));
    left.axhline(mean, color(ORANGE), ls("--"), lw(2.2), label(f("mean of host p99s = {:.0f} ms", mean)));
    left.axhline(truth, color(BLACK), lw(2.2), label(f("true fleet p99 = {:.0f} ms", truth)));
    left.set_xlabel("host (and requests served); h0 is degraded")
        .set_ylabel("p99 latency (ms)")
        .legend(loc("upper right"));
    left.set_title("Per-host p99s: their mean is not the fleet's p99");

    const Vec shares = {0.02, 0.05, 0.1, 0.2, 0.3, 0.5, 0.75, 1.0, 1.5, 2.0};
    Vec means, truths;
    for (const double share : shares) {
        const auto fleet = fleet_latencies({.bad_share = share});
        means.push_back(average_of_quantiles(fleet, 0.99) * 1e3);
        truths.push_back(exact_quantile(pooled(fleet), 0.99) * 1e3);
    }
    right.plot(shares, truths, "o-", color(BLACK), lw(2), label("true p99 of all requests"));
    right.plot(shares, means, "s--", color(ORANGE), lw(2), label("mean of the 10 host p99s"));
    right.set_xscale("log")
        .set_xticks({0.02, 0.05, 0.1, 0.2, 0.5, 1, 2}, {"0.02", "0.05", "0.1", "0.2", "0.5", "1", "2"})
        .grid();
    right.set_xlabel("traffic of the degraded host relative to a healthy one (log scale)")
        .set_ylabel("p99 latency (ms)")
        .legend(loc("upper left"));
    right.set_title("The error depends on the traffic mix: too high, then too low");
    save(fig, "averaged_percentiles");
}

// ---------------------------------------------------------------- 2. error against memory

void fig_sketch_error_vs_memory() {
    const Vec quantiles = {0.5, 0.9, 0.99, 0.999};
    Random rng(21);
    const Vec lognormal = latency_sample(rng, 30'000), pareto = latency_sample(rng, 30'000, Latency::Pareto);
    Figure fig(13, 5.2);
    const auto axes = fig.subplots(1, 2);
    for (int panel = 0; panel < 2; ++panel) {
        const Vec& xs = panel == 0 ? lognormal : pareto;
        Axes& ax = *axes[static_cast<std::size_t>(panel)];
        const auto worst = [&](const auto& sketch, double unit = 1) {
            double w = 0;
            for (const double q : quantiles)
                w = std::max(w, relative_error(sketch.quantile(q) / unit, exact_quantile(xs, q)));
            return w;
        };
        const auto fixed = [&](std::vector<double> bounds) {
            FixedBucketHistogram h(std::move(bounds));
            for (const double x : xs) h.add(x);
            return h;
        };
        Vec n_fixed, exponential, linear, n_hdr, hdr, n_dd, dd;
        for (const int n : {8, 12, 16, 24, 32, 48, 64, 96, 128, 256}) {
            n_fixed.push_back(n + 1);
            exponential.push_back(worst(fixed(exponential_bounds(0.001, std::pow(10 / 0.001, 1.0 / (n - 1)), n))));
            linear.push_back(worst(fixed(linear_bounds(2.0 / n, 2.0 / n, n))));
        }
        for (const int p : {2, 3, 4, 5, 6, 7, 8}) {
            HDRHistogram h(p);
            for (const double x : xs) h.add(static_cast<i64>(x * 1e6));
            n_hdr.push_back(static_cast<double>(h.counts.size()));
            hdr.push_back(worst(h, 1e6));
        }
        for (const double alpha : {0.2, 0.1, 0.05, 0.02, 0.01, 0.005, 0.002}) {
            DDSketch s(alpha);
            for (const double x : xs) s.add(x);
            n_dd.push_back(static_cast<double>(s.num_buckets()));
            dd.push_back(worst(s));
        }
        ax.plot(n_fixed, linear, "x-", color(ORANGE), ms(7), mew(2), label("Prometheus, linear buckets (0 to 2 s)"));
        ax.plot(n_fixed, exponential, "o-", color(BLUE), label("Prometheus, exponential buckets"));
        ax.plot(n_hdr, hdr, "^-", color(GREEN), label("HDR histogram (buckets used)"));
        ax.plot(n_dd, dd, "s-", color(PURPLE), label("DDSketch (buckets used)"));
        ax.plot({12}, {worst(fixed(PROMETHEUS_DEFAULT_BUCKETS))}, "*", ms(17), color(RED),
                label("Prometheus, default buckets (12)"), zorder(5));
        ax.set_xscale("log").set_yscale("log").set_xlim(7, 2500).set_ylim(6e-4, 12).grid(true, "both", true);
        ax.yformat(percent);
        ax.set_xlabel("buckets (memory)").set_ylabel("worst relative error over p50, p90, p99, p99.9");
        ax.set_title(panel == 0 ? "Lognormal latencies (median 50 ms)" : "Pareto latencies (a very heavy tail)");
        if (panel == 1) ax.legend(loc("upper right"));
    }
    save(fig, "sketch_error_vs_memory");
}

// ---------------------------------------------------------------- 3. Gorilla

void fig_gorilla_bits() {
    std::vector<std::string> names;
    Vec times, values, same, reuse, fresh;
    for (const auto& [name, points] : realistic_series()) {
        const auto [bits, st] = bits_per_point(points);
        const auto n = static_cast<double>(points.size());
        names.push_back(replace_all(name, " (", "\n("));
        values.push_back(static_cast<double>(st.value_bits) / n);
        times.push_back(bits - values.back());  // timestamps, and the header shared by all points
        same.push_back(static_cast<double>(st.value_same) / (n - 1));
        reuse.push_back(static_cast<double>(st.value_reuse_window) / (n - 1));
        fresh.push_back(static_cast<double>(st.value_new_window) / (n - 1));
    }
    const Vec x = positions(names.size());
    Figure fig(14, 5.2);
    const auto axes = fig.subplots(1, 2, {.width_ratios = {3, 2}});
    Axes &left = *axes[0], &right = *axes[1];
    left.bar(x, times, 0.8, color(GRAY), label("timestamp (+ block header)"));
    left.bar(x, values, 0.8, base(times), color(BLUE), label("value"));
    const double paper = 1.37 * 8;
    for (std::size_t i = 0; i < x.size(); ++i) {
        const double total_bits = times[i] + values[i];  // written above the dashed line when the bar ends below it
        left.text(x[i], std::max(total_bits, paper) + 2.5,
                  f("{:.1f} bits\n{}x smaller", total_bits, short_number(128 / total_bits)), ha("center"), va("bottom"),
                  fontsize(10));
    }
    left.axhline(128, color(BLACK), ls(":"), lw(1.8), label("raw: 64-bit time + 64-bit float = 128 bits"));
    left.axhline(paper, color(GREEN), ls("--"), lw(1.8),
                 label("Gorilla paper, Facebook's production mix: 1.37 bytes = 11 bits"));
    left.set_xticks(x, names)
        .set_ylim(0, 140)
        .set_ylabel("bits per point")
        .legend(loc("upper left"), anchor(0.01, 0.9));
    left.set_title("Gorilla encoding, 720 points at a 60 s scrape (3% jitter)");

    right.barh(x, same, 0.75, color(GREEN), label("'0': same value (1 bit)"));
    right.barh(x, reuse, 0.75, base(same), color(BLUE), label("'10': reuse the previous window"));
    Vec before = same;
    for (std::size_t i = 0; i < before.size(); ++i) before[i] += reuse[i];
    right.barh(x, fresh, 0.75, base(before), color(ORANGE), label("'11': new window (+13 bits header)"));
    right.set_yticks(x, names).set_ylim(static_cast<double>(names.size()) - 0.5, -1.9).set_xlim(0, 1).xformat(percent);
    right.set_xlabel("share of points").set_title("Which XOR code each value took").legend(loc("upper center"));
    save(fig, "gorilla_bits");
}

// ---------------------------------------------------------------- 4. cardinality

void fig_cardinality() {
    std::vector<std::string> names, fills;
    Vec series;
    Figure fig(12, 5);
    Axes& ax = fig.axes();
    for (const Rung& r : cardinality_ladder()) {
        const auto x = static_cast<double>(series.size());
        names.push_back(replace_all(r.added, " (", "\n("));
        series.push_back(static_cast<double>(r.series));
        fills.push_back(x < 7 ? BLUE : RED);
        ax.text(x, series.back() * 1.6,
                f("{:,}\n{}", r.series, r.gib < 1 ? short_number(r.gib * 1024) + " MiB" : short_number(r.gib) + " GiB"),
                ha("center"), va("bottom"), fontsize(10));
    }
    ax.bar(positions(series.size()), series, 0.8, colors(fills), base(1));
    ax.set_yscale("log").set_ylim(1, 1e13).set_xticks(positions(series.size()), names).grid(true, "y");
    ax.set_xlabel("label added (number of values it has)").set_ylabel("time series (log scale)");
    ax.set_title(
        "One latency histogram, 14 series per label set: every label multiplies (memory: 4 KiB per series assumed)");
    save(fig, "cardinality");
}

// ---------------------------------------------------------------- 5. critical path

void fig_critical_path() {
    Random rng(4);
    const PlanNode plan = instantiate(checkout_service(), rng);
    Tracer tracer(11);
    execute(plan, 0, "", tracer);
    Trace spans = tracer.spans;
    std::stable_sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) {
        return std::pair(a.start, -a.end) < std::pair(b.start, -b.end);
    });
    const std::vector<Segment> segments = critical_path(spans);
    const std::set<int> on_path = critical_path_nodes(spans);

    Figure fig(14, 5.2);
    const auto axes = fig.subplots(1, 2, {.width_ratios = {3, 2}});
    Axes &left = *axes[0], &right = *axes[1];
    std::vector<std::string> names;
    for (std::size_t i = 0; i < spans.size(); ++i) {
        const auto row = static_cast<double>(i);
        left.barh(Vec{row}, Vec{spans[i].duration()}, 0.8, base(spans[i].start), color("#c6dbef"), ec(BLUE), lw(1));
        for (const Segment& s : segments)
            if (s.span == &spans[i]) left.barh(Vec{row}, Vec{s.length()}, 0.45, base(s.from), color(RED));
        names.push_back((on_path.count(spans[i].node) ? "* " : "") + spans[i].label());
    }
    left.set_yticks(positions(names.size()), names)
        .set_xlim(0, 65)
        .invert_y()
        .set_xlabel("time since the request arrived (ms)");
    left.set_title(f("One checkout trace ({:.1f} ms): the critical path in red", root_of(spans).duration()));

    Dict<std::string, double> on_path_ms;
    double all_ms = 0;
    const std::vector<Trace> traces = simulate_traces(4000, 2).traces;
    for (const Trace& t : traces) {
        all_ms += root_of(t).duration();
        for (const Segment& s : critical_path(t)) on_path_ms[s.span->service] += s.length();
    }
    std::vector<std::string> services, shown;
    Vec shares;
    for (const auto& [service, ms] : most_common(on_path_ms)) {
        services.push_back(service);
        shares.push_back(ms / all_ms);
        shown.push_back(f("{} {:.0%}", service, shares.back()));
        right.text(shares.back() + 0.01, static_cast<double>(shares.size() - 1), f("{:.0%}", shares.back()),
                   va("center"), fontsize(10));
    }
    print("    critical-path share: {}", join(shown, ", "));
    right.barh(services, shares, 0.75, color(RED)).invert_y().set_xlim(0, shares[0] * 1.2).xformat(percent);
    right.set_xlabel("share of the end-to-end latency spent on the critical path")
        .set_title("4,000 traces: where the time goes");
    save(fig, "critical_path");
}

// ---------------------------------------------------------------- 6. sampling

void fig_sampling() {
    const std::vector<Trace> traces = simulate_traces(20'000, 1).traces;
    const auto n = static_cast<double>(traces.size()), errors = static_cast<double>(count_errors(traces));
    const double slow = p99_duration(traces);
    Vec head_volume, head_errors, tail_volume, tail_errors;
    Figure fig(13, 5);
    const auto axes = fig.subplots(1, 2);
    Axes &left = *axes[0], &right = *axes[1];
    for (const double p : {0.001, 0.003, 0.01, 0.03, 0.1, 0.3, 1.0}) {
        const std::vector<Trace> head = head_sample(traces, p), tail = tail_sample(traces, p, slow);
        head_volume.push_back(static_cast<double>(head.size()) / n);
        head_errors.push_back(static_cast<double>(count_errors(head)) / errors);
        tail_volume.push_back(static_cast<double>(tail.size()) / n);
        tail_errors.push_back(static_cast<double>(count_errors(tail)) / errors);
        left.text(head_volume.back() * (p < 1 ? 1.12 : 0.85), head_errors.back() - 0.035, f("p = {:g}", p),
                  ha(p < 1 ? "left" : "right"), va("top"), fontsize(9.5));
    }
    const Vec stored = geomspace(0.0005, 1, 100).vec();
    left.plot(stored, stored, color(BLUE), lw(2), label("blind choice: errors kept = traces stored"));
    left.plot(head_volume, head_errors, "o", color(BLUE), ms(8), label("head sampling (decided at the root)"));
    left.plot(tail_volume, tail_errors, "s-", color(RED), lw(2),
              label("tail sampling (errors + slower than p99, then p)"));
    left.set_xscale("log").set_ylim(-0.12, 1.1).grid().legend(loc("center left"));
    left.xformat(percent).yformat(percent);
    left.set_xlabel("traces stored, share of all traces (log scale)").set_ylabel("error traces kept");
    left.set_title(f("{:,} traces, {:.0f} errors ({:.1%}): what you keep", traces.size(), errors, errors / n));

    Vec p = linspace(0.05, 1, 96).vec();
    right.plot(p, p, "--", color(BLACK), lw(2), label("propagated decision (traceparent flag): $p$"));
    const std::vector<std::pair<int, std::string>> lines = {{3, BLUE}, {10, ORANGE}, {30, GREEN}};
    for (const auto& [spans, line] : lines) {
        Vec complete;
        for (const double x : p) complete.push_back(std::pow(x, spans));
        right.plot(p, complete, color(line), lw(2), label(f("a coin per service, {} spans: $p^{{{}}}$", spans, spans)));
    }
    const Vec measured_at = {0.6, 0.7, 0.8, 0.9, 0.95};
    Vec measured;
    for (const double x : measured_at)
        measured.push_back(static_cast<double>(independent_sample(traces, x, 3).complete) / n);
    right.plot(measured_at, measured, "o", color(ORANGE), mfc("white"), mew(2), ms(8),
               label("measured: checkout traces (10 spans)"));
    right.set_xlabel("per-service sampling probability p")
        .set_ylabel("requests with a COMPLETE trace")
        .xformat(percent)
        .yformat(percent)
        .grid()
        .legend(loc("upper left"));
    right.set_title("Why the sampling decision must travel with the context");
    save(fig, "sampling");
}

// ---------------------------------------------------------------- 7. burn-rate detection

void fig_burn_rate_detection() {
    const Rules rules = {WORKBOOK_PAGE[0], WORKBOOK_PAGE[1], WORKBOOK_TICKET[0], {"5m @1x (naive)", 5, 0, 1}};
    const std::vector<std::string> line = {RED, ORANGE, BLUE, GRAY};
    Figure fig(13, 5.2);
    const auto axes = fig.subplots(1, 2);
    Axes &left = *axes[0], &right = *axes[1];
    for (std::size_t i = 0; i < rules.size(); ++i) {
        const AlertRule& r = rules[i];
        Vec errors, minutes, spent;
        for (const double e : geomspace(0.0011, 1, 200)) {
            const double t = detection_time_formula(r.burn, r.long_min, e);
            if (!std::isfinite(t)) continue;
            errors.push_back(e * 100);
            minutes.push_back(t);
            spent.push_back(budget_consumed(r.burn, r.long_min) * 100);
        }
        left.plot(errors, minutes, color(line[i]), lw(2),
                  label(f("{}: needs more than {:.2%} errors", r.name, r.threshold())));
        right.plot(errors, spent, color(line[i]), lw(2));
        right.text(95, spent[0] * 1.12, f("{}: {:.2g}%", r.name, spent[0]), ha("right"), va("bottom"), fontsize(10.5),
                   color(line[i]));
        if (i >= 2) continue;
        Vec simulated_errors, simulated_minutes;  // the two paging rules, on simulated traffic
        for (const double e : {1.0, 0.3, 0.1, 0.03, 0.02, 0.01}) {
            const Timeline tl = make_timeline({.minutes = r.long_min * 3,
                                               .background = 0,
                                               .incidents = {{r.long_min, r.long_min * 2, e}},
                                               .noise = false});
            const std::vector<Episode> pages = episodes(evaluate(tl, {r}));
            if (pages.empty()) continue;
            simulated_errors.push_back(e * 100);
            simulated_minutes.push_back(pages[0].start - r.long_min + 1);
        }
        left.plot(simulated_errors, simulated_minutes, "o", color(line[i]), mfc("white"), mew(1.8), ms(8), zorder(4));
    }
    left.set_xscale("log").set_yscale("log").grid().legend(loc("lower left"));
    left.set_xlabel("error ratio during the incident (%, log scale)")
        .set_ylabel("minutes until the alert fires (log scale)");
    left.set_title(
        "Detection time = burn rate × budget × window / error ratio\n(circles: simulated, 1-minute resolution)");
    right.set_xscale("log").set_yscale("log").set_ylim(0.005, 25).grid();
    right.set_xlabel("error ratio during the incident (%, log scale)")
        .set_ylabel("% of the 30-day budget spent when it fires");
    right.set_title("The budget spent at detection is a constant per rule\n(2%, 5%, 10%: the SRE workbook's table)");
    save(fig, "burn_rate_detection");
}

// ---------------------------------------------------------------- 8. two incidents, minute by minute

void fig_burn_rate_timeline() {
    const int start = 10 * MINUTES_PER_DAY + 480, from = start - 120, to = start + 660;
    const std::vector<Incident> incidents = {{start, 35, 0.04}, {start + 300, 300, 0.01}};
    const Timeline tl = make_timeline({.seed = 5, .incidents = incidents});
    const auto hour = [&](int m) { return (m - start) / 60.0; };
    Vec hours;
    for (int m = from; m < to; ++m) hours.push_back(hour(m));
    const auto error_percent = [&](int window) {
        Vec v;
        for (int m = from; m < to; ++m) v.push_back(tl.ratio(m, window) * 100);
        return v;
    };
    Figure fig(13, 7.4);
    const auto axes = fig.subplots(2, 1, {.height_ratios = {3, 1.2}});
    Axes &top = *axes[0], &bottom = *axes[1];
    top.plot(hours, error_percent(1), color("#cfcfcf"), lw(0.8), label("per minute"));
    top.plot(hours, error_percent(5), color("C6"), lw(1.2), label("5 min window"));
    top.plot(hours, error_percent(60), color(RED), lw(2.4), label("1 h window"));
    top.plot(hours, error_percent(30), color("C9"), lw(1.2), label("30 min window"));
    top.plot(hours, error_percent(360), color(BLUE), lw(2.4), label("6 h window"));
    top.axhline(14.4 * BUDGET * 100, color(RED), ls("--"), lw(1.4), label("14.4x = 1.44%"));
    top.axhline(6 * BUDGET * 100, color(BLUE), ls("--"), lw(1.4), label("6x = 0.6%"));
    top.set_xlim(-2, 11).set_ylim(0, 5).set_ylabel("error ratio (%)").grid().legend(ncol(3), loc("upper right"));
    top.set_title("A 35-minute outage at 4% errors, then a 5-hour slow burn at 1%");

    const std::vector<std::pair<std::string, Rules>> rows = {{"1h @14.4x alone", {{"1h", 60, 0, 14.4}}},
                                                             {"1h/5m @14.4x", {WORKBOOK_PAGE[0]}},
                                                             {"6h/30m @6x", {WORKBOOK_PAGE[1]}}};
    for (const Incident& inc : incidents)
        bottom.axvspan(hour(inc.start), hour(inc.end()), color("#ffe680"), alpha(0.7), zorder(0));
    std::vector<std::string> names;
    for (const auto& [name, rules] : rows) {
        const auto row = static_cast<double>(names.size());
        names.push_back(name);
        const std::vector<Episode> pages = episodes(evaluate(tl, rules));
        for (const Episode& e : pages)
            if (e.end > from && e.start < to)
                bottom.rect(hour(e.start), row - 0.33, (e.end - e.start) / 60.0, 0.66, color(RED), zorder(3));
        for (const Incident& inc : incidents) {
            const auto hit = std::find_if(pages.begin(), pages.end(), [&](const Episode& e) {
                return inc.start <= e.start && e.start < inc.end() + 60;
            });
            const std::string what = f("    {:16} incident at {:.0f} h: ", name, hour(inc.start));
            if (hit == pages.end()) print("{}no page (it spent {:.1%})", what, tl.budget_used(inc.start, inc.end()));
            else
                print("{}fires +{} min (budget spent {:.1%}), stops {:+d} min after the end", what,
                      hit->start - inc.start + 1, tl.budget_used(inc.start, hit->start + 1), hit->end - inc.end());
        }
    }
    bottom.set_xlim(-2, 11)
        .set_ylim(-0.6, 2.6)
        .set_yticks({0, 1, 2}, names)
        .set_xlabel("hours since the outage started (yellow = incident in progress)");
    bottom.set_title("When each rule pages (red)");
    save(fig, "burn_rate_timeline");
}

// ---------------------------------------------------------------- 9. alert strategies compared

void fig_alert_strategies() {
    std::vector<std::string> names;
    Vec pages, precision, recall, reset;
    for (const auto& [name, s] : compare_strategies()) {
        names.push_back(replace_all(name, "workbook: ", "workbook:\n"));
        pages.push_back(s.pages);
        precision.push_back(s.precision());
        recall.push_back(s.recall());
        reset.push_back(middle_value(s.reset_minutes));
    }
    struct Panel {
        std::string title;
        Vec values;
        std::string fill, format;
    };
    const std::vector<Panel> panels = {
        {"pages in 6 months", pages, GRAY, "{:.0f}"},
        {"precision\n(pages that were real)", precision, GREEN, "{:.0%}"},
        {"recall (share of incidents ≥ 2%\nof the budget that paged)", recall, BLUE, "{:.0%}"},
        {"median reset after\nthe fix (minutes)", reset, RED, "{:.0f}"}};
    Figure fig(14, 4.8);
    const auto axes = fig.subplots(1, 4);
    const Vec y = positions(names.size());
    for (std::size_t k = 0; k < panels.size(); ++k) {
        const Panel& p = panels[k];
        Axes& ax = *axes[k];
        const double largest = *std::max_element(p.values.begin(), p.values.end());
        ax.barh(y, p.values, 0.75, color(p.fill));
        for (std::size_t i = 0; i < y.size(); ++i)
            ax.text(p.values[i] + largest * 0.03, y[i], f(p.format, p.values[i]), va("center"), fontsize(10.5));
        ax.set_title(p.title, fontsize(11.5)).set_xlim(0, largest * 1.35).invert_y();
        if (k == 0) ax.set_yticks(y, names);
        else ax.set_yticks(y, std::vector<std::string>(names.size()));
        if (p.format == "{:.0%}") ax.set_xticks({0, 0.5, 1}, {"0%", "50%", "100%"});
    }
    fig.suptitle("Alert rules on the same 6 simulated months (12 random incidents each, diurnal traffic, deploy blips)",
                 fontsize(13));
    save(fig, "alert_strategies");
}

// ---------------------------------------------------------------- 10. peeking

void fig_peeking() {
    Figure fig(13.5, 5.6);
    const auto axes = fig.subplots(1, 2);
    Axes &left = *axes[0], &right = *axes[1];
    Vec looks, exact;
    for (int k = 1; k <= 20; ++k) {
        looks.push_back(k);
        exact.push_back(crossing_probability(Values(static_cast<std::size_t>(k), Z_95)) * 100);
    }
    const std::vector<int> first = peeking_simulation();
    const Vec simulated_at = {1, 2, 3, 5, 7, 10, 15, 20};
    Vec simulated;
    for (const double k : simulated_at) simulated.push_back(false_positive_rate(first, static_cast<int>(k)) * 100);
    left.plot(looks, exact, color(RED), lw(2.2), label("peeking at $|z| > 1.96$: exact (grid recursion)"));
    left.plot(simulated_at, simulated, "o", color(RED), mfc("white"), mew(1.8), ms(8),
              label("peeking: 4,000 simulated A/A tests"));
    Vec pocock_at, pocock;
    for (const int k : {2, 5, 10}) {
        const Values bounds = boundaries(Boundary::Pocock, k, group_sequential_constant(Boundary::Pocock, k));
        const std::vector<int> crossings = peeking_simulation({.looks = k, .bounds = bounds, .seed = 1});
        pocock_at.push_back(k);
        pocock.push_back(false_positive_rate(crossings, k) * 100);
        left.text(k + 0.35, pocock.back() + 0.5, f("c = {:.3f}", bounds[0]), va("bottom"), fontsize(10), color(GREEN));
    }
    left.plot(pocock_at, pocock, "s", color(GREEN), ms(8), label("Pocock boundary $|z| > c$ (simulated)"));
    left.axhline(5, color(BLACK), ls("--"), lw(1.3), label("the 5% you think you have"));
    left.set_xticks({1, 2, 5, 10, 15, 20}).set_ylim(0, 34).grid().legend(loc("upper left"));
    left.set_xlabel("number of looks (one z-test per day)").set_ylabel("false positive rate (%), no real effect");
    left.set_title("Peeking turns a 5% test into a 25% test");

    Random rng(11);
    const BinomialSampler conversions(1000, 0.05);
    int crossed = 0, back_inside = 0;
    for (int test = 0; test < 60; ++test) {
        int treatment = 0, control = 0;
        Vec path;
        for (int day = 1; day <= 20; ++day) {
            treatment += conversions(rng);
            control += conversions(rng);
            path.push_back(two_proportion_z(treatment, control, 1000 * day));
        }
        const bool significant = std::any_of(path.begin(), path.end(), [](double z) { return std::fabs(z) > Z_95; });
        crossed += significant;
        back_inside += significant && std::fabs(path.back()) < Z_95;
        if (significant) right.plot(looks, path, color(RED), lw(1.3), zorder(3));
        else right.plot(looks, path, color("#b5b5b5"), lw(0.6), zorder(2));
    }
    print("    peeking paths: {}/60 crossed 1.96 on some day, {} end inside", crossed, back_inside);
    const double pocock_20 = group_sequential_constant(Boundary::Pocock, 20);
    const Vec obrien = boundaries(Boundary::OBrienFleming, 20, group_sequential_constant(Boundary::OBrienFleming, 20));
    for (const double sign : {1.0, -1.0}) {
        right.axhline(sign * Z_95, color(BLACK), ls("--"), lw(1.5), zorder(4));
        right.axhline(sign * pocock_20, color(GREEN), lw(1.8), zorder(4));
        right.plot(looks, scaled(obrien, sign), color(BLUE), lw(1.8), zorder(4));
    }
    right.set_xticks({1, 5, 10, 15, 20}).set_ylim(-6.6, 5).set_yticks({-4, -2, 0, 2, 4}).grid();
    right.legend({line_handle("1.96 (threshold for a single look)", color(BLACK), ls("--"), lw(1.5)),
                  line_handle(f("Pocock, 20 looks: {:.2f}", pocock_20), color(GREEN), lw(1.8)),
                  line_handle("O'Brien-Fleming, 20 looks", color(BLUE), lw(1.8)),
                  line_handle("crossed 1.96 on some day", color(RED), lw(1.3))},
                 ncol(2), loc("lower right"));
    right.set_xlabel("day of the A/A test (1,000 users per arm per day)")
        .set_ylabel("z statistic (treatment − control)");
    right.set_title(f("60 A/A tests: {} (red) were \"significant\" on some day,\n{} of them end back inside 1.96",
                      crossed, back_inside));
    save(fig, "peeking");
}

// ---------------------------------------------------------------- 11. CUPED

void fig_cuped() {
    Vec rhos, ratios;
    for (int tenths = 0; tenths < 10; ++tenths) {
        rhos.push_back(tenths / 10.0);
        ratios.push_back(variance_ratio(cuped_experiments({.rho = rhos.back(), .seed = tenths})));
    }
    Figure fig(13.5, 5.4);
    const auto axes = fig.subplots(1, 2);
    Axes &left = *axes[0], &right = *axes[1];
    const Vec grid = linspace(0, 0.95, 100).vec();
    Vec theory;
    for (const double r : grid) theory.push_back(1 - r * r);
    left.axhline(0.5, color(GRAY), ls(":"), lw(1.4));
    left.plot(grid, theory, color(BLUE), lw(2.2), label("theory: $1 - \\rho^2$"));
    left.plot(rhos, ratios, "o", color(BLUE), mfc("white"), mew(1.8), ms(8),
              label("measured: 500 experiments, 100 users per arm"));
    left.annotate("Bing: about 50% (Deng et al., 2013)\n= half the users for the same power", {0.70, 0.495},
                  {0.36, 0.36}, ha("center"), fontsize(10.5), color("#444444"));
    left.set_ylim(0, 1.08).grid().legend(loc("lower left"));
    left.set_xlabel("correlation $\\rho$ between pre-period X and in-experiment Y")
        .set_ylabel("variance of the effect estimate,\nCUPED / plain (= users needed)");
    left.set_title("CUPED removes the part of Y that X already predicted");

    const auto good = cuped_experiments({.rho = 0.7, .seed = 7}),
               bad = cuped_experiments({.rho = 0.7, .covariate = Covariate::DuringExperiment});
    const Vec bins = linspace(-1.2, 1.6, 36).vec();
    right.hist(plain_deltas(good), bins, color("#bdbdbd"), label("plain difference in means"));
    right.hist(cuped_deltas(good), bins, color(BLUE), alpha(0.55),
               label("CUPED, pre-period covariate ($\\rho$ = 0.7)"));
    right.hist(cuped_deltas(bad), bins, outline_only(), lw(2.2), color(RED),
               label("CUPED on an IN-experiment covariate"));
    right.axvline(0.3, color(BLACK), ls("--"), lw(1.5), label("true effect 0.3"));
    right.set_ylim(0, 86).grid().legend(loc("upper left"));
    right.set_xlabel("estimated treatment effect (500 experiments, 100 users per arm)").set_ylabel("experiments");
    right.set_title("Same truth: CUPED narrows the estimate;\na covariate measured during the experiment erases it");
    save(fig, "cuped");
}

int main() {
    fig_averaged_percentiles();
    fig_sketch_error_vs_memory();
    fig_gorilla_bits();
    fig_cardinality();
    fig_critical_path();
    fig_sampling();
    fig_burn_rate_detection();
    fig_burn_rate_timeline();
    fig_alert_strategies();
    fig_peeking();
    fig_cuped();
}
