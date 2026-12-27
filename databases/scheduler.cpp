/// The oracle of scheduler.hpp on the smallest example: two transactions update x, and only some
/// results can be explained by running them one after the other.
///
///     ./run databases/scheduler
#include "databases/scheduler.hpp"

using namespace databases;

namespace {

Transaction add_one() {
    const Value x = co_await read("x");
    co_await write("x", x.number() + 1);
}
Transaction times_ten() {
    const Value x = co_await read("x");
    co_await write("x", x.number() * 10);
}

}  // namespace

int main() {
    const Programs programs = {{"T1", add_one}, {"T2", times_ten}};
    const State initial = {{"x", 1}};
    const std::vector<std::vector<std::string>> orders = {{"T1", "T2"}, {"T2", "T1"}};
    for (const auto& order : orders) {
        const SerialRun r = run_serial(programs, order, initial);
        print("serial {} then {}: reads {}, final {}", order[0], order[1], r.reads, r.state);
    }

    Outcome lost;
    lost.committed = {"T1", "T2"};
    lost.reads = {{"T1", {Value(1)}}, {"T2", {Value(1)}}};
    lost.final_state = {{"x", 10}};
    const auto order = find_serial_order(programs, initial, lost);
    print("history where both read x=1 and the final x=10 (T1's +1 lost): {}",
          order ? "serializable as " + repr(*order) : "NOT serializable");
    print("wait-for graph {A: {B}, B: {C}, C: {A}} has the cycle " +
          repr(find_cycle({{"A", {"B"}}, {"B", {"C"}}, {"C", {"A"}}})));
}
