/// Nines per stripe for replication, Reed-Solomon and LRC, what a correlated failure does to them,
/// and what spreading a stripe over availability zones costs (durability.hpp has the formulas).
///
///     ./run blob_storage/durability
#include "blob_storage/durability.hpp"

using namespace blob_storage;

int main() {
    const double afr = 0.02, disk_tb = 20.0;
    print("Disk AFR {:.0%}, {:.0f} TB disks, rebuild from 100 helpers at 50 MB/s each, 30 min to detect", afr, disk_tb);
    print("  {:<16}{:>9}{:>10}{:>8}{:>14}{:>12}{:>7}", "scheme", "overhead", "tolerates", "MTTR h", "MTTDL years",
          "P(loss)/yr", "nines");
    for (const Scheme& s : standard_schemes()) {
        const double mttr = mttr_hours(disk_tb, s), m = mttdl(s, afr, mttr), p = annual_loss(m);
        print("  {:<16}{:>8.2f}x{:>10}{:>8.1f}{:>14.3g}{:>12.2e}{:>7.1f}", s.name, s.overhead(), s.tolerated(), mttr,
              m / HOURS_PER_YEAR, p, nines(p));
    }
    print("\nSame MTTR (2 h) for everyone, to isolate the code itself:");
    for (const Scheme& s : standard_schemes())
        print("  {:<16} {:5.1f} nines per stripe-year", s.name, nines(annual_loss(mttdl(s, afr, 2.0))));
    print("\n3x replication, nines vs MTTR:");
    for (const int h : {1, 6, 24, 72, 168})
        print("  MTTR {:>4} h: {:5.1f} nines", h, nines(annual_loss(mttdl(replication(3), afr, h))));
    print("\nCorrelated failure: 1% of a 1,000-node cluster dies at once, 3 replicas, 10 million stripes");
    for (const char* placement : {"random", "copyset"})
        print("  {:<8} P(lose some stripe) = {:.4f}", placement,
              simultaneous_loss_prob(1000, 3, 10, 10'000'000, placement));

    print("\nSpreading a stripe over 3 availability zones (evenly; cross-AZ at $0.02/GB):");
    print("  {:<16}{:>9}{:>7}{:>15}{:>12}{:>9}{:>9}", "scheme", "overhead", "per AZ", "after AZ loss", "repair x-AZ",
          "degraded", "GET x-AZ");
    struct Row {
        const char* name;
        int k, m;
    };
    for (const auto& [name, k, m] : {Row{"3x replication", 1, 2},
                                     {"RS(4,2)", 4, 2},
                                     {"RS(6,3)", 6, 3},
                                     {"RS(10,4)", 10, 4},
                                     {"RS(10,5)", 10, 5},
                                     {"RS(6,6)", 6, 6}}) {
        const int extra = az_extra_failures(k, m, 3);
        const std::string after = extra < 0 ? "LOSES DATA" : f("+{} losses", extra);
        const std::string repair = (k + m) % 3 == 0 ? f("{}", cross_az_repair_reads(k, m, 3)) : "-";
        // Without the data there is nothing to decode, so a degraded read has no cost to show.
        const std::string degraded = extra < 0 ? "-" : f("{:.2f}x", degraded_read_amplification(k, 3));
        print("  {:<16}{:>8.2f}x{:>7}{:>15}{:>12}{:>9}{:>9.0%}", name, static_cast<double>(k + m) / k, az_cap(k + m, 3),
              after, repair, degraded, cross_az_read_fraction(k, 3));
    }
    const double tb = disk_tb * cross_az_repair_reads(6, 3, 3);
    print("  one dead {:.0f} TB disk under RS(6,3) over 3 AZs: {:.0f} TB read across AZs = ${:,.0f}", disk_tb, tb,
          tb * 1000 * 0.02);
}
