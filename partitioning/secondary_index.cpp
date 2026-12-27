/// Load 20,000 rows into a table with a local index and one with a global index, compare how many
/// partitions a write and a query touch, then watch scatter-gather latency grow with the fan-out.
///
///     ./run partitioning/secondary_index
#include "partitioning/secondary_index.hpp"

using namespace partitioning;

int main() {
    const std::vector<Record> rows = make_rows(20000, 3);
    const int p = 16;
    LocalIndexTable local(p);
    GlobalIndexTable global(p);
    int local_writes = 0, global_writes = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        local_writes += local.put(static_cast<int>(i), rows[i]);
        global_writes += global.put(static_cast<int>(i), rows[i]);
    }
    const double n = static_cast<double>(rows.size());
    print("{:,} rows (fields color/make/city), {} shards", rows.size(), p);
    print("  partitions touched per write: local {:.2f}, global {:.2f}", local_writes / n, global_writes / n);
    for (const std::string term : {"color=red", "city=city7"}) {
        const QueryResult l = local.query(term), g = global.query(term);
        print("  query {:<12} -> {:5d} rows; shards contacted: local {}, global {}  (same answer: {})", term,
              l.ids.size(), l.partitions, g.partitions, l.ids == g.ids && g.ids == brute_force(rows, term));
    }

    print("\nScatter-gather latency (each shard: ~2 ms, 1% chance of a 50-150 ms hiccup)");
    print("  {:>8}{:>9}{:>9}{:>13}{:>12}", "fan-out", "p50 ms", "p99 ms", "P(slow) sim", "1-(0.99)^n");
    for (const int fanout : {1, 4, 16, 64, 100, 256}) {
        const std::vector<double> ms = scatter_gather(fanout, 4000, static_cast<u64>(fanout));
        print("  {:>8}{:>9.1f}{:>9.1f}{:>13.3f}{:>12.3f}", fanout, nearest_rank(ms, 50), nearest_rank(ms, 99),
              slow_share(ms), 1 - std::pow(0.99, fanout));
    }
}
