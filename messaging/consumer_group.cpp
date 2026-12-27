/// Consumer groups (consumer_group.hpp) at work: three assignors compared, delivery semantics when
/// consumers crash, and lag as a function of the group size.
///
///     ./run messaging/consumer_group
#include "messaging/consumer_group.hpp"

using namespace messaging;

int main() {
    Partitions tps = partitions_of("orders", 6);
    for (const TopicPartition& tp : partitions_of("payments", 6)) tps.push_back(tp);
    print("12 partitions (2 topics x 6) over 5 consumers:");
    for (const auto& [name, assign] : assignors()) {
        std::vector<std::size_t> sizes;
        for (const auto& [member, parts] : assign({"c0", "c1", "c2", "c3", "c4"}, tps, {}))
            sizes.push_back(parts.size());
        print("  {:10}: partitions per member {}", name, sizes);
    }

    print("\nMembership changes with 24 partitions, partitions that changed owner:");
    tps = partitions_of("t", 24);
    for (const auto& [name, assign] : assignors()) {
        const Members four = {"c0", "c1", "c2", "c3"}, five = {"c0", "c1", "c2", "c3", "c4"},
                      without_c1 = {"c0", "c2", "c3", "c4"};
        const Assignment before = assign(four, tps, {}), joined = assign(five, tps, before),
                         left = assign(without_c1, tps, joined);
        print("  {:10}: c4 joins -> {:2} moved, c1 leaves -> {:2} moved (minimum possible: {} and {})", name,
              moved(before, joined), moved(joined, left), min_moves_bruteforce(five, tps, before),
              min_moves_bruteforce(without_c1, tps, joined));
    }

    print("\nAt-least-once vs at-most-once, 2,000 messages, 6 partitions, 3 consumers, crashes:");
    for (const Semantics mode : {Semantics::AtLeastOnce, Semantics::AtMostOnce}) {
        const Consumption r = simulate_consumption({.commit_every = 10, .mode = mode, .seed = 3});
        print("  {:13}: {} crashes, {} rebalances, lost {}, duplicates {}, per-key order ok: {}", name(mode), r.crashes,
              r.rebalances, r.lost, r.duplicates, per_key_order_violations(r.processed) == 0);
    }

    print("\nConsumer lag after 60 s, 12 partitions x 1,000 msg/s, 2,500 msg/s per consumer:");
    for (const int c : {3, 4, 5, 6, 12, 16})
        print("  {:2} consumers: lag {:9,.0f} messages", c, simulate_lag(c).lag.back());
}
