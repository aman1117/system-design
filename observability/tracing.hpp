#pragma once
/// @file
/// Distributed tracing from scratch: spans, W3C traceparent propagation, critical path, sampling.
///
/// One user request touches many services. Logs on each service tell you what happened *there*;
/// a trace stitches the pieces together: every unit of work is a **span** (service, operation,
/// start, end, error) carrying the same **trace id** and its **parent's span id**. The ids
/// travel between services in a header; the W3C standard header is
///
///     traceparent: 00-<32 hex trace id>-<16 hex parent span id>-<2 hex flags>   (01 = sampled)
///
///   format_traceparent / parse_traceparent   the header, with the validation rules of the spec
///   CallNode / instantiate()                 a call graph template -> one concrete request plan
///                                            (stages run in sequence, calls inside a stage run
///                                            in parallel)
///   execute()                                runs a plan in simulated time; each "service"
///                                            parses the incoming header, opens a span, calls
///                                            downstream with a new header, closes the span
///   critical_path(spans)                     from span timestamps ONLY: walk back from the end
///                                            of the root picking the last-finishing child
///   longest_path_bruteforce(plan)            enumerate every path through the plan: the reference
///   head_sample / tail_sample / independent_sample   which traces you keep, and what it costs
///
/// Key idea: the critical path is the chain of work that determined the end-to-end latency.
/// Speeding up anything off it changes nothing; the critical path is where you optimize.
///
///     ./run observability/tracing

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace observability {

using namespace lab;

// ---------------------------------------------------------------- the header

/// 128 random bits, as two halves.
struct TraceId {
    u64 hi = 0, lo = 0;
    std::string hex() const { return f("{:016x}{:016x}", hi, lo); }
    friend bool operator==(const TraceId&, const TraceId&) = default;
};

/// What travels between services.
struct SpanContext {
    TraceId trace_id;
    u64 span_id = 0;
    bool sampled = true;
    friend bool operator==(const SpanContext&, const SpanContext&) = default;
};

inline std::string format_traceparent(const SpanContext& ctx) {
    return f("00-{}-{:016x}-{}", ctx.trace_id.hex(), ctx.span_id, ctx.sampled ? "01" : "00");
}

/// The context, or nothing if the header is invalid (then start a new trace). Rules from the W3C
/// Trace Context spec: version, trace id, parent id and flags in lowercase hex; version ff is
/// invalid; an all-zero trace id or parent id is invalid.
inline std::optional<SpanContext> parse_traceparent(const std::string& header) {
    const std::vector<std::string> fields = split(strip(header), "-");
    const std::vector<std::size_t> widths = {2, 32, 16, 2};
    if (fields.size() != widths.size()) return std::nullopt;
    for (std::size_t i = 0; i < widths.size(); ++i)
        if (fields[i].size() != widths[i] || fields[i].find_first_not_of("0123456789abcdef") != std::string::npos)
            return std::nullopt;
    const auto number = [](const std::string& hex) { return static_cast<u64>(std::stoull(hex, nullptr, 16)); };
    const TraceId trace = {number(fields[1].substr(0, 16)), number(fields[1].substr(16))};
    const u64 span = number(fields[2]);
    if (fields[0] == "ff" || trace == TraceId{} || span == 0) return std::nullopt;
    return SpanContext{trace, span, (number(fields[3]) & 1) == 1};
}

struct Span {
    TraceId trace_id;
    u64 span_id = 0;
    std::optional<u64> parent_id;  ///< none for the root
    std::string service, name;
    double start = 0, end = 0;  ///< milliseconds
    bool error = false;
    int node = -1;  ///< which plan node produced it (for the brute-force comparison)

    double duration() const { return end - start; }
    std::string label() const { return service + "." + name; }
};
using Trace = std::vector<Span>;

// ---------------------------------------------------------------- the call graph and its execution

/// Template of a call: `before` ms of own work, then each stage (calls in parallel), then `after`.
struct CallNode {
    std::string service, op;
    double before = 0, after = 0.5;
    std::vector<std::vector<CallNode>> stages = {};
    double err_prob = 0;
    double sigma = 0.4;    ///< lognormal spread of the durations
    double slow_prob = 0;  ///< chance of a 10x slow call (GC pause, cold cache)
};

/// One concrete call: durations already drawn, so execution is deterministic.
struct PlanNode {
    int uid;
    std::string service, op;
    double before, after;
    double net;  ///< round-trip network time of the call into this node
    bool error;
    std::vector<std::vector<PlanNode>> stages;
};

/// Draw every duration and error of one request. `next_uid` numbers the calls from the root down.
inline PlanNode instantiate(const CallNode& t, Random& rng, int& next_uid) {
    const auto draw = [&](double mean) {
        const double x = mean * std::exp(rng.gauss(0, t.sigma) - t.sigma * t.sigma / 2);  // lognormal with this mean
        return rng.random() < t.slow_prob ? x * 10 : x;
    };
    PlanNode p{next_uid++, t.service, t.op, 0, 0, 0, false, {}};
    for (const auto& stage : t.stages) {
        p.stages.emplace_back();
        for (const CallNode& call : stage) p.stages.back().push_back(instantiate(call, rng, next_uid));
    }
    p.before = draw(t.before);
    p.after = draw(t.after);
    p.net = 0.4 * std::exp(rng.gauss(0, 0.3));
    p.error = rng.random() < t.err_prob;
    return p;
}
inline PlanNode instantiate(const CallNode& t, Random& rng) {
    int next_uid = 0;
    return instantiate(t, rng, next_uid);
}

/// Collects finished spans; its own generator makes trace and span ids deterministic.
class Tracer {
  public:
    struct Event {
        double t;
        std::string text;
    };
    explicit Tracer(i64 seed = 0, bool keep_log = false) : ids_(seed), keep_log_(keep_log) {}

    u64 new_span_id() { return std::max<u64>(ids_.getrandbits(64), 1); }
    TraceId new_trace_id() {
        const u64 lo = ids_.getrandbits(64), hi = ids_.getrandbits(64);
        return {hi, hi || lo ? lo : 1};
    }
    void note(double t, const std::string& text) {
        if (keep_log_) log.push_back({t, text});
    }

    Trace spans;
    std::vector<Event> log;  ///< for the visual

  private:
    Random ids_;
    bool keep_log_;
};

/// Consistent sampling decision from the trace id alone, so every service agrees. Uses the
/// rightmost 56 bits (the random part in W3C Trace Context Level 2) as an integer x and keeps the
/// trace if x < p * 2^56. The comparison is between integers: a double cannot hold every 56-bit x,
/// and rounding one up would lose a trace at p = 1.
inline bool id_sampled(const TraceId& id, double p) {
    const u64 x = id.lo & ((u64{1} << 56) - 1);
    return x < static_cast<u64>(std::ceil(p * static_cast<double>(u64{1} << 56)));
}

struct Response {
    double at;  ///< when the caller has it
    bool error;
};
struct ExecuteOptions {
    double sample_rate = 1;
    bool client_spans = true;
};
/// Serve one call sent at `start`. The only thing crossing the "network" between caller and callee is
/// the traceparent (empty: no header, so this call starts the trace).
///
/// The span is timed from the caller's side (send -> response received, an OpenTelemetry CLIENT
/// span), so it includes both network legs. client_spans = false times only the server's own work
/// (a SERVER span): then the return leg is invisible, and the critical path can pick the wrong
/// branch (an exercise in the README).
inline Response execute(const PlanNode& plan, double start, const std::string& header, Tracer& tracer,
                        const ExecuteOptions& o = {}) {
    std::optional<SpanContext> ctx = parse_traceparent(header);
    const double leg = ctx ? plan.net / 2 : 0;
    if (!ctx) {  // we are the root: start a trace
        const TraceId id = tracer.new_trace_id();
        ctx = SpanContext{id, 0, id_sampled(id, o.sample_rate)};  // the head decision, from the id
    }
    Span span{ctx->trace_id,
              tracer.new_span_id(),
              std::nullopt,
              plan.service,
              plan.op,
              o.client_spans ? start : start + leg,
              0,
              false,
              plan.uid};
    if (ctx->span_id) span.parent_id = ctx->span_id;
    tracer.note(start, "open  " + span.label() + " traceparent=" + (header.empty() ? "(none: new trace)" : header));

    double t = start + leg + plan.before;
    bool error = plan.error;
    const std::string out_header = format_traceparent({ctx->trace_id, span.span_id, ctx->sampled});
    for (const auto& stage : plan.stages) {
        double last = t;
        for (const PlanNode& call : stage) {
            const Response r = execute(call, t, out_header, tracer, o);
            last = std::max(last, r.at);
            error |= r.error;
        }
        t = last;
    }
    t += plan.after;
    span.end = o.client_spans ? t + leg : t;
    span.error = error;
    tracer.note(t + leg, f("close {} ({:.1f} ms){}", span.label(), span.duration(), error ? " ERROR" : ""));
    tracer.spans.push_back(span);
    return {t + leg, error};
}

inline const Span& root_of(const Trace& trace) {
    for (const Span& s : trace)
        if (!s.parent_id) return s;
    throw std::invalid_argument("a trace without a root span");
}

// ---------------------------------------------------------------- critical path

/// Time when `span` was the reason the request was not finished yet.
struct Segment {
    const Span* span;  ///< points into the trace that was analysed
    double from, to;
    double length() const { return to - from; }
};

/// Segments whose lengths add up to the root's duration, from the end of the request backwards.
/// Uses timestamps only: walk back from each span's end, descending into the child that ended last
/// before the cursor; the gaps are the span's own time. README section 9. Graded by
/// observability_check.cpp section 5: "critical path length == brute-force longest path == root
/// duration" and "critical path spans == ...".
inline std::vector<Segment> critical_path(const Trace& spans) {
    std::map<u64, std::vector<const Span*>> children;  // of each span, the last one to finish first
    for (const Span& s : spans)
        if (s.parent_id) children[*s.parent_id].push_back(&s);
    for (auto& [parent, kids] : children)
        std::stable_sort(kids.begin(), kids.end(), [](const Span* a, const Span* b) { return a->end > b->end; });

    std::vector<Segment> segments;
    const std::function<void(const Span&)> walk = [&](const Span& span) {
        double cursor = span.end;
        for (const Span* child : children[span.span_id]) {
            if (child->end > cursor) continue;  // overlaps a child already on the path: parallel
            segments.push_back({&span, child->end, cursor});
            walk(*child);
            cursor = child->start;
        }
        segments.push_back({&span, span.start, cursor});
    };
    walk(root_of(spans));
    std::erase_if(segments, [](const Segment& s) { return s.length() <= 1e-12; });
    return segments;
}

/// The plan nodes on the critical path.
inline std::set<int> critical_path_nodes(const Trace& spans) {
    std::set<int> nodes;
    for (const Segment& s : critical_path(spans)) nodes.insert(s.span->node);
    return nodes;
}

struct PlanPath {
    double length;
    std::vector<int> nodes;
};
/// Every way through the plan: in each stage, follow one of the parallel calls.
inline std::vector<PlanPath> all_paths(const PlanNode& node) {
    std::vector<PlanPath> paths = {{node.before + node.after, {node.uid}}};
    for (const auto& stage : node.stages) {
        std::vector<PlanPath> options, longer;
        for (const PlanNode& call : stage)
            for (PlanPath& p : all_paths(call)) options.push_back({call.net + p.length, std::move(p.nodes)});
        for (const PlanPath& p : paths)
            for (const PlanPath& o : options) {
                PlanPath joined = p;
                joined.length += o.length;
                joined.nodes.insert(joined.nodes.end(), o.nodes.begin(), o.nodes.end());
                longer.push_back(std::move(joined));
            }
        paths = std::move(longer);
    }
    return paths;
}
/// The longest of them, without looking at any timestamp: the reference for critical_path().
inline PlanPath longest_path_bruteforce(const PlanNode& plan) {
    const std::vector<PlanPath> paths = all_paths(plan);
    return *std::max_element(paths.begin(), paths.end(),
                             [](const PlanPath& a, const PlanPath& b) { return a.length < b.length; });
}

inline CallNode random_call_tree(Random& rng, int depth = 3, int max_stages = 2, int max_fanout = 3) {
    int names = 0;
    const std::function<CallNode(int)> build = [&](int d) {
        CallNode node;
        const i64 stages = d < depth ? rng.randint(0, max_stages) : 0;
        for (i64 s = 0; s < stages; ++s) {
            node.stages.emplace_back();
            for (i64 calls = rng.randint(1, max_fanout); calls > 0; --calls) node.stages.back().push_back(build(d + 1));
        }
        node.service = f("svc{}", names++);
        node.op = "op";
        node.before = rng.uniform(0.5, 10);
        node.after = rng.uniform(0, 3);
        node.sigma = 0.6;
        return node;
    };
    return build(0);
}

// ---------------------------------------------------------------- a shop checkout, and sampling policies

/// frontend -> auth, then {catalog -> db, cart -> cache, db, recommendations} in parallel, then
/// pricing -> db. 10 spans per request; ~1.5% of requests fail somewhere.
inline CallNode checkout_service() {
    const auto db = [](const std::string& query, double ms) {
        return CallNode{
            .service = "postgres", .op = query, .before = ms, .after = 0.1, .err_prob = 0.002, .slow_prob = 0.01};
    };
    const CallNode auth{.service = "auth", .op = "verify_token", .before = 3, .after = 0.2, .err_prob = 0.001};
    const CallNode catalog{.service = "catalog", .op = "get_items", .before = 2, .stages = {{db("select_items", 8)}}};
    const CallNode redis{.service = "redis", .op = "GET cart", .before = 0.6, .after = 0.05, .err_prob = 0.001};
    const CallNode cart{.service = "cart", .op = "get_cart", .before = 1, .stages = {{redis}, {db("select_cart", 5)}}};
    const CallNode recommendations{.service = "recommendations",
                                   .op = "for_user",
                                   .before = 25,
                                   .after = 1,
                                   .err_prob = 0.005,
                                   .sigma = 0.7,
                                   .slow_prob = 0.02};
    const CallNode pricing{
        .service = "pricing", .op = "quote", .before = 4, .stages = {{db("select_prices", 5)}}, .err_prob = 0.002};
    return {.service = "frontend",
            .op = "GET /checkout",
            .before = 2,
            .after = 1,
            .stages = {{auth}, {catalog, cart, recommendations}, {pricing}}};
}

struct Simulation {
    std::vector<Trace> traces;
    std::vector<PlanNode> plans;
};
/// n checkouts, one every 10 ms.
inline Simulation simulate_traces(int n, i64 seed = 0, double sample_rate = 1) {
    Random rng(seed);
    const CallNode service = checkout_service();
    Tracer tracer(seed + 1);
    Simulation out;
    for (int i = 0; i < n; ++i) {
        out.plans.push_back(instantiate(service, rng));
        execute(out.plans.back(), 10.0 * i, "", tracer, {.sample_rate = sample_rate});
        out.traces.push_back(std::move(tracer.spans));
        tracer.spans.clear();
    }
    return out;
}

inline bool has_error(const Trace& t) {
    return std::any_of(t.begin(), t.end(), [](const Span& s) { return s.error; });
}
inline i64 count_errors(const std::vector<Trace>& traces) {
    return std::count_if(traces.begin(), traces.end(), has_error);
}
/// The duration that 99% of the traces stay under.
inline double p99_duration(const std::vector<Trace>& traces) {
    std::vector<double> ms;
    for (const Trace& t : traces) ms.push_back(root_of(t).duration());
    std::sort(ms.begin(), ms.end());
    return ms[static_cast<std::size_t>(0.99 * static_cast<double>(ms.size()))];
}

/// Decision made once at the root from the trace id and propagated in the sampled flag, so every
/// service agrees: complete traces, chosen blind to how the request will end.
inline std::vector<Trace> head_sample(const std::vector<Trace>& traces, double p) {
    std::vector<Trace> kept;
    for (const Trace& t : traces)
        if (id_sampled(t[0].trace_id, p)) kept.push_back(t);
    return kept;
}

/// Decision made by a collector after the whole trace arrived: keep every error and every slow
/// trace, plus a fraction p of the rest (by trace id, so it is reproducible).
inline std::vector<Trace> tail_sample(const std::vector<Trace>& traces, double p, double slow_ms) {
    std::vector<Trace> kept;
    for (const Trace& t : traces)
        if (has_error(t) || root_of(t).duration() > slow_ms || id_sampled(t[0].trace_id, p)) kept.push_back(t);
    return kept;
}

struct Coins {
    i64 any_kept = 0, complete = 0;  ///< traces with at least one span kept; traces kept whole
};
/// Negative control: every service flips its own coin (no propagated decision).
inline Coins independent_sample(const std::vector<Trace>& traces, double p, i64 seed = 0) {
    Random rng(seed);
    Coins out;
    for (const Trace& t : traces) {
        std::size_t kept = 0;
        for (std::size_t i = 0; i < t.size(); ++i) kept += rng.random() < p;
        out.any_kept += kept > 0;
        out.complete += kept == t.size();
    }
    return out;
}

}  // namespace observability
