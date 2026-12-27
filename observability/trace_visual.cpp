/// Step-by-step terminal walkthrough of one distributed trace.
///
///   1. the call graph of a checkout request (10 calls, 4 parallel)
///   2. the request executing in simulated time: every span opening and closing, with the
///      W3C traceparent header that each service received from its caller
///   3. the finished trace as a Gantt chart, the critical path drawn in solid blocks
///   4. the critical path as a table of segments (who was the bottleneck, when, for how long)
///   5. "what if": make one on-path and one off-path call 2x faster and re-run the same request
///
///     ./run observability/trace_visual               (press Enter between steps)
///     ./run observability/trace_visual --no-pause
#include "common/args.hpp"
#include "common/dict.hpp"
#include "common/term.hpp"
#include "observability/tracing.hpp"

using namespace observability;

const int WIDTH = 64;

void header(const std::string& title) {
    const std::string line = repeat("=", 78);
    print("\n{}\n{}\n{}", line, title, line);
}

Tracer replay(const PlanNode& plan) {
    Tracer tracer(11, true);
    execute(plan, 0, "", tracer);
    return tracer;
}

void show_topology() {
    header("1. The call graph of GET /checkout (stages run in sequence, calls in a stage in parallel)");
    print(R"(
   frontend ──1──> auth.verify_token
            ──2──> catalog.get_items ──> postgres.select_items
                   cart.get_cart     ──> redis.GET cart, then postgres.select_cart
                   recommendations.for_user
            ──3──> pricing.quote     ──> postgres.select_prices
)");
}

void show_execution(Tracer tracer) {
    header("2. Executing: spans open and close; the header is all that crosses the network");
    std::stable_sort(tracer.log.begin(), tracer.log.end(), [](const auto& a, const auto& b) { return a.t < b.t; });
    for (const auto& e : tracer.log) {
        const std::string line = f("  t={:6.2f} ms  {}", e.t, e.text);
        print("{}", line.size() <= 140 ? line : line.substr(0, 137) + "...");
    }
    print("\n  every span carries trace id {};", root_of(tracer.spans).trace_id.hex());
    print("  each child's parent id is the span id of the caller (the 3rd field of its header).");
}

/// One row per span; a column is on the critical path if the request was waiting for this span then.
void show_gantt(const Trace& trace) {
    header("3. The trace as a Gantt chart");
    const double total = root_of(trace).duration(), scale = WIDTH / total;
    const auto column = [&](double ms) { return static_cast<int>(ms * scale); };
    const std::set<int> on_path = critical_path_nodes(trace);
    const std::vector<Segment> segments = critical_path(trace);
    std::vector<const Span*> rows;
    for (const Span& s : trace) rows.push_back(&s);
    std::stable_sort(rows.begin(), rows.end(), [](const Span* a, const Span* b) {
        return std::pair(a->start, -a->end) < std::pair(b->start, -b->end);
    });

    print("  {:30} 0 ms{}{:5.1f} ms", "span", repeat(" ", WIDTH - 10), total);
    for (const Span* s : rows) {
        const int first = column(s->start), last = std::min(std::max(first + 1, column(s->end)), WIDTH);
        std::vector<std::string> row(static_cast<std::size_t>(WIDTH), " ");
        for (int i = first; i < last; ++i) row[static_cast<std::size_t>(i)] = "░";
        for (const Segment& seg : segments) {
            if (seg.span != s) continue;
            for (int i = std::max(first, column(seg.from)); i < last && i <= column(seg.to); ++i)
                row[static_cast<std::size_t>(i)] = "█";
        }
        print(" {}{:30}|{}|", on_path.count(s->node) ? "*" : " ", s->label(), join(row, ""));
    }
    print("  █ = on the critical path (this span was what the request waited for), ░ = off it");
}

void show_segments(const Trace& trace) {
    header("4. Critical path segments, walking back from the end of the root span");
    std::vector<Segment> segments = critical_path(trace);
    std::stable_sort(segments.begin(), segments.end(),
                     [](const Segment& a, const Segment& b) { return a.from < b.from; });
    Dict<std::string, double> by_span;
    double sum = 0;
    for (const Segment& s : segments) {
        print("  {:6.2f} -> {:6.2f} ms  {:6.2f} ms  {}", s.from, s.to, s.length(), s.span->label());
        by_span[s.span->label()] += s.length();
        sum += s.length();
    }
    const double total = root_of(trace).duration();
    print("  sum of segments = {:.2f} ms = root duration {:.2f} ms", sum, total);
    std::vector<std::string> top;
    for (const auto& [name, ms] : most_common(by_span, 3)) top.push_back(f("{} {:.0%}", name, ms / total));
    print("  biggest contributors: {}", join(top, ", "));
}

/// The first call to this service in the plan.
PlanNode* find(PlanNode& plan, const std::string& service) {
    if (plan.service == service) return &plan;
    for (auto& stage : plan.stages)
        for (PlanNode& call : stage)
            if (PlanNode* hit = find(call, service)) return hit;
    return nullptr;
}

void show_what_if(const PlanNode& plan, double base) {
    header("5. What if: make one call 2x faster and replay the very same request");
    for (const std::string service : {"recommendations", "catalog"}) {
        PlanNode faster = plan;
        PlanNode& call = *find(faster, service);
        const double own_work = call.before;
        call.before /= 2;
        const double now = root_of(replay(faster).spans).duration();
        print("  {:16} own work {:5.1f} -> {:5.1f} ms: end to end {:5.1f} -> {:5.1f} ms ({:+.0%})", service, own_work,
              call.before, base, now, (now - base) / base);
    }
    print(
        "  Only work on the critical path moves the end-to-end latency. Optimizing the\n"
        "  catalog call is wasted effort for this request (until it becomes the longest\n"
        "  branch). Aggregated over many traces, this is how you pick what to speed up.");
}

int main(int argc, char** argv) {
    Args args(argc, argv, "Walk through one distributed trace, step by step.");
    if (args.flag("--no-pause", "do not wait for Enter between the steps")) no_pause();
    args.done();

    Random rng(4);
    const PlanNode plan = instantiate(checkout_service(), rng);
    const Tracer tracer = replay(plan);
    show_topology();
    pause("  [Enter] ");
    show_execution(tracer);
    pause("  [Enter] ");
    show_gantt(tracer.spans);
    pause("  [Enter] ");
    show_segments(tracer.spans);
    pause("  [Enter] ");
    show_what_if(plan, root_of(tracer.spans).duration());
}
