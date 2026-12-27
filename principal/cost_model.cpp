/// Three monthly bills, the break-even of a commitment, tiered egress, and build vs buy
/// (cost_model.hpp). Prices are approximate and illustrative.
///
///     ./run principal/cost_model
#include "principal/cost_model.hpp"

#include "common/stats.hpp"
#include "common/text.hpp"

using namespace principal;

void print_bills() {
    print("Monthly cost of three sample architectures");
    print("(approximate 2024 us-east-1 list prices, illustrative; re-check current pricing)\n");
    std::string header = f("{:15} {:12}", "architecture", "commitment");
    for (const std::string& c : CATEGORIES) header += f("{:>11}", c);
    print("{}{:>11}  top line", header, "total");
    print("{}", repeat("-", static_cast<int>(header.size()) + 26));
    for (const Architecture& a : sample_architectures()) {
        for (const Commitment& c : {ON_DEMAND, RESERVED_3Y}) {
            const Bill bill = monthly_bill(a, c);
            const auto top = std::max_element(bill.begin(), bill.end());
            std::string row = f("{:15} {:12}", a.name, c.name);
            for (const double x : bill) row += f("{:>11}", usd(x));
            print("{}{:>11}  {} {:.0f}%", row, usd(total(bill)), CATEGORIES[top - bill.begin()],
                  100 * *top / total(bill));
        }
        print("{:15} note: {}", "", a.note);
    }
}

int main() {
    print_bills();

    print("\nCommitment break-even utilization (commit if the slot is needed more than this):");
    for (const Commitment& c : {RESERVED_1Y, RESERVED_3Y})
        print("  {}: {:.0f}% of hours", c.name, 100 * commitment_breakeven(c));

    const double pb = 1'000'000;
    print("\nEgress for 1 PB/month: internet {}, CDN {}, a flat first-tier price would say {}",
          usd(tiered_cost(pb, INTERNET_EGRESS_TIERS)), usd(tiered_cost(pb, CDN_EGRESS_TIERS)), usd(pb * 0.09));

    BuildOrBuy choice{.build_eng_years = 3, .run_fte = 1.5, .build_infra_month = 8'000, .buy_month = 45'000};
    const CostCurves waits = build_vs_buy(choice, 60);
    print(
        "\nBuild vs buy (3 engineer-years to build with a team of 3, then 1.5 FTE + $8k/mo infra, vs a $45k/mo "
        "vendor):");
    for (int m = 12; m <= 60; m += 12)
        print("  month {:2d}: build {:>11}   buy {:>11}", m, usd(waits.build[m - 1]), usd(waits.buy[m - 1]));
    print("  break-even month: {}", *waits.breakeven);
    choice.vendor_during_build = true;
    const int month = *build_vs_buy(choice, 240).breakeven;
    print("  ... if you also pay the vendor while building (12 months): break-even month {} ({:.1f} years)", month,
          month / 12.0);
}
