/// One traced checkout and its critical path, then what head, tail and uncoordinated sampling keep
/// of 20,000 checkouts (tracing.hpp).
///
///     ./run observability/tracing
#include "observability/tracing.hpp"

using namespace observability;

int main() {
    const Simulation one = simulate_traces(1, 4);
    Trace spans = one.traces[0];
    std::stable_sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.start < b.start; });
    print("One checkout request: {} spans, {:.1f} ms end to end", spans.size(), root_of(spans).duration());
    const std::set<int> on_path = critical_path_nodes(spans);
    for (const Span& s : spans)
        print("  {} {:32} {:7.2f} -> {:7.2f} ms", on_path.count(s.node) ? "*" : " ", s.label(), s.start, s.end);
    const PlanPath longest = longest_path_bruteforce(one.plans[0]);
    double path_ms = 0;
    for (const Segment& s : critical_path(spans)) path_ms += s.length();
    print("  critical path (*) from timestamps: {:.2f} ms; brute force over the plan: {:.2f} ms; same spans: {}",
          path_ms, longest.length, std::set<int>(longest.nodes.begin(), longest.nodes.end()) == on_path);

    const std::vector<Trace> traces = simulate_traces(20'000, 1).traces;
    const auto n = static_cast<double>(traces.size()), errors = static_cast<double>(count_errors(traces));
    const double slow = p99_duration(traces);
    print("\n{:,} traces, {} with an error ({:.2%}), p99 latency {:.1f} ms", traces.size(), count_errors(traces),
          errors / n, slow);
    const auto share = [&](const std::vector<Trace>& kept) { return static_cast<double>(kept.size()) / n; };
    const auto errors_kept = [&](const std::vector<Trace>& kept) {
        return static_cast<double>(count_errors(kept)) / errors;
    };
    for (const double p : {0.01, 0.1}) {
        const std::vector<Trace> head = head_sample(traces, p), tail = tail_sample(traces, p, slow);
        print("  p={:<5} head keeps {:6.2%} of traces, {:6.1%} of errors | tail keeps {:6.2%}, {:6.1%} of errors", p,
              share(head), errors_kept(head), share(tail), errors_kept(tail));
    }
    const Coins coins = independent_sample(traces, 0.5);
    print("  independent 50% coin per service: {:.1%} of traces have some span, {:.2%} are complete (0.5^10 = {:.2%})",
          static_cast<double>(coins.any_kept) / n, static_cast<double>(coins.complete) / n, std::pow(0.5, 10));
}
