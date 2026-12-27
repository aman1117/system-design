/// Three small experiments with the balancers of lb.hpp: how smooth weighted round robin spreads
/// its picks, who notices a loaded backend, and how even and stable a Maglev table is.
///
///     ./run networking/lb
#include "networking/lb.hpp"

#include <memory>

#include "common/text.hpp"

using namespace networking;

int main() {
    print("Smooth weighted round robin, weights a=5 b=1 c=1, 7,000 picks:");
    WeightedRoundRobin wrr({5, 1, 1});
    std::vector<std::string> first;
    std::vector<int> counts(3, 0);
    for (int k = 0; k < 7000; ++k) {
        const int i = wrr.pick();
        ++counts[i];
        if (k < 14) first.push_back(std::string(1, "abc"[i]));
    }
    print("  first 14 picks: {}   counts: {}", join(first, " "), counts);

    print("\nBackend 0 is slow and holds 8 in-flight requests; the other four hold 1 each.");
    print("Share of the next 1,000 requests each algorithm sends to backend 0:");
    std::vector<std::unique_ptr<Balancer>> balancers;
    balancers.push_back(std::make_unique<RoundRobin>(5, 1));
    balancers.push_back(std::make_unique<RandomChoice>(5, 1));
    balancers.push_back(std::make_unique<LeastOutstanding>(5, 1));
    balancers.push_back(std::make_unique<PowerOfTwoChoices>(5, 1));
    for (const auto& lb : balancers) {
        lb->outstanding = {8, 1, 1, 1, 1};
        int to_slow = 0;
        for (int k = 0; k < 1000; ++k) to_slow += lb->pick() == 0;
        print("  {:18} {:5.1f}%", lb->name, to_slow / 10.0);
    }

    std::vector<std::string> names = numbered("backend-", 10);
    const std::vector<int> table = maglev_table(names, 4099);
    std::vector<int> entries(10, 0);
    for (const int owner : table) ++entries[owner];
    const auto [fewest, most] = std::minmax_element(entries.begin(), entries.end());
    print("\nMaglev table, 10 backends, M = 4,099: entries per backend {}..{}", *fewest, *most);

    names.pop_back();
    const std::vector<int> smaller = maglev_table(names, 4099);
    const int survivors = 4099 - entries[9];
    int moved = 0;
    for (std::size_t slot = 0; slot < table.size(); ++slot) moved += table[slot] != 9 && table[slot] != smaller[slot];
    print("  remove backend-9: {} of {} surviving entries changed owner ({:.2f}%); a mod-N table would move ~90%",
          moved, survivors, 100.0 * moved / survivors);
}
