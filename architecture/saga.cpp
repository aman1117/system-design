/// Run 300 booking sagas over a faulty network with a crashing orchestrator, three times: correct,
/// without idempotency keys, and without a durable log. Only the first keeps every invariant
/// (saga.hpp explains the machinery; saga_visual.cpp shows one saga message by message).
///
///     ./run architecture/saga
#include "architecture/saga.hpp"

using namespace architecture;

int main() {
    print("Booking sagas: 5% lost requests, 5% lost responses, 2% orchestrator crash per log write\n");
    struct Variant {
        std::string label;
        SagaOptions options;
    };
    for (const Variant& v : {Variant{"correct (idempotent + durable log)", {}}, Variant{"no idempotency keys", {.idempotent = false}},
                             Variant{"no durable log (in-memory saga)", {.durable = false}}}) {
        const SagaStats s = simulate(11, v.options);
        print("{}:", v.label);
        print("   committed {}, compensated {}, abandoned {}, crashes {}, network calls {}", s.committed, s.compensated, s.abandoned, s.crashes, s.calls);
        print("   invariant violations: {}{}", s.violations.size(), s.violations.empty() ? "" : "  e.g. " + s.violations[0]);
    }
}
