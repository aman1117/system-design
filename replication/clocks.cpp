/// Watch the clocks of clocks.hpp disagree: Lamport, vector and hybrid logical clocks side by side on
/// one random execution, then the writes that last-writer-wins loses as clock skew grows.
///
///     ./run replication/clocks
#include "replication/clocks.hpp"

#include "common/text.hpp"

using namespace replication;

/// The clock as a row of numbers, one per process: "[2,0,1]".
std::string as_list(const VectorClock& vc, int n_procs) {
    std::vector<std::string> parts;
    for (int p = 0; p < n_procs; ++p) {
        const auto it = vc.find(process_name(p));
        parts.push_back(std::to_string(it == vc.end() ? 0 : it->second));
    }
    return "[" + join(parts, ",") + "]";
}

int main() {
    print("Lamport vs vector clocks vs HLC on one random execution (3 processes, 12 events)\n");
    const std::vector<Event> events = random_history(3, 12, 7, {.step_ms = 0.5}).events;
    const auto before = happens_before_matrix(events);
    print("  {:>2} {:>4} {:>5} {:>7} {:>7}  {:<13} HLC (l, c)", "#", "proc", "kind", "wall ms", "Lamport",
          "vector clock");
    const std::vector<std::string> kinds = {"local", "send", "recv"};
    for (const Event& e : events)
        print("  {:>2} {:>4} {:>5} {:>7} {:>7}  {:<13} {}", e.idx, process_name(e.proc), kinds[e.kind], e.pt, e.lamport,
              as_list(e.vc, 3), e.hlc);

    int concurrent = 0, lamport_ordered = 0;
    for (std::size_t i = 0; i < events.size(); ++i)
        for (std::size_t j = i + 1; j < events.size(); ++j)
            if (!before[j][i] && !before[i][j]) {
                ++concurrent;
                lamport_ordered += events[i].lamport != events[j].lamport;
            }
    print(
        "\n  {0} concurrent pairs; Lamport puts {1} of them in an order that means nothing. Vector clocks flag all {0} "
        "as concurrent.",
        concurrent, lamport_ordered);

    print("\nLast-writer-wins with skewed clocks (writes 10 ms apart on average; each line is the");
    print("mean over 20 random draws of the 5 node offsets, 5,000 writes each)");
    for (const int skew : {0, 1, 5, 10, 20, 50, 100}) {
        double lost = 0;
        for (int seed = 0; seed < 20; ++seed) lost += lww_lost_writes(skew, 10.0, 5000, seed);
        print("  clock skew {:>3} ms -> {:6.2%} of causally later writes silently lost", skew, lost / 20);
    }
}
