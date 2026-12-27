/// One check step by step, one Expand, what nested groups cost, and the new-enemy problem in numbers.
/// The logic is in zanzibar.hpp; ./run security/zanzibar_visual shows the same walk in stages.
///
///     ./run security/zanzibar
#include "security/zanzibar.hpp"

using namespace security;

int main() {
    TupleStore store;
    store.write({"doc:readme#parent@folder:handbook", "folder:handbook#viewer@group:eng#member",
                 "group:eng#member@group:sre#member", "group:sre#member@user:carol", "doc:readme#owner@user:alice"});
    Zanzibar z(DOCS_CONFIG, store);
    std::vector<std::string> lines;
    z.trace = [&](int depth, const std::string& text) { lines.push_back("   " + repeat("  ", depth) + text); };
    print("1. check(doc:readme#viewer, user:carol)");
    const bool allowed = z.check("doc:readme", "viewer", "user:carol");
    print("   -> {} ({} dispatches)\n{}", allowed, z.dispatches, join(lines, "\n"));
    print("\n2. expand(doc:readme#viewer): {}", z.expand("doc:readme", "viewer"));
    const Users users = z.expand_users("doc:readme", "viewer");
    print("   effective users: {}", std::vector<std::string>(users.begin(), users.end()));

    print("\n3. Fan-out vs nesting depth (fanout 3): dispatches per check, one user, 50 docs");
    print("   depth  groups  no-cache  outsider  cache(mean of 50)  cache(warm)  leopard  chain");
    for (int depth = 1, groups = 4, level = 3; depth <= 6; ++depth, groups += level *= 3) {
        const FanoutResult r = fanout_experiment(depth);
        print("   {:5}  {:6}  {:8.0f}  {:8.0f}  {:17.1f}  {:11.1f}  {:7.0f}  {:5}", depth, groups, r.no_cache.member,
              r.no_cache.outsider, r.cache.member, r.cache.warm, r.leopard, r.no_cache.chain);
    }

    print("\n4. New-enemy problem: 2,000 trials, replica lag mean 200 ms");
    for (const bool zookies : {false, true}) {
        const NewEnemyResult r = new_enemy_simulation(2000, 200, zookies, 1);
        print(
            "   zookies={:5s}  Bob sees new content in {:5.1f}%  waited for replica {:5.1f}%  mean extra latency "
            "{:6.1f} ms",
            zookies, 100 * r.violation_rate, 100 * r.waited_rate, r.mean_extra_ms);
    }
}
