/// Sign in through a company's identity provider, attack two implementations of the endpoint that
/// receives the answer, and follow a year of people leaving. The logic is in federation.hpp.
///
///     ./run security/federation
#include "security/federation.hpp"

using namespace security;

int main() {
    DemoWorld world;
    ServiceProvider& sp = world.sp;
    const double now = 1'700'000'000.0;
    print("1. Home-realm discovery from verified domains");
    for (const std::string email : {"ceo@acme.com", "eve@mallory.io", "x@unknown.org"})
        print("   {:16s} -> {}", email, sp.discover(email).value_or("None"));

    // The naive ACS returns (reason, account), the safe one (ok, reason) or everything.
    const auto naive = [&](const Response& r) {
        const SsoResult result = naive_acs(sp, r, now);
        return repr(std::pair(result.reason, result.account));
    };
    const auto brief = [](const SsoResult& r) { return repr(std::pair(r.ok, r.reason)); };

    print("\n2. A legitimate SP-initiated login, then four attacks");
    const Response ceo = world.respond(world.acme, "acme", "ceo-browser", "u-ceo", "ceo@acme.com", "admins", now);
    print("   ceo login:           {}", sp.acs(ceo, now, "ceo-browser"));
    const Response mine =
        world.respond(world.acme, "acme", "mallory-browser", "u-mallory", "mallory@acme.com", "staff", now);
    const Response evil = wrap_attack(mine, "u-ceo", "ceo@acme.com", {"admins"});
    print("   signature wrapping: naive {} | safe {}", naive(evil), brief(sp.acs(evil, now, "mallory-browser")));
    const Response cross =
        world.respond(world.mallory, "mallory-inc", "mallory-browser", "u-x", "ceo@acme.com", "admins", now);
    print("   other tenant's IdP: naive {} | safe {}", naive(cross), sp.acs(cross, now, "mallory-browser"));
    print("   replay of the ceo response: safe {}", brief(sp.acs(ceo, now + 5, "ceo-browser")));
    const Response own =
        world.respond(world.acme, "acme", "mallory-browser", "u-mallory", "mallory@acme.com", "staff", now);
    print("   login CSRF (mallory's own response auto-posted from the CEO's browser): naive {} | safe {}", naive(own),
          brief(sp.acs(own, now, "ceo-browser")));

    print("\n3. One year, 1,000 employees, 15% attrition: JIT vs SCIM (mean of 10 seeds)");
    for (const auto& [name, mode] : {std::pair{"jit", Provisioning::jit}, {"scim", Provisioning::scim}}) {
        LifecycleReport sum;
        double worst = 0;
        for (int seed = 0; seed < 10; ++seed) {
            const LifecycleReport r = lifecycle_simulation(mode, seed);
            sum.leavers += r.leavers, sum.orphans += r.orphans, sum.over_1h += r.over_1h, sum.via_token += r.via_token,
                sum.mean_h += r.mean_h;
            worst = std::max(worst, r.max_h);
        }
        print(
            "   {:4s}: {:.0f} leavers with accounts, {:.0f} orphaned, {:.0f} still able to get in 1 h after leaving "
            "({:.0f} via API tokens); mean {:.1f} h, worst {:.1f} h",
            name, sum.leavers / 10, sum.orphans / 10, sum.over_1h / 10, sum.via_token / 10, sum.mean_h / 10, worst);
    }
}
