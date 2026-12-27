#pragma once
/// @file
/// Tokens from scratch: JWT-style signed tokens, key rotation, refresh-token rotation with reuse
/// detection, replay guards, and the classic verifier bugs as runnable negative controls.
///
/// A signed token lets any service check "who is this and what may they do" WITHOUT a database
/// lookup: the issuer signs claims (sub, aud, iss, exp, scope), the verifier checks the signature and
/// the claims. That buys latency and availability, and it costs you revocation: a signed token is
/// valid until it expires, whatever happens to the user. Hence short-lived access tokens (minutes)
/// plus a long-lived refresh token kept on the server, replaced at every use, with reuse detection.
///
///     header.payload.signature        each part in base64url; the signature covers "header.payload"
///     HS256                           HMAC-SHA256 with a shared secret: whoever can verify can mint
///     RS256                           RSA signature: verify with the public key, mint with the
///                                     private key only (here a TOY RSA: for teaching, never real)
///     kid                             key id in the header: lets you rotate keys without a flag day
///
/// What the verifier must do (RFC 8725, JWT Best Current Practices), each point tested by the check:
/// fix the algorithm per key (the token never chooses), compare signatures in constant time, check
/// exp / nbf with a small leeway, check iss, check aud, reject unknown kids, accept a retired kid
/// only during its grace window.
///
///     ./run security/tokens

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/json.hpp"
#include "common/random.hpp"
#include "common/text.hpp"
#include "security/bigint.hpp"

namespace security {

using namespace lab;

/// The answer of a check, with the reason for the log.
struct Verdict {
    bool ok = false;
    std::string reason;
};
inline std::string repr(const Verdict& v) { return lab::repr(std::pair(v.ok, v.reason)); }

inline std::string b64url(std::string_view bytes) { return rstrip(base64(bytes, true), "="); }
/// Throws std::invalid_argument on text that is not base64url.
inline std::string unb64url(const std::string& text) {
    if (text.size() % 4 == 1) throw std::invalid_argument("base64url: one character cannot hold a byte");
    return unbase64(text + std::string((4 - text.size() % 4) % 4, '='), true);
}

// ---------------------------------------------------------------- toy RSA

/// Textbook RSA. Public key: n = p q and e. Private key: d with e d = 1 (mod (p - 1)(q - 1)). Then
/// (m^d)^e = m (mod n) for every m, so only the owner of d can make the signature s = m^d and
/// everyone can check that s^e = m. Here m is a SHA-256 digest, padded to the size of n.
///
/// FOR TEACHING ONLY: the keys come from a seeded generator that anyone can repeat, the padding only
/// has the shape of PKCS#1 v1.5, and the running time leaks the key. In production use Ed25519,
/// ECDSA P-256 or RSA-PSS from a vetted library.
class ToyRSA {
  public:
    static ToyRSA generate(int bits = 1024, int seed = 0) {
        Random rng(seed);
        const auto prime = [&](int size) {
            for (;;) {
                BigInt c = random_bits(rng, size);
                c.set_bit(size - 1);  // full size
                c.set_bit(0);         // odd
                if (!((c - 1) % E == 0) && is_probable_prime(c, rng)) return c;
            }
        };
        const BigInt p = prime(bits / 2), q = prime(bits / 2);
        return ToyRSA(p * q, inverse_mod(E, (p - 1) * (q - 1)));
    }

    std::string sign(std::string_view message) const { return pow_mod(padded(message), d_, n_).bytes(size_); }
    bool verify(std::string_view message, std::string_view signature) const {
        return signature.size() == size_ && pow_mod(BigInt::from_bytes(signature), E, n_) == padded(message);
    }
    /// What a JWKS endpoint or a configuration file publishes. Public: anyone may read it.
    std::string public_pem() const {
        return "-----BEGIN TOY RSA PUBLIC KEY-----\n" + lstrip(hex(n_.bytes(size_)), "0") +
               "\n-----END TOY RSA PUBLIC KEY-----\n";
    }

  private:
    static constexpr u64 E = 65537;

    ToyRSA(const BigInt& n, const BigInt& d) : n_(n), d_(d), size_(static_cast<std::size_t>(n.bit_length() + 7) / 8) {}
    /// The bytes 00 01 ff ff ... ff 00, then the digest: as long as n.
    BigInt padded(std::string_view message) const {
        const std::string digest = sha256(message), filler(size_ - digest.size() - 3, '\xff');
        return BigInt::from_bytes(be_bytes(1, 2) + filler + be_bytes(0, 1) + digest);
    }

    BigInt n_, d_;
    std::size_t size_;  // bytes in n
};

// ---------------------------------------------------------------- keys and rotation

/// A signing key. The KEY fixes the algorithm: a token never gets to choose it.
struct Key {
    std::string kid, alg;                  ///< alg is "HS256" (shared secret) or "RS256" (RSA key pair)
    std::string secret{};                  ///< HS256 only
    std::optional<ToyRSA> rsa{};           ///< RS256 only
    std::optional<double> verify_until{};  ///< nothing = no end date (the active key)

    static Key hs256(const std::string& kid, const std::string& secret) { return {kid, "HS256", secret}; }
    static Key rs256(const std::string& kid, const ToyRSA& rsa) { return {kid, "RS256", "", rsa}; }

    std::string sign(std::string_view message) const {
        return alg == "HS256" ? hmac(sha256, secret, message) : rsa->sign(message);
    }
    bool verify(std::string_view message, std::string_view signature) const {
        if (alg == "HS256") return constant_time_equal(hmac(sha256, secret, message), signature);
        return rsa->verify(message, signature);
    }
    /// What a careless library takes for "the key" of this kid. For RS256 that is the PUBLIC text.
    std::string material() const { return alg == "HS256" ? secret : rsa->public_pem(); }
};

/// kid -> key. One active key signs; a retired key still verifies until verify_until, which must be
/// at least the longest lifetime of a token it signed (else users get logged out).
struct KeyRing {
    Dict<std::string, Key> keys;
    std::string active;

    explicit KeyRing(const Key& first) : active(first.kid) { keys[first.kid] = first; }

    void rotate(const Key& next, double now, double grace) {
        keys[active].verify_until = now + grace;
        keys[next.kid] = next;
        active = next.kid;
    }
    /// The key for this kid, or nullptr if it is unknown or its grace window is over.
    const Key* lookup(const std::string& kid, double now) const {
        const auto it = keys.find(kid);
        if (it == keys.end()) return nullptr;
        const Key& key = it->second;
        return key.verify_until && now > *key.verify_until ? nullptr : &key;
    }
};

// ---------------------------------------------------------------- issue and verify

inline const std::string ISSUER = "https://auth.example.com";

inline Json access_claims(const std::string& sub, const std::string& aud, double now, double ttl = 900,
                          const std::string& scope = "read") {
    return Json::object({{"iss", ISSUER},
                         {"sub", sub},
                         {"aud", aud},
                         {"iat", static_cast<i64>(now)},
                         {"nbf", static_cast<i64>(now)},
                         {"exp", static_cast<i64>(now + ttl)},
                         {"scope", scope}});
}

/// "header.payload" in base64url: the bytes that a signature covers.
inline std::string signing_input(const std::string& alg, const std::string& kid, const Json& claims) {
    const Json header = Json::object({{"alg", alg}, {"kid", kid}, {"typ", "JWT"}});
    return b64url(header.canonical()) + "." + b64url(claims.canonical());
}

/// Sign the claims with the active key, or with the key `kid`.
inline std::string issue(const KeyRing& ring, const Json& claims, const std::string& kid = "") {
    const Key& key = ring.keys.at(kid.empty() ? ring.active : kid);
    const std::string message = signing_input(key.alg, key.kid, claims);
    return message + "." + b64url(key.sign(message));
}

/// The verifier you want. The order matters: nothing in the token is trusted until the signature has
/// been checked with a key and an algorithm that WE chose. Look up the kid in `ring` (active, or in
/// its grace window), require header alg == that key's alg, verify the signature, and only then read
/// iss, aud (one string or a list), exp and nbf (with `leeway` seconds). Returns the first reason to
/// reject: "malformed", "unknown or retired kid", "alg does not match the key", "bad signature",
/// "wrong issuer", "wrong audience", "expired", "not yet valid", or "ok". README section 3. Graded by
/// security_check.cpp section 2: "valid HS256/RS256 tokens verify; ...", "expired / nbf / aud / iss /
/// unknown kid each rejected ...", "pinned algorithm per kid rejects both forgeries".
inline Verdict verify(const std::string& token, const KeyRing& ring, double now, const std::string& audience,
                      const std::string& issuer = ISSUER, double leeway = 30) {
    const std::vector<std::string> part = split(token, ".");
    if (part.size() != 3) return {false, "malformed"};
    Json header;
    std::string signature;
    try {
        header = Json::parse(unb64url(part[0]));
        signature = unb64url(part[2]);
    } catch (const std::invalid_argument&) {
        return {false, "malformed"};
    }
    const Json kid = header.get("kid");
    const Key* key = kid.is_string() ? ring.lookup(kid.str(), now) : nullptr;  // OUR key ring decides which keys exist
    if (!key) return {false, "unknown or retired kid"};
    if (header.get("alg") != key->alg) return {false, "alg does not match the key"};  // the KEY decides the algorithm
    if (!key->verify(part[0] + "." + part[1], signature)) return {false, "bad signature"};  // in constant time

    const Json claims = Json::parse(unb64url(part[1]));  // only now trust the payload
    if (claims.get("iss") != issuer) return {false, "wrong issuer"};
    const Json aud = claims.get("aud");
    const Json::List audiences = aud.is_array() ? aud.items() : Json::List{aud};
    if (std::find(audiences.begin(), audiences.end(), Json(audience)) == audiences.end())
        return {false, "wrong audience"};
    if (now > claims.get("exp", 0).number() + leeway) return {false, "expired"};
    if (now + leeway < claims.get("nbf", 0).number()) return {false, "not yet valid"};
    return {true, "ok"};
}

// ---------------------------------------------------------------- the classic bugs

/// The verifier behind the JWT library bugs published in 2015, kept as a negative control: it
/// believes header.alg, uses the key material of the kid as the HMAC secret for HS256, accepts
/// alg = none, compares with ==, and checks exp but never aud or iss.
inline Verdict naive_verify(const std::string& token, const KeyRing& ring, double now) {
    const std::vector<std::string> part = split(token, ".");
    const Json header = Json::parse(unb64url(part[0])), claims = Json::parse(unb64url(part[1]));
    const std::string alg = header["alg"].str(), message = part[0] + "." + part[1], signature = unb64url(part[2]);
    bool ok = alg == "none";
    if (!ok) {
        const auto it = ring.keys.find(header["kid"].str());
        if (it == ring.keys.end()) return {false, "unknown kid"};
        const Key& key = it->second;
        if (alg == "HS256") ok = hmac(sha256, key.material(), message) == signature;
        else if (alg == "RS256" && key.rsa) ok = key.rsa->verify(message, signature);
    }
    if (!ok) return {false, "bad signature"};
    if (now > claims["exp"].number()) return {false, "expired"};
    return {true, "ok"};
}

inline std::string forge_alg_none(const Json& claims, const std::string& kid) {
    return signing_input("none", kid, claims) + ".";
}
/// Sign with HS256, using the server's PUBLIC RSA key as the HMAC secret.
inline std::string forge_key_confusion(const std::string& public_pem, const Json& claims, const std::string& kid) {
    const std::string message = signing_input("HS256", kid, claims);
    return message + "." + b64url(hmac(sha256, public_pem, message));
}

// ---------------------------------------------------------------- the timing leak of an early exit

struct Comparison {
    bool equal = false;
    int steps = 0;  ///< what a stopwatch would measure
};
/// == stops at the first difference: the more bytes are right, the longer it runs.
inline Comparison leaky_compare(std::string_view a, std::string_view b) {
    int steps = 0;
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
        ++steps;
        if (a[i] != b[i]) return {false, steps};
    }
    return {a.size() == b.size(), steps + 1};
}
/// Looks at every byte whatever happens: the number of steps depends on the length only.
inline Comparison constant_compare(std::string_view a, std::string_view b) {
    int difference = a.size() == b.size() ? 0 : 1;
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) difference |= a[i] ^ b[i];
    return {difference == 0, static_cast<int>(a.size()) + 1};
}

struct Recovered {
    std::string mac;
    int queries = 0;
};
/// Recover a secret MAC from running times alone, byte by byte: try all 256 values and keep the one
/// that takes longest to be rejected, like a lock that clicks at every right digit.
/// `oracle(candidate)` returns the steps of the comparison.
inline Recovered recover_mac_by_timing(const std::function<int(const std::string&)>& oracle, std::size_t length = 32) {
    std::string candidate(length, '\0');
    int queries = 0;
    for (char& byte : candidate) {
        char best = 0;
        int best_steps = -1;
        for (int value = 0; value < 256; ++value) {
            byte = static_cast<char>(value);
            const int steps = oracle(candidate);
            ++queries;
            if (steps > best_steps) best = byte, best_steps = steps;
        }
        byte = best;
    }
    return {candidate, queries};
}

// ---------------------------------------------------------------- refresh tokens: rotate, detect reuse

/// What the server does when a refresh token is used.
struct RefreshPolicy {
    std::string name;
    bool rotate = false;        ///< every use returns a new token and marks the old one as used
    bool detect_reuse = false;  ///< a used token that comes back revokes its whole family
};
inline const RefreshPolicy STATIC{"static", false, false}, ROTATE{"rotate", true, false},
    ROTATE_AND_DETECT{"rotate+reuse", true, true};

enum class Refresh { ok, unknown, expired, revoked, used, reuse_detected };

/// Refresh tokens kept on the server, grouped in families (one per login). With rotation, a used
/// token that comes back means that two parties hold the same family and one of them is a thief. The
/// server cannot tell which, so reuse detection revokes the family.
class RefreshTokenService {
  public:
    explicit RefreshTokenService(const RefreshPolicy& policy = ROTATE_AND_DETECT, int seed = 0,
                                 double family_ttl = 30 * 86400.0)
        : policy_(policy), family_ttl_(family_ttl), rng_(seed) {}

    std::string login(const std::string& user, double now) {
        const std::string family = f("fam_{:016x}", rng_.getrandbits(64));
        families_[family] = {user, now + family_ttl_, false};
        return new_token(family);
    }

    struct Result {
        Refresh status = Refresh::unknown;
        std::string token{};  ///< the token to use next time, when status is ok
    };
    Result refresh(const std::string& token, double now) {
        const auto it = tokens_.find(token);
        if (it == tokens_.end()) return {Refresh::unknown};
        Family& family = families_.at(it->second.family);
        if (family.revoked) return {Refresh::revoked};
        if (now > family.expires) return {Refresh::expired};
        if (it->second.used) {
            if (!policy_.detect_reuse) return {Refresh::used};
            family.revoked = true;  // everyone in this family is logged out
            return {Refresh::reuse_detected};
        }
        if (!policy_.rotate) return {Refresh::ok, token};
        it->second.used = true;
        return {Refresh::ok, new_token(it->second.family)};
    }

  private:
    struct Token {
        std::string family;
        bool used = false;
    };
    struct Family {
        std::string user;
        double expires = 0;
        bool revoked = false;
    };
    std::string new_token(const std::string& family) {
        const u64 low = rng_.getrandbits(64), high = rng_.getrandbits(64);
        const std::string token = f("rt_{:016x}{:016x}", high, low);
        tokens_[token] = {family, false};
        return token;
    }

    RefreshPolicy policy_;
    double family_ttl_;
    Random rng_;
    std::unordered_map<std::string, Token> tokens_;
    std::unordered_map<std::string, Family> families_;
};

/// A thief copies the victim's refresh token at a random moment of the working day and refreshes
/// every `interval` seconds around the clock. The victim refreshes every `interval` while online
/// (09:00-17:00) and logs in again when a refresh fails. Returns the hours of attacker access.
inline double theft_simulation(const RefreshPolicy& policy, int seed, double interval = 900, double access_ttl = 900,
                               double horizon = 7 * 86400.0) {
    constexpr double hour = 3600, day = 24 * hour;
    Random rng(seed);
    RefreshTokenService service(policy, seed);
    std::string victim_token = service.login("victim", 9 * hour);
    const double theft = 9 * hour + rng.uniform(0, 8 * hour);
    const auto online = [&](double t) { return 9 * hour <= std::fmod(t, day) && std::fmod(t, day) < 17 * hour; };

    double t = 9 * hour + interval;
    for (; t < theft; t += interval) victim_token = service.refresh(victim_token, t).token;  // before the theft
    std::optional<std::string> thief_token = victim_token;
    const double phase = t - theft;         // the victim's next refresh is at t
    const double lag = rng.uniform(0, 60);  // the thief starts within a minute
    enum Who { thief, victim };
    std::vector<std::pair<double, Who>> events;
    for (int k = 0; k < static_cast<int>(horizon / interval) + 2; ++k) {
        events.emplace_back(theft + lag + k * interval, thief);
        events.emplace_back(theft + phase + k * interval, victim);
    }
    std::sort(events.begin(), events.end());

    const double end = theft + horizon;
    double access_until = theft + access_ttl, access = 0, last = theft;
    for (const auto& [when, who] : events) {
        if (when > end) break;
        if (who == victim) {
            if (!online(when)) continue;
            const auto [status, next] = service.refresh(victim_token, when);
            victim_token = status == Refresh::ok ? next : service.login("victim", when);
        } else if (thief_token) {
            const auto [status, next] = service.refresh(*thief_token, when);
            access += std::max(0.0, std::min(access_until, when) - last);
            last = when;
            if (status == Refresh::ok) thief_token = next, access_until = when + access_ttl;
            else thief_token.reset();
        }
    }
    access += std::max(0.0, std::min(access_until, end) - last);
    return access / hour;
}

/// A client gets a new token every `ttl` seconds; a revocation at time r leaves the current one usable
/// until it expires. Returns the mean remaining lifetime over all revocation times.
inline double revocation_exposure(double ttl, const std::vector<double>& revoke_times) {
    double sum = 0;
    for (const double r : revoke_times) sum += ttl - std::fmod(r, ttl);
    return sum / static_cast<double>(revoke_times.size());
}

// ---------------------------------------------------------------- replay protection

/// Accept a signed request once: |now - ts| <= window AND the nonce was never seen. A nonce must be
/// remembered as long as its timestamp would still pass, that is until ts + window: one window for an
/// honest clock, two for a timestamp that lies a full window in the future. So the memory is at most
/// (request rate) x 2 x window.
class ReplayGuard {
  public:
    explicit ReplayGuard(double window = 300) : window_(window) {}

    Verdict accept(const std::string& nonce, double ts, double now) {
        while (!by_age_.empty() && by_age_.top().first < now - window_) {
            seen_.erase(by_age_.top().second);
            by_age_.pop();
        }
        if (std::fabs(now - ts) > window_) return {false, "stale"};
        if (seen_.count(nonce)) return {false, "replay"};
        seen_[nonce] = ts;
        by_age_.emplace(std::max(ts, now), nonce);
        peak = std::max(peak, seen_.size());
        return {true, "ok"};
    }
    std::size_t peak = 0;  ///< most nonces held at once

  private:
    using Entry = std::pair<double, std::string>;
    double window_;
    std::unordered_map<std::string, double> seen_;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<>> by_age_;  // oldest on top
};

}  // namespace security
