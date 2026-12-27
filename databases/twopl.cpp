/// Two short demonstrations of strict two-phase locking (twopl.hpp): the simplest deadlock, and the
/// upgrade deadlock of two read-modify-writes.
///
///     ./run databases/twopl
#include "databases/twopl.hpp"

using namespace databases;

namespace {

Transaction add_one() {
    const Value x = co_await read("x");
    co_await write("x", x.number() + 1);
}

/// What the last column of the trace says about an event.
std::string note(const Event& e) {
    if (e.kind == "blocked") return repr(e.waits);
    if (e.kind == "aborted") return e.reason;
    return e.answer == Answer() ? "" : repr(e.answer);
}

}  // namespace

int main() {
    LockManager lm;
    lm.acquire("T1", "x", LockManager::X);
    lm.acquire("T2", "y", LockManager::X);
    const std::vector<std::pair<std::string, std::string>> requests = {{"T1", "y"}, {"T2", "x"}};
    for (const auto& [tx, key] : requests) {
        try {
            lm.acquire(tx, key, LockManager::X);
        } catch (const Blocked& b) {
            print("{} requests X({}) -> blocked by {}", tx, key, std::vector(b.holders.begin(), b.holders.end()));
        }
    }
    Dict<std::string, std::vector<std::string>> graph;
    for (const auto& [tx, others] : lm.wait_for) graph[tx] = {others.begin(), others.end()};
    print("wait-for graph: {} -> deadlock cycle {}", graph, lm.detect_deadlock());

    const State initial = {{"x", 0}};
    TwoPLStore store(initial);
    const Outcome out = run(store, {{"T1", add_one}, {"T2", add_one}}, {"T1", "T2", "T1", "T2", "T1", "T2"});
    print("\nRead-modify-write x += 1 twice under strict 2PL (both read x with S locks, then both");
    print("want to upgrade to X): the upgrade deadlock.");
    for (const Event& e : out.trace) print("  {}: {:22} {:8} {}", e.txn, e.op, e.kind, note(e));
    print("  final {}, committed {}, aborted {}", out.final_state, out.committed, out.aborted);
}
