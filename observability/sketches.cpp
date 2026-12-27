/// Four ways to compute a percentile (sketches.hpp) on the same 100,000 latencies, then a fleet
/// with one slow host: the average of the hosts' p99s, the true p99, and the p99 of merged sketches.
///
///     ./run observability/sketches
#include "observability/sketches.hpp"

using namespace observability;

int main() {
    Random rng(1);
    const std::vector<double> xs = latency_sample(rng, 100'000);
    DDSketch dd(0.01);
    FixedBucketHistogram prom;
    HDRHistogram hdr(7);
    for (const double x : xs) {
        dd.add(x);
        prom.add(x);
        hdr.add(static_cast<i64>(x * 1e6));
    }
    print("100,000 lognormal latencies (median 50 ms)");
    print("  {:>6} {:>10} {:>11} {:>7} {:>9} {:>7} {:>9} {:>7}", "q", "exact ms", "Prometheus", "err", "HDR(p=7)",
          "err", "DDSketch", "err");
    for (const double q : {0.5, 0.9, 0.99, 0.999}) {
        const double t = exact_quantile(xs, q), p = prom.quantile(q), h = hdr.quantile(q) / 1e6, d = dd.quantile(q);
        print("  {:>6} {:>10.2f} {:>11.2f} {:>7.1%} {:>9.2f} {:>7.2%} {:>9.2f} {:>7.2%}", q, t * 1e3, p * 1e3,
              relative_error(p, t), h * 1e3, relative_error(h, t), d * 1e3, relative_error(d, t));
    }
    print("  buckets: Prometheus {}, HDR used {} (allocates {}), DDSketch {}", prom.counts.size(), hdr.counts.size(),
          hdr.allocated_buckets(), dd.num_buckets());
    print("  DDSketch(1%) buckets to cover 1 us .. 1 h: {}", DDSketch::buckets_for_range(0.01, 1e-6, 3600));

    const auto groups = fleet_latencies();
    print("\nFleet: 9 healthy hosts x 2,000 requests + 1 slow host x 600 requests");
    print("  average of per-host p99s: {:7.1f} ms", average_of_quantiles(groups, 0.99) * 1e3);
    print("  true p99 of all requests: {:7.1f} ms", exact_quantile(pooled(groups), 0.99) * 1e3);
    print("  p99 of merged DDSketches: {:7.1f} ms", merged_sketch(groups).quantile(0.99) * 1e3);
}
