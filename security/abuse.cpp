/// Check passwords against a breach corpus without sending them, then attack a login form through six
/// sets of defences with a small and a large botnet. The logic is in abuse.hpp.
///
///     ./run security/abuse
#include "security/abuse.hpp"

#include "common/stats.hpp"

using namespace security;

int main() {
    std::vector<std::string> corpus;
    for (int i = 0; i < 200'000; ++i) corpus.push_back(f("pw{}", i));
    PwnedRangeServer server(corpus, 3);
    const std::vector<int> sizes = server.bucket_sizes();
    const auto [smallest, largest] = std::minmax_element(sizes.begin(), sizes.end());
    print("1. k-anonymity range queries (200,000 hashes, 3-hex prefixes = 4,096 buckets)");
    print("   bucket size min {}  mean {:.1f}  max {}", *smallest, average(sizes), *largest);
    const bool known = is_breached("pw123", server), unknown = is_breached("tr0ub4dor&3x", server);
    print("   is 'pw123' breached? {}  is 'tr0ub4dor&3x' breached? {}", known, unknown);
    print("   what the server saw: {}", server.seen_queries);
    print("   with ~1e9 hashes and 5-hex prefixes: ~{:.0f} per bucket", expected_bucket_size(1e9));

    print("\n2. Credential stuffing: 60,000 leaked pairs in 6 h against 50,000 accounts");
    for (const int ips : {100, 20'000}) {
        print("   botnet of {:,} IPs", ips);
        print("   {:24}compromised  reached hash  legit blocked  legit challenged  forced resets", "defences");
        for (const auto& [name, defences] : LAYERS) {
            const AttackReport r = credential_stuffing(defences, ips);
            print("   {:24}{:11}  {:12,}  {:13}  {:16}  {:13}", name, r.compromised, r.hash_computations,
                  r.legit_blocked, r.legit_challenged, r.forced_resets);
        }
    }
}
