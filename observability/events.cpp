/// Two ways to keep 5% of 60,000 request events (events.hpp). Only one of them still finds the
/// customer whose requests fail.
///
///     ./run observability/events
#include "observability/events.hpp"

#include "common/text.hpp"

using namespace observability;

int main() {
    const std::vector<Event> events = make_events();
    const std::size_t errors = failures(events).size();
    double bytes = 0;
    for (const Event& e : events) bytes += static_cast<double>(event_bytes(e));
    const auto n = static_cast<double>(events.size());
    print("{:,} request events, {} errors, ~{:.0f} bytes each as JSON", events.size(), errors, bytes / n);

    const Dict<std::string, std::vector<Event>> policies = {{"uniform 1/20", uniform_sample(events, 20)},
                                                            {"dynamic (200/key)", dynamic_sample(events, 200)}};
    for (const auto& [name, kept] : policies) {
        const std::vector<Event> kept_errors = failures(kept);
        print("  {:17} keeps {:5d} events ({:5.1%}), {:3d}/{} errors; est. total {:,.0f}, est. errors {:,.0f}", name,
              kept.size(), static_cast<double>(kept.size()) / n, kept_errors.size(), errors, total_weight(kept),
              total_weight(kept_errors));
        std::vector<std::string> top;
        for (const Suspect& s : find_needle(kept))
            if (top.size() < 3) top.push_back(f("{}={} (lift {:.0f}x)", s.field, s.value, s.lift));
        print("  {:17} top suspects: {}", "", join(top, ", "));
    }
}
