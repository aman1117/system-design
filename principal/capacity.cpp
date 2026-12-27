/// Capacity planning on one example (capacity.hpp): learn growth and seasonality from three years of
/// history, plan the next two years of servers, buy them quarterly, and price every kind of headroom.
///
///     ./run principal/capacity
#include "common/fmt.hpp"
#include "principal/capacity.hpp"

using namespace principal;

int main() {
    const std::vector<double> history = sample_history();
    const Growth fit = fit_growth(history);
    print("1. Fit growth + seasonality from 36 months of noisy history (true g = 4.0%/month)");
    print("   fitted g = {:.2f}%/month  ({:.0f}%/year), Dec factor {:.2f} (true {:.2f})", 100 * fit.monthly,
          100 * (std::pow(1 + fit.monthly, 12) - 1), fit.seasonal[11], SEASONAL[11] / average(SEASONAL));

    const double now_peak = fit.base_peak * std::pow(1 + fit.monthly, static_cast<double>(history.size()));
    const std::vector<double> peaks = forecast(now_peak, fit.monthly, 24);
    const int per_server = 1'000, lead = 3;
    print(
        "\n2. Plan the next 24 months: per-server capacity {:,} QPS at the SLO knee, target 60% utilization, "
        "N+2, 3 zones, survive a zone at 85%",
        per_server);
    print("   {:>5} {:>10} {:>8} {:>8} {:>6} {:>8}  {}", "month", "peak QPS", "servers", "per zone", "util", "util -AZ",
          "binding");
    for (int m = 0; m < 24; m += 3) {
        const Plan p = plan(peaks[m], per_server);
        print("   {:5d} {:10,.0f} {:8d} {:8d} {:5.0f}% {:7.0f}%  {}", m, peaks[m], p.total, p.per_zone,
              100 * p.util_normal, 100 * p.util_zone_loss, p.binding);
    }

    const std::vector<int> bought = procurement(peaks, per_server, lead);
    std::vector<int> just_in_time;
    for (const double v : peaks) just_in_time.push_back(plan(v, per_server).total);
    print(
        "\n3. Quarterly orders with a {}-month lead time: servers grow {} -> {}; {:.0f}% more server-months than "
        "just-in-time ({:,.0f} vs {:,.0f})",
        lead, bought.front(), bought.back(), 100 * (total(bought) / total(just_in_time) - 1), total(bought),
        total(just_in_time));

    const double peak = 50'000;
    print("\n4. The headroom tax at {:,.0f} QPS peak ({:,} QPS per server):", peak, per_server);
    const std::vector<std::pair<std::string, PlanOptions>> configs = {
        {"no headroom, N+0, 1 zone", {.target_util = 1.0, .spares = 0, .zones = 1}},
        {"60% target, N+0, 1 zone", {.spares = 0, .zones = 1}},
        {"60% target, N+2, 1 zone", {.zones = 1}},
        {"60% target, N+2, 3 zones, policy B (85% after loss)", {}},
        {"60% target, N+2, 2 zones, policy B (85% after loss)", {.zones = 2}},
        {"60% target, N+2, 3 zones, policy A (60% after loss)", {.policy = Policy::A}},
        {"60% target, N+2, 2 zones, policy A (60% after loss)", {.zones = 2, .policy = Policy::A}}};
    for (const auto& [label, options] : configs) {
        const Plan p = plan(peak, per_server, options);
        const std::string after = options.zones > 1 ? f("; {:.0f}% after a zone loss", 100 * p.util_zone_loss) : "";
        print("   {:52} {:4d} servers ({}{})", label, p.total, p.binding, after);
    }

    const int n = 60;
    print("\n5. P(headroom breach) = P(more than the spares are down) for {} servers, each down 1% of hours:", n);
    for (int spares = 0; spares <= 3; ++spares) {
        const double breach = overload_probability(n, spares, 0.01);
        print("   N+{}: {:7.3f}% of hours  (~{:,.0f} h/year)", spares, 100 * breach, breach * 8760);
    }
}
