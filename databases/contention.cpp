/// Fewer hot rows = more contention: the table behind section 10 of the README, from the simulator in
/// contention.hpp.
///
///     ./run databases/contention
#include "databases/contention.hpp"

using namespace databases;

int main() {
    print("8 clients, 2,000 ticks, 50% read-only (6 reads) / 50% update (2 read-modify-writes)");
    print("{:6} {:>5} {:>17} {:>8} {:>10} {:>10} {:>11}", "engine", "rows", "commits/1k ticks", "abort %", "blocked %",
          "deadlocks", "lost incr.");
    for (const std::string engine : {"2PL", "SI", "SSI", "RC"})
        for (const int rows : {1000, 200, 50, 20, 10, 5}) {
            const Metrics m = simulate(engine, rows);
            print("{:6} {:5} {:17.1f} {:8.1f} {:10.1f} {:10} {:11}", engine, rows, m.throughput(), 100 * m.abort_rate(),
                  100 * m.blocked_share(), m.deadlocks, m.lost_increments());
        }
    const Metrics m = simulate("RC", 20, {.for_update = true});
    print("\nRC with SELECT ... FOR UPDATE, 20 rows: {:.1f} commits/1k ticks, lost increments {}", m.throughput(),
          m.lost_increments());
}
