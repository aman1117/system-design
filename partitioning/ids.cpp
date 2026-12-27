/// Run the ID generators: a Snowflake through sequence overflow and a clock step, collisions of naive
/// and random IDs, and what random vs time-ordered keys do to a B+-tree.
///
///     ./run partitioning/ids
#include "partitioning/ids.hpp"

using namespace partitioning;

int main() {
    SimClock clock(1700000000000, 10000, {{50000, -3}});
    Snowflake generator(7, clock);
    std::vector<i64> ids;
    for (int i = 0; i < 200000; ++i) ids.push_back(generator.next_id());
    const bool increasing = std::ranges::adjacent_find(ids, std::greater_equal<>()) == ids.end();
    const bool unique = std::set<i64>(ids.begin(), ids.end()).size() == ids.size();
    print("Snowflake, worker 7, 10,000 requests per ms (> 4,096 per ms capacity), clock steps back 3 ms once");
    print("  {:,} IDs, unique={}, strictly increasing={}, waits={}, simulated ms slept={}", ids.size(), unique,
          increasing, generator.waits, clock.slept_ms);
    const SnowflakeParts first = decode_snowflake(ids[0]);
    print("  first id {} -> {{'ms': {}, 'worker': {}, 'seq': {}}}", ids[0], first.ms, first.worker, first.sequence);
    const double years = std::pow(2.0, TIMESTAMP_BITS) / 1000 / 3600 / 24 / 365.25;
    print("  41 bits of ms last {:.1f} years; capacity per worker = {:,} IDs/s", years, (MAX_SEQUENCE + 1) * 1000);

    SimClock naive_clock(0, 3);
    std::set<i64> naive;
    const int n_naive = 3000;
    for (int i = 0; i < n_naive; ++i) naive.insert(naive_timestamp_id(naive_clock));
    print("\nNaive 'timestamp in ms' IDs at 3 per ms: {:,} collisions in {:,}", n_naive - std::ssize(naive), n_naive);
    for (const auto& [n, bits] : std::vector<std::pair<double, int>>{{1e6, 64}, {1e9, 64}, {1e9, 122}, {1e12, 122}})
        print("  random {}-bit IDs, n={:.0e}: P(any collision) = {:.2e}", bits, n,
              birthday_collision_probability(n, bits));

    Random rng(5);
    UUIDv7 v7(SimClock(1700000000000, 50), Random(6));
    std::vector<U128> v4_keys, v7_keys;
    for (int i = 0; i < 60000; ++i) v4_keys.push_back(uuid4(rng).value), v7_keys.push_back(v7.next().value);
    print("\nB+-tree leaf level, 64 keys per page, 60,000 inserts, LRU pool of 64 pages");
    for (const auto& [name, keys] : {std::pair("UUIDv4", v4_keys), std::pair("UUIDv7", v7_keys)}) {
        const InsertProfile p = insert_profile(keys);
        print(
            "  {}: fill {:.2f}, pages {}, distinct pages touched by the last 1,000 inserts {}, "
            "buffer-pool miss rate {:.2f}",
            name, p.fill, p.pages, p.touched_per_window, p.miss_rate);
    }
}
