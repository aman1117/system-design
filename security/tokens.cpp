/// Tokens step by step: verify a token, rotate the key, forge an admin token against a naive verifier,
/// and measure what a stolen refresh token is worth. The logic is in tokens.hpp.
///
///     ./run security/tokens
#include "security/tokens.hpp"

using namespace security;

int main() {
    const double now = 1'700'000'000.0;
    KeyRing ring(Key::hs256("k1", "k1-secret-0123456789abcdef"));
    const std::string token = issue(ring, access_claims("alice", "billing", now));
    print("1. A token (HS256):\n   {}...", token.substr(0, 70));
    print("   verify {:15}: {}", "valid", verify(token, ring, now, "billing"));
    print("   verify {:15}: {}", "wrong audience", verify(token, ring, now, "admin"));
    print("   verify {:15}: {}", "expired", verify(token, ring, now + 3600, "billing"));

    print("\n2. Rotation with a 1-hour grace window");
    ring.rotate(Key::hs256("k2", "k2-secret-fedcba9876543210"), now, 3600);
    print("   old-kid token, 10 min later: {}", verify(token, ring, now + 600, "billing"));
    print("   old-kid token, 2 h later:    {}", verify(token, ring, now + 7200, "billing"));

    const ToyRSA rsa = ToyRSA::generate(1024, 7);
    const KeyRing rsa_ring(Key::rs256("rs1", rsa));
    const Json evil = access_claims("mallory", "billing", now, 900, "admin");
    print("\n3. Forgeries against an RS256 service");
    const auto attack = [&](const std::string& name, const std::string& forged) {
        print("   {:22} naive: {}  ours: {}", name, naive_verify(forged, rsa_ring, now),
              verify(forged, rsa_ring, now, "billing"));
    };
    attack("alg=none", forge_alg_none(evil, "rs1"));
    attack("HS256 with public key", forge_key_confusion(rsa.public_pem(), evil, "rs1"));

    print("\n4. A stolen refresh token: hours of attacker access over 7 days (200 seeds)");
    for (const RefreshPolicy& policy : {STATIC, ROTATE, ROTATE_AND_DETECT}) {
        double sum = 0, worst = 0;
        for (int seed = 0; seed < 200; ++seed) {
            const double hours = theft_simulation(policy, seed);
            sum += hours, worst = std::max(worst, hours);
        }
        print("   {:13} mean {:6.1f} h   max {:6.1f} h", policy.name, sum / 200, worst);
    }
}
