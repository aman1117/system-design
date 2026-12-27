#pragma once
/// @file
/// When the security plane fails: what each request does while the identity provider, its JWKS endpoint,
/// the authorization service, the KMS or the certificate authority is down, and how a cache with
/// BOUNDED staleness hides an outage without turning revocation into a suggestion.
///
///   Cache                     a cache with a TTL per key and an optional stale-if-error window: a
///                             fresh entry is used; an expired one is fetched again; if the source is
///                             down, the old entry is still used until TTL + stale; after that the
///                             caller must fail closed (reject) or fail open (accept unverified)
///   verifier_outage()         token verification while the JWKS endpoint is down: real requests
///                             rejected, forged tokens accepted
///   revocation_staleness()    the price: a revoked permission or key is honoured for at most
///                             TTL + stale after the change, and at most TTL while the source is up
///   key_rollover()            JWKS key rotation: when may the issuer sign with the new key, and when
///                             may it remove the old one? (Tokens are rejected exactly when the lead
///                             is shorter than the cache TTL and verifiers do not refetch on an unknown
///                             kid, or when the old key goes before its last token has expired)
///   kms_outage()              reads during a KMS outage succeed exactly when the object's data key is
///                             still usable in the DEK cache; compared with a direct count
///   cert_expiry_fraction()    a CA outage of D hours, certificates of lifetime L renewed at age r L:
///                             a simulated fleet against the closed form
///                             min(1, max(0, D - (1 - r) L) / (r L))
///
///     ./run security/degraded

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace security {

using namespace lab;

enum class Served { fresh, refreshed, stale, miss };

/// A cache in front of a dependency that can be down.
template <class V>
class Cache {
  public:
    /// Asks the source for a value. Returns nothing while the source is down.
    using Fetch = std::function<std::optional<V>(const std::string& key, double now)>;
    struct Answer {
        std::optional<V> value;  ///< nothing on a miss: now the caller must fail closed or open
        Served how = Served::miss;
    };

    explicit Cache(Fetch fetch, double ttl, double stale = 0) : fetch_(std::move(fetch)), ttl_(ttl), stale_(stale) {}

    /// `force` skips the fresh entry: for a key id that the cached key set does not know.
    Answer get(const std::string& key, double now, bool force = false) {
        const auto hit = entries_.find(key);
        const double age = hit == entries_.end() ? 0 : now - hit->second.fetched_at;
        if (hit != entries_.end() && age < ttl_ && !force) return {hit->second.value, Served::fresh};
        if (std::optional<V> value = fetch_(key, now)) {
            put(key, *value, now);
            return {value, Served::refreshed};
        }
        if (hit != entries_.end() && age < ttl_ + stale_) return {hit->second.value, Served::stale};
        return {};
    }
    void put(const std::string& key, const V& value, double now) { entries_.insert_or_assign(key, Entry{value, now}); }

  private:
    struct Entry {
        V value;
        double fetched_at;
    };
    Fetch fetch_;
    double ttl_, stale_;
    std::unordered_map<std::string, Entry> entries_;
};

/// A dependency that is down in [start, start + length) and otherwise answers value(now).
struct Outage {
    double start = 0, length = 0;
    bool down(double now) const { return start <= now && now < start + length; }
};
template <class V>
typename Cache<V>::Fetch outage_source(const Outage& outage, std::function<V(double now)> value) {
    return [=](const std::string&, double now) -> std::optional<V> {
        if (outage.down(now)) return std::nullopt;
        return value(now);
    };
}

// ---------------------------------------------------------------- the JWKS endpoint is down

struct VerifierReport {
    int requests = 0, legit_in_outage = 0, rejected_legit = 0, forged_accepted = 0, served_stale = 0;
};
struct VerifierOptions {
    /// Half an hour after the last refresh of a cache with a 1-hour TTL: the average case.
    double start = 5400;
    double horizon = 3 * 86400.0;
    double rate = 0.05;          ///< requests per second
    double forged_share = 0.01;  ///< tokens with a forged signature
    int seed = 0;
};
/// One verifier, and an IdP whose JWKS endpoint is down for `outage_length` seconds. Each request
/// carries a token signed with the published key, or a forgery. ttl = 0 fetches the keys every time.
inline VerifierReport verifier_outage(double ttl, double stale, bool fail_open, double outage_length,
                                      const VerifierOptions& o = {}) {
    Random rng(o.seed);
    const Outage outage{o.start, outage_length};
    Cache<std::string> cache(outage_source<std::string>(outage, [](double) { return "k1"; }), ttl, stale);
    VerifierReport r;
    for (double t = 0; t < o.horizon;) {
        t += rng.expovariate(o.rate);
        const bool forged = rng.random() < o.forged_share;
        const auto [keys, how] = cache.get("jwks", t);
        // With the keys, a forgery fails the signature check. Without them, the policy decides.
        const bool accepted = keys ? !forged : fail_open;
        ++r.requests;
        r.legit_in_outage += outage.down(t) && !forged;
        r.served_stale += how == Served::stale;
        r.rejected_legit += !accepted && !forged;
        r.forged_accepted += accepted && forged;
    }
    return r;
}

// ---------------------------------------------------------------- the price: staleness

/// A permission is revoked at a random time r; if `source_down`, the authorization service fails at
/// that moment for 10 x (ttl + stale). A caller checks every 10 s. Returns the longest time (over all
/// trials) after r at which the cached "allow" was still used.
inline double revocation_staleness(double ttl, double stale, bool source_down, int trials = 300, int seed = 0) {
    Random rng(seed);
    double worst = 0;
    for (int trial = 0; trial < trials; ++trial) {
        const double revoked = rng.uniform(1000, 5000);
        const Outage outage{revoked, source_down ? 10 * (ttl + stale) : 0};
        Cache<bool> cache(outage_source<bool>(outage, [=](double now) { return now < revoked; }), ttl, stale);
        double last_allow = 0;
        for (double t = rng.uniform(0, 10); t < revoked + outage.length + ttl + stale + 100; t += 10)
            if (cache.get("doc:42#viewer@bob", t).value.value_or(false)) last_allow = t;
        worst = std::max(worst, last_allow - revoked);
    }
    return worst;
}

// ---------------------------------------------------------------- key rollover

/// At t = 0 the issuer publishes k2 next to k1; at t = lead it signs with k2; at t = lead + remove_after
/// it removes k1. Verifiers cache the key set for `ttl` (each at its own phase) and see one token a
/// minute, issued at a uniform moment of the last `token_ttl` seconds. Returns how many valid tokens
/// they reject.
inline int key_rollover(double ttl, double lead, double remove_after, double token_ttl, bool refetch_unknown,
                        int verifiers = 40, int seed = 0) {
    using KeySet = std::set<std::string>;
    Random rng(seed);
    const auto published = [=](double now) {
        KeySet keys = {now >= 0 ? "k2" : "k1"};
        if (now < lead + remove_after) keys.insert("k1");
        return keys;
    };
    int rejected = 0;
    for (int v = 0; v < verifiers; ++v) {
        Cache<KeySet> cache([&](const std::string&, double now) { return std::optional(published(now)); }, ttl);
        const double last_fetch = rng.uniform(-ttl, 0);
        cache.put("jwks", published(last_fetch), last_fetch);
        for (double t = 0; t < lead + remove_after + token_ttl + 2 * ttl; t += 60) {
            const double issued = t - rng.uniform(0, token_ttl);
            const std::string kid = issued >= lead ? "k2" : "k1";
            KeySet keys = *cache.get("jwks", t).value;
            if (!keys.count(kid) && refetch_unknown) keys = *cache.get("jwks", t, true).value;
            rejected += !keys.count(kid);
        }
    }
    return rejected;
}

// ---------------------------------------------------------------- the KMS is down

struct KmsReport {
    int reads = 0, served = 0;
    int reference = 0;  ///< what the request log says must have been served
};
/// Reads of objects with Zipf popularity: the r-th most popular object is read about 1/r as often as
/// the first. A read needs the object's unwrapped data key (DEK), which is cached per object. The KMS is
/// down for `outage_length` seconds, starting half a TTL after the popular keys were refreshed (all of
/// them were first read near t = 0): the average case. `reference` counts, from the request log alone,
/// the reads whose DEK was unwrapped less than ttl + stale earlier.
inline KmsReport kms_outage(double ttl, double stale, double outage_length = 4 * 3600.0, int objects = 2000,
                            double rate = 5, int seed = 0) {
    Random rng(seed);
    const Outage outage{6 * 3600.0 + ttl / 2, outage_length};
    std::vector<double> cumulative;
    double total = 0;
    for (int i = 0; i < objects; ++i) cumulative.push_back(total += 1 / std::pow(i + 1, 1.1));
    Cache<std::string> cache(outage_source<std::string>(outage, [](double) { return "dek"; }), ttl, stale);
    std::unordered_map<std::string, double> unwrapped_at;
    KmsReport r;
    for (double t = 0; t < outage.start + outage.length;) {
        t += rng.expovariate(rate);
        const auto object =
            std::lower_bound(cumulative.begin(), cumulative.end(), rng.random() * total) - cumulative.begin();
        const std::string key = f("obj{}", object);
        const auto [dek, how] = cache.get(key, t);
        if (how == Served::refreshed) unwrapped_at[key] = t;
        if (!outage.down(t)) continue;
        ++r.reads;
        r.served += dek.has_value();
        const auto last = unwrapped_at.find(key);
        r.reference += last != unwrapped_at.end() && t - last->second < ttl + stale;
    }
    return r;
}

// ---------------------------------------------------------------- the CA is down

/// The share of a fleet whose certificates expire during a CA outage of D hours, when certificates
/// live L hours and are renewed at age r L. At the start of the outage the ages are spread evenly over
/// [0, r L], so the remaining lifetimes are spread evenly over [(1 - r) L, L]. The certificates with
/// less than D left expire: the part of that range below D, divided by its length r L.
inline double cert_expiry_formula(double outage_h, double lifetime_h, double renew_at) {
    return std::min(1.0, std::max(0.0, outage_h - (1 - renew_at) * lifetime_h) / (renew_at * lifetime_h));
}

/// The same by simulation: each workload renews when its certificate reaches renew_at x lifetime, and
/// tries again until the CA answers. The CA is down during [0, outage_h).
inline double cert_expiry_fraction(double outage_h, double lifetime_h, double renew_at = 0.5, int fleet = 20'000,
                                   int seed = 0) {
    Random rng(seed);
    int expired = 0;
    for (int i = 0; i < fleet; ++i) {
        const double renewal = rng.uniform(0, renew_at * lifetime_h);  // when this one next asks the CA
        expired += renewal < outage_h && renewal + (1 - renew_at) * lifetime_h < outage_h;
    }
    return static_cast<double>(expired) / fleet;
}

}  // namespace security
