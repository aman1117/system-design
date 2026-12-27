/// Kafka transactions (transactions.hpp) at work: a read-process-write loop that crashes, a zombie
/// instance, and an open transaction that holds back read_committed consumers.
///
///     ./run messaging/transactions
#include "messaging/transactions.hpp"

using namespace messaging;

int main() {
    print("Read-process-write, 300 messages, batches of 7, 5% crash at each step:");
    for (const bool transactional : {false, true}) {
        const PipelineResult r = run_pipeline(transactional, {.seed = 4});
        print(
            "  transactional={:5s}: {:2} crashes, read_committed output {} records ({} duplicates), exactly the input "
            "once each: {}; read_uncommitted sees {}",
            transactional, r.crashes, r.committed_output.size(), r.duplicates, r.exact, r.uncommitted_output.size());
    }
    print("\nZombie instance wakes up after being replaced:");
    for (const bool fencing : {true, false}) {
        const ZombieResult z = zombie_scenario(fencing);
        print("  shared transactional.id={:5s}: zombie fenced: {:5s} committed output {}", fencing, z.fenced, z.output);
    }
    TxnLog log;
    log.append("a");
    log.append("b", TxnId{7, 0});
    log.append("c");
    print(
        "\nLSO with an open transaction at offset 1: LSO = {}, read_committed sees {} (blocked behind it), "
        "read_uncommitted sees {}",
        log.last_stable_offset(), log.values(), log.values(Isolation::ReadUncommitted));
}
