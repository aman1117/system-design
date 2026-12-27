/// Print the anomaly table of anomalies.hpp: 13 scripted interleavings on 6 engines, each cell judged
/// by the serializability oracle, and one negative control without any locks.
///
///     ./run databases/anomalies
#include "databases/anomalies.hpp"

#include "common/text.hpp"

using namespace databases;

int main() {
    const Matrix<std::string> verdicts = matrix();
    std::size_t width = 0;
    for (const Anomaly& a : ANOMALIES) width = std::max(width, a.title.size());

    std::string header = ljust("", width);
    for (const EngineColumn& e : ENGINES) header += f(" {:>9}", e.label);
    print("{}", header);
    for (const Anomaly& a : ANOMALIES) {
        std::string row = ljust(a.title, width);
        for (const EngineColumn& e : ENGINES) row += f(" {:>9}", verdicts.at(a.key).at(e.label));
        print("{}", row);
    }
    print("\nANOMALY = no serial order reproduces the result; wait = a lock serialized them;");
    print("abort = the engine aborted one (retry needed); ok = the snapshot hid the conflict.");
    for (const EngineColumn& e : ENGINES) print("  {:9} {}", e.label, e.description);

    const Case no_locks = run_case(anomaly("dirty_write"), on_2pl({.locking = false}));
    print("\nNegative control, dirty write with NO locks at all: {}, final {}", no_locks.verdict,
          no_locks.outcome.final_state);
}
