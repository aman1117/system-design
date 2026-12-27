/// The linearizability checker (linearizability.hpp) on hand-made histories: it rejects five classic
/// anomalies and says which operation cannot be placed, accepts two legal histories that look odd,
/// and agrees with the brute-force definition on random ones.
///
///     ./run consensus/linearizability
#include "consensus/linearizability.hpp"

using namespace consensus;

int main() {
    print("Known non-linearizable histories (the checker must reject them):");
    for (const auto& [name, ops] : known_bad_histories()) {
        const Verdict v = check_history(ops);
        print("  {}  {}\n      {}", v.ok ? "ACCEPTED?!" : "rejected", name, v.explanation);
    }
    print("\nKnown linearizable histories (the checker must accept them):");
    for (const auto& [name, ops] : known_good_histories()) {
        const Verdict v = check_history(ops);
        print("  {}  {}  ({} states)", v.ok ? "accepted" : "REJECTED?!", name, v.states_explored);
    }
    Random rng(1);
    int agree = 0;
    for (int i = 0; i < 500; ++i) {
        const std::vector<Op> h = random_history(rng);
        agree += check_history(h).ok == brute_force(h);
    }
    print("\nChecker vs brute force on 500 random 6-op histories: {}/500 agree", agree);
}
