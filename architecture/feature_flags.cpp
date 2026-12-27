/// Feature flags in five experiments, each with its broken variant next to it (feature_flags.hpp
/// explains the code):
///   1. is the hash uniform?          2. does raising a rollout ever take the feature away?
///   3. are two flags independent?    4. a fleet through a bad push, an outage and a kill switch
///   5. how long until every client has the kill switch: poll, push, or both
///
///     ./run architecture/feature_flags
#include "architecture/feature_flags.hpp"

#include "common/text.hpp"

using namespace architecture;

int main() {
    print("1. Bucketing: 100,000 users into 100 bins (expected 1,000 each)");
    const auto uniformity = [](const std::string& name, BucketFn fn) {
        const std::vector<int> counts = bucket_counts(fn, 100'000);
        const auto [low, high] = std::minmax_element(counts.begin(), counts.end());
        print("   {:18} min/max per bin {:5d}/{:5d}, chi-square {:10.1f} (critical at p=0.001: {:.1f})", name, *low, *high, chi_square(counts), chi2_critical(99));
    };
    uniformity("sha256(salt.user)", bucket);
    uniformity("sum of characters", sum_of_chars_bucket);

    print("\n2. Staged rollout 1% -> 5% -> 20% -> 50% -> 100%, 50,000 users");
    for (const bool reroll : {false, true}) {
        const std::vector<Cohort> stages = rollout_cohorts({1, 5, 20, 50, 100}, 50'000, reroll);
        std::vector<std::string> sizes;
        for (const Cohort& c : stages) sizes.push_back(f("{:,}", c.size()));
        print("   {:19}: cohort sizes {}; users removed at each raise {}", reroll ? "re-rolled per stage" : "fixed bucket", join(sizes, "/"), removed_between_stages(stages));
    }

    print("\n3. Two independent 10% experiments, 50,000 users: P(in B | in A) should be 10%");
    const auto independence = [](const std::string& name, BucketFn fn) {
        const CohortOverlap same = cohort_overlap(0.10, 0.10, 50'000, fn), larger = cohort_overlap(0.10, 0.20, 50'000, fn);
        print("   {:13}: B at 10%: P(B|A) {:6.1%}, phi {:+.3f};  B at 20%: P(B|A) {:6.1%}, phi {:+.3f}", name, same.b_given_a, same.phi, larger.b_given_a, larger.phi);
    };
    independence("per-flag salt", bucket);
    independence("no salt", unsalted_bucket);

    print("\n4. Fleet of 20 clients through a bad push, an outage + restart, a kill switch");
    const auto survive = [](const std::string& name, const FleetStats& s) {
        print("   {:11}: {:,} requests, {:,} errors, {:,} served by the bad push, {:,} by compiled-in defaults, {} bad polls rejected, "
              "kill switch on every client {:.0f} min after publish",
              name, s.requests, s.errors, s.invalid, s.defaults, s.rejected, s.kill_latency);
    };
    survive("FlagClient", run_fleet<FlagClient>());
    survive("NaiveClient", run_fleet<NaiveClient>());

    print("\n5. Time for a kill switch to reach 10,000 clients (s)");
    for (const char* mode : {"poll", "push", "push+poll"}) {
        std::vector<double> d = propagation_delays(10'000, mode, 30, 1);
        std::sort(d.begin(), d.end());
        print("   {:9} (poll every 30 s): p50 {:6.2f}  p99 {:6.2f}  max {:6.2f}", mode, d[4999], d[9899], d.back());
    }
    print("   poll load: 1,000,000 clients / 30 s = {:,.0f} requests/s on the config service", 1e6 / 30);
}
