/// Two workers under the deterministic scheduler (scheduler.hpp): one seed, one interleaving.
///
/// Each worker writes four entries to a shared log and pauses after each. Run it twice: seed 1
/// always gives the same order, and seed 2 always gives the same other order.
///
///     ./run api_design/scheduler
#include "api_design/scheduler.hpp"

#include "common/text.hpp"

using namespace api_design;

Task<> worker(std::string name, int n, std::vector<std::string>& log) {
    for (int i = 0; i < n; ++i) {
        log.push_back(name + std::to_string(i));
        co_await yield();
    }
}

int main() {
    for (const u64 seed : {1, 2}) {
        std::vector<std::string> log;
        Scheduler sched(seed);
        sched.spawn(worker("a", 4, log));
        sched.spawn(worker("b", 4, log));
        sched.run();
        print("seed {}: interleaving {}", seed, join(log, " "));
    }
}
