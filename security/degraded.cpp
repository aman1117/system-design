/// Outages of the JWKS endpoint, the authorization service, the KMS and the certificate authority, with
/// and without a cache in front, and the staleness each cache costs. The logic is in degraded.hpp.
///
///     ./run security/degraded
#include "security/degraded.hpp"

#include "common/text.hpp"

using namespace security;

int main() {
    print("1. IdP JWKS endpoint down for 6 hours (a verifier at 0.05 requests/s, 1% forgeries)");
    struct Policy {
        std::string name;
        double ttl, stale;
        bool fail_open;
    };
    for (const auto& [name, ttl, stale, fail_open] :
         {Policy{"no cache, fail closed", 0, 0, false}, Policy{"no cache, fail OPEN", 0, 0, true},
          Policy{"TTL 1 h, fail closed", 3600, 0, false},
          Policy{"TTL 1 h + stale-if-error 24 h", 3600, 86400, false}}) {
        const VerifierReport r = verifier_outage(ttl, stale, fail_open, 6 * 3600);
        print("   {:31s} legit rejected {:4d}/{:4d} in the outage, forged accepted {}, served stale {}", name,
              r.rejected_legit, r.legit_in_outage, r.forged_accepted, r.served_stale);
    }

    print("\n2. The price: how long a revoked permission is still honoured (worst of 300)");
    for (const auto& [ttl, stale] : {std::pair{60.0, 0.0}, {60.0, 3600.0}})
        print("   TTL {:.0f} s, stale {:.0f} s: source up {:5.0f} s, source down {:5.0f} s (bound {:.0f})", ttl, stale,
              revocation_staleness(ttl, stale, false), revocation_staleness(ttl, stale, true), ttl + stale);

    print("\n3. JWKS rotation, verifier cache 1 h, tokens live 1 h: rejected valid tokens");
    struct Plan {
        double lead, remove_after;
        bool refetch;
    };
    for (const auto& [lead, remove_after, refetch] :
         {Plan{0, 7200, false}, Plan{0, 7200, true}, Plan{3600, 7200, false}, Plan{3600, 600, false}})
        print("   sign with k2 after {:3.0f} min, unpublish k1 {:3.0f} min later, refetch on unknown kid {:5s}: {}",
              lead / 60, remove_after / 60, refetch, key_rollover(3600, lead, remove_after, 3600, refetch));

    print("\n4. KMS down 4 hours; DEK cache in front (5 reads/s over 2,000 Zipf objects)");
    for (const auto& [ttl, stale] : {std::pair{300.0, 0.0}, {3600.0, 0.0}, {300.0, 6 * 3600.0}}) {
        const KmsReport r = kms_outage(ttl, stale);
        print("   DEK TTL {:3.0f} min, stale {:.0f} h: {:6.1%} of {:,} reads served", ttl / 60, stale / 3600,
              static_cast<double>(r.served) / r.reads, r.reads);
    }

    print("\n5. CA outage vs certificate lifetime (renew at 50% of lifetime): fleet expired");
    for (const double lifetime : {1.0, 24.0, 24.0 * 90}) {
        std::vector<std::string> cells;
        for (const double outage : {0.25, 0.75, 6.0, 18.0, 72.0})
            cells.push_back(f("{:g} h: {:.1%}", outage, cert_expiry_fraction(outage, lifetime)));
        print("   lifetime {:6g} h -> {}", lifetime, join(cells, ", "));
    }
}
