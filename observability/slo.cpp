/// The arithmetic of error budgets and burn rates (slo.hpp), then five alerting strategies on the
/// same six simulated months.
///
///     ./run observability/slo
#include "observability/slo.hpp"

using namespace observability;

int main() {
    print("SLO {:.1%} over {} days: budget = {:.1f} minutes of total outage ({:.1%} of requests)", SLO, PERIOD_DAYS,
          BUDGET * PERIOD_MIN, BUDGET);

    struct Row {
        double fraction, window;
        std::string name;
    };
    print("\nSRE workbook burn rates (burn = budget fraction * period / window):");
    for (const Row& r : {Row{0.02, 60, "1 h"}, Row{0.05, 360, "6 h"}, Row{0.10, 4320, "3 d"}}) {
        const double b = burn_rate_for(r.fraction, r.window);
        print("  {:4.0%} of budget in {:>3}: burn {:5.1f}x = error ratio {:.2%}; budget gone in {:6.1f} h at that rate",
              r.fraction, r.name, b, b * BUDGET, PERIOD_MIN / b / 60);
    }

    Rules rules = WORKBOOK_PAGE;
    rules.insert(rules.end(), WORKBOOK_TICKET.begin(), WORKBOOK_TICKET.end());
    print("\nDetection time (min) after a step to error ratio e, flat traffic:");
    std::string head;
    for (const AlertRule& r : rules) head += f(" {:>14}", r.name);
    print("  {:>7}{}", "e", head);
    for (const double e : {1.0, 0.1, 0.02, 0.01, 0.005, 0.002}) {
        std::string cells;
        for (const AlertRule& r : rules) cells += f(" {:14.1f}", detection_time_formula(r.burn, r.long_min, e));
        print("  {:7.1%}{}", e, cells);
    }

    const Incident incident{10 * MINUTES_PER_DAY + 600, 45, 0.03};
    const Timeline month = make_timeline({.incidents = {incident}});
    print("\nOne month, one 45-min incident at 3% errors: budget used {:.1%} (incident alone: {:.1%})",
          month.budget_used(), month.budget_used(incident.start, incident.end()));

    print("\nAlert strategies over 6 simulated months (12 random incidents each):");
    print("  {:34} {:>6} {:>9} {:>7} {:>13} {:>12}", "strategy", "pages", "precision", "recall", "median detect",
          "median reset");
    for (const auto& [name, s] : compare_strategies())
        print("  {:34} {:6d} {:9.0%} {:7.0%} {:10.0f} min {:9.0f} min", name, s.pages, s.precision(), s.recall(),
              middle_value(s.detect_minutes), middle_value(s.reset_minutes));
}
