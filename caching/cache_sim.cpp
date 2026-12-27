/// Hit-ratio tables for every policy and workload, Che's formula against simulation, the value of a
/// hit-ratio point in database load and latency, and the cost model.
///
///     ./run caching/cache_sim
#include "caching/cache_sim.hpp"

using namespace caching;

const i64 N_KEYS = 10'000;
const std::size_t LENGTH = 60'000;
const std::vector<i64> SIZES = {10, 50, 100, 250, 500, 1000, 2000};

void print_zipf_tables() {
    for (const double alpha : {0.8, 1.0, 1.2}) {
        const Trace trace = zipf_trace(N_KEYS, alpha, LENGTH, 1);
        print("\nZipf alpha={}, {:,} keys, {:,} requests (hit ratio over the second half)", alpha, N_KEYS, LENGTH);
        std::string head = f("  {:>9}", "size");
        for (const std::string& policy : POLICY_NAMES) head += f("{:>10}", policy);
        print("{}", head);
        for (const i64 size : SIZES) {
            std::string row = f("  {:>9d}", size);
            for (const std::string& policy : POLICY_NAMES) row += f("{:10.1%}", hit_ratio(policy, size, trace));
            print("{}", row);
        }
    }
}

void print_pattern(const std::string& title, const Trace& trace, std::size_t capacity, double warmup = 0.5) {
    print("\n{}", title);
    for (const std::string& policy : POLICY_NAMES)
        print("  {:10} {:6.1%}", policy, hit_ratio(policy, capacity, trace, warmup));
}

void print_che_vs_simulation() {
    print("\nChe's approximation vs simulated LRU (alpha 0.8, 10,000 keys, 200,000 requests)");
    const std::vector<double> simulated = lru_curve(zipf_trace(N_KEYS, 0.8, 200'000, 4), SIZES);
    const std::vector<double> probs = zipf_probs(N_KEYS, 0.8);
    for (std::size_t i = 0; i < SIZES.size(); ++i)
        print("  C={:5d}  simulated {:6.2%}  Che {:6.2%}  ideal top-C {:6.2%}", SIZES[i], simulated[i],
              che_lru_hit_ratio(probs, SIZES[i]), top_k_share(N_KEYS, 0.8, SIZES[i]));
}

void print_value_of_a_point() {
    print("\nThe value of a hit-ratio point (100,000 req/s; hit 0.5 ms, miss 10.5 ms)");
    for (const double h : {0.80, 0.90, 0.95, 0.98, 0.99, 0.995}) {
        const std::vector<double> ms = sample_latencies(h, 20'000, 5);
        print("  h={:6.1%}  backend {:8,.0f} QPS  mean {:5.2f} ms  sim p50 {:5.2f}  p99 {:5.2f} ms", h,
              100'000 * (1 - h), mean_latency(h, 0.5, 10.5), percentile(ms, 50), percentile(ms, 99));
    }
}

void print_cost_model() {
    const CostModel m;
    const std::vector<Bucket> keys = zipf_buckets(m.n_objects, m.alpha);
    const auto share = [&](i64 objects) { return static_cast<double>(objects) / static_cast<double>(m.n_objects); };
    print(
        "\nCost model: {:,.0f} reads/s over {:,} objects of {} KB, Zipf {}, "
        "${}/GB-month RAM, {:,.0f} QPS per ${:,.0f}/month DB node",
        m.qps, m.n_objects, m.object_kb, m.alpha, m.ram_usd_per_gb_month, m.db_qps_per_node, m.db_usd_per_node_month);
    print("  (H(10^9, 0.9) = {:.2f}; LRU hit ratio from Che over 2,000 log buckets)", harmonic(m.n_objects, m.alpha));
    for (const double fraction : {0.001, 0.01, 0.03, 0.1, 0.2, 0.3, 0.5, 0.7, 1.0}) {
        const Cost c = lru_cost(static_cast<i64>(static_cast<double>(m.n_objects) * fraction), m, keys);
        print(
            "  cache {:7.2%} = {:>11,} objects {:8.1f} GB  hit {:6.1%}  RAM ${:>9,.0f}  "
            "DB {:3d} nodes ${:>8,.0f}  total ${:>9,.0f}/month",
            fraction, c.objects, c.gb, c.hit, c.ram, c.db_nodes, c.db, c.total);
    }
    const Cost c = cost_optimum(m, keys);
    print(
        "  optimum (exact, whole DB nodes): cache {:.1%} = {:,} objects {:,.0f} GB  hit {:6.1%}  RAM ${:,.0f}  "
        "DB {} nodes ${:,.0f}  total ${:,.0f}/month",
        share(c.objects), c.objects, c.gb, c.hit, c.ram, c.db_nodes, c.db, c.total);
    const double t = che_time(keys, c.objects);
    print("  there Che's characteristic time is T = {:.2e} requests = {:.1f} hours at {:,.0f} reads/s", t,
          t / m.qps / 3600, m.qps);

    CostModel busier = m;
    busier.qps *= 2;
    const Cost b = cost_optimum(busier, keys);
    print("  with twice the traffic the optimum is {:.1%} of the catalogue: hit {:.1%}, {} DB nodes, ${:,.0f}/month",
          share(b.objects), b.hit, b.db_nodes, b.total);
}

int main() {
    print_zipf_tables();
    print_pattern("Scan-polluted Zipf (alpha 1.0; a 1,000-key one-time scan every 2,000 requests), cache = 500",
                  scan_polluted(N_KEYS, 1.0, LENGTH, 2000, 1000, 2), 500);
    print_pattern("Loop over 1,100 keys, cache = 1,000 (LRU and FIFO evict exactly the key needed next)",
                  loop_trace(1100, 22'000), 1000);
    print_pattern("Shifting hot set (alpha 1.0, 4 phases), cache = 500", shifting_hot_set(N_KEYS, 1.0, LENGTH, 4, 3),
                  500, 0.0);
    print_che_vs_simulation();
    print_value_of_a_point();
    print_cost_model();
}
