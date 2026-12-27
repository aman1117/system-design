/// Count the interleavings that leave the cache permanently stale, for every protocol of races.hpp;
/// then show one bad schedule of plain cache-aside, and the same schedule with leases.
///
///     ./run caching/races
#include "caching/races.hpp"

using namespace caching;

int main() {
    print("Exhaustive interleavings: how many leave the cache permanently stale?\n");
    std::string head = f("  {:14}", "protocol");
    for (const auto& [readers, writers] : CONFIGS) head += f("{:>16}", f("{}R+{}W", readers, writers));
    print("{}", head);
    for (const Protocol protocol : PROTOCOLS) {
        std::string row = f("  {:14}", to_string(protocol));
        for (const auto& [readers, writers] : CONFIGS) {
            const Exploration e = explore(protocol, readers, writers);
            row += f("{:>6,d} / {:<7,d}", e.stale, e.interleavings);
        }
        print("{}", row);
    }

    print("\nA bad schedule for plain cache-aside (1 reader, 1 writer):");
    for (const std::string& line : explore(Protocol::Aside).example) print("    {}", line);
    print("\nThe same schedule with leases:");
    for (const std::string& line : run_schedule(Protocol::Lease, 1, 1, {0, 0, 1, 1, 0}).log) print("    {}", line);
}
