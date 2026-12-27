/// Four ways to move a table that is being written to, and how many rows each one gets wrong.
///
///     ./run partitioning/resharding
#include "partitioning/resharding.hpp"

using namespace partitioning;

int main() {
    print("Migrating 5,000 rows in batches of 100 while the app writes 20 rows per tick\n");
    print("  {:<24}{:>11}{:>7}{:>13}", "strategy", "wrong rows", "ticks", "write pause");
    for (const auto& [strategy, name] : STRATEGIES) {
        const Migration m = migrate(strategy);
        print("  {:<24}{:>11}{:>7}{:>10} tick", name, m.wrong, m.ticks, m.paused_ticks);
    }
}
