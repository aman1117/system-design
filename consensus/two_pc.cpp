/// Two-phase commit (two_pc.hpp): how long participants hold their locks when the coordinator
/// crashes at three scripted points, then 2,000 random transactions for the correct protocol and for
/// two classic bugs.
///
///     ./run consensus/two_pc
#include "consensus/two_pc.hpp"

using namespace consensus;

int main() {
    print("Blocking: all 3 participants vote YES, the coordinator crashes for 1,000 ms:");
    for (const CrashPoint point :
         {CrashPoint::BeforeDecision, CrashPoint::AfterCommitLogged, CrashPoint::AfterFirstSend})
        for (const bool cooperative : {false, true}) {
            const TransactionResult r = blocking_demo(point, 1000.0, cooperative);
            print("  crash {:20s} cooperative={:5s}  -> {}, locks held {:.0f} ms", name(point), repr(cooperative),
                  r.states, r.lock_hold_ms);
        }
    print();
    print("2PC, 3 participants, coordinator crashes at a random moment (down 50-2000 ms),");
    print("participants crash 20% of the time, 10% NO votes. 2,000 transactions each:\n");
    const std::vector<std::pair<std::string, TransactionOptions>> variants = {
        {"correct 2PC", {}},
        {"+ cooperative termination", {.cooperative = true}},
        {"BUG: prepared participant times out and aborts", {.impatient = true}},
        {"BUG: send COMMIT before logging it", {.log_before_send = false}}};
    for (const auto& [name, options] : variants) {
        int mixed = 0, commits = 0;
        std::vector<double> holds;
        for (int seed = 0; seed < 2000; ++seed) {
            const TransactionResult r = run_transaction(seed, options);
            mixed += !r.atomic;
            commits += std::count(r.states.begin(), r.states.end(), "commit") == 3;
            holds.push_back(r.lock_hold_ms);
        }
        std::sort(holds.begin(), holds.end());
        print("  {:48s} mixed outcomes {:4d}   all-commit {:4d}   lock hold p50 {:6.0f} ms  p99 {:6.0f} ms", name,
              mixed, commits, holds[1000], holds[1980]);
    }
}
