/// Metric types at work (metrics.hpp): the text a scraper reads, a counter that survives restarts
/// only if you repair the resets, and how fast labels multiply the number of time series.
///
///     ./run observability/metrics
#include "observability/metrics.hpp"

using namespace observability;

int main() {
    Registry reg;
    Counter& requests = reg.add(Counter("http_requests_total", "Requests served."));
    Gauge& inflight = reg.add(Gauge("http_inflight_requests", "Requests being served."));
    auto& latency =
        reg.add(observability::Histogram("http_request_duration_seconds", "Latency.", {0.05, 0.1, 0.25, 0.5, 1.0}));
    Random rng(0);
    for (int i = 0; i < 200; ++i) {
        requests.inc({{"method", "GET"}, {"code", rng.random() < 0.02 ? "500" : "200"}});
        latency.observe(rng.expovariate(1 / 0.08), {{"method", "GET"}});
    }
    inflight.set(7);
    print("Exposition format (what GET /metrics returns):\n");
    print(reg.render());

    const Scrape s = scrape();
    const auto off = [&](double estimate) { return (estimate - s.served) / s.served; };
    const double repaired = increase(s.samples), naive = naive_increase(s.samples);
    print("Counter scraped every 15 s for 2 h with 3 restarts: true requests {:,.0f}", s.served);
    print("  increase() with reset detection: {:,.0f}   ({:+.3%}: requests lost in crashes)", repaired, off(repaired));
    print("  naive last - first:              {:,.0f}   ({:+.1%})", naive, off(naive));

    print("\nCardinality of one latency histogram (14 series per label set, ~4 KiB/series):");
    for (const Rung& r : cardinality_ladder()) print("  {:22} {:>16,} series {:>12,.2f} GiB", r.added, r.series, r.gib);
}
