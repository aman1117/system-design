#pragma once
/// @file
/// Enterprise identity for a B2B SaaS: federation (SAML 2.0 or OpenID Connect), one identity provider
/// (IdP) per tenant, and the life of an account (created at the first login, or pushed by SCIM).
///
/// A tenant's IdP signs a statement about a user ("this is alice, in group admins, for service
/// provider X, valid 5 minutes"); your service provider (SP) verifies it and logs the user in. SAML
/// carries it as an XML assertion signed with XML-DSig; OIDC as a JWT called the ID token. The
/// structure is the same, and so are the ways to get it wrong:
///
///   IdP::issue()                 a signed response: assertion elements with IDs, and a signature that
///                                REFERENCES one element by ID (as XML-DSig does)
///   naive_acs()                  the assertion consumer service that most real bugs lived in: it
///                                verifies the referenced element, then reads the FIRST assertion (XML
///                                signature wrapping, Somorovsky et al., USENIX Security 2012), and
///                                links accounts by the email claim of any configured IdP
///   ServiceProvider::acs()       exactly one assertion, and it is the signed one; the issuer is the IdP
///                                of the tenant this login started for; the signature; THEN the
///                                InResponseTo: a random 128-bit request ID bound to this browser's
///                                session, used up once; audience, recipient, expiry and a replay cache;
///                                accounts keyed by (tenant, issuer, subject), and an email address
///                                only if its domain is verified
///   ServiceProvider::discover()  home-realm discovery: email domain -> tenant -> IdP, using only
///                                domains the tenant proved it owns (a DNS TXT record)
///   lifecycle_simulation()       a year of people joining and leaving: JIT (create the account at the
///                                first login, never delete) against SCIM (the IdP pushes
///                                "active: false" within minutes)
///
///     ./run security/federation

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/json.hpp"
#include "common/random.hpp"
#include "common/text.hpp"
#include "security/random_bytes.hpp"
#include "security/tokens.hpp"

namespace security {

using namespace lab;

// ---------------------------------------------------------------- the identity provider

/// "The user `subject` signed in here, and this statement is for `audience`."
struct Assertion {
    std::string id, issuer, subject, email;
    std::vector<std::string> groups;
    std::string audience;        ///< the SP this statement is for
    std::string recipient;       ///< the URL it must be posted to
    std::string in_response_to;  ///< the SP's login request that it answers
    double not_on_or_after = 0;  ///< expiry
};
/// The bytes that the signature covers. (XML-DSig calls this step canonicalization.)
inline std::string canonical(const Assertion& a) {
    return Json::object({{"id", a.id},
                         {"issuer", a.issuer},
                         {"subject", a.subject},
                         {"email", a.email},
                         {"groups", a.groups},
                         {"audience", a.audience},
                         {"recipient", a.recipient},
                         {"in_response_to", a.in_response_to},
                         {"not_on_or_after", a.not_on_or_after}})
        .canonical();
}

/// What the browser posts to the SP. An attacker can edit all of it; the signature covers one element.
struct Response {
    std::vector<Assertion> assertions;
    std::string signed_id;  ///< the id of the assertion that the signature covers
    std::string signature;
};

class IdP {
  public:
    IdP(const std::string& issuer, int seed) : issuer(issuer), key(ToyRSA::generate(512, seed)) {}

    Response issue(const std::string& subject, const std::string& email, const std::vector<std::string>& groups,
                   const std::string& audience, const std::string& recipient, const std::string& in_response_to,
                   double now, double ttl = 300) {
        const Assertion a{f("_{}-{}", issuer, ++counter_),
                          issuer,
                          subject,
                          email,
                          groups,
                          audience,
                          recipient,
                          in_response_to,
                          now + ttl};
        return {{a}, a.id, key.sign(canonical(a))};
    }

    std::string issuer;
    ToyRSA key;

  private:
    int counter_ = 0;
};

// ---------------------------------------------------------------- the service provider

struct Tenant {
    std::string name, idp_issuer;
    ToyRSA idp_key;
    std::set<std::string> claimed{}, verified{};  ///< email domains: what they say, and what they proved

    Tenant(const std::string& name, const IdP& idp) : name(name), idp_issuer(idp.issuer), idp_key(idp.key) {}
};

using AccountKey = std::tuple<std::string, std::string, std::string>;  ///< (tenant, issuer, subject)
struct Account {
    std::vector<std::string> groups;
    std::optional<std::string> email;  ///< nothing if the tenant has not proved it owns the domain
};

struct SsoResult {
    bool ok = false;
    std::string reason;
    std::optional<AccountKey> account{};
};
inline std::string repr(const SsoResult& r) { return lab::repr(std::tuple(r.ok, r.reason, r.account)); }

inline std::string email_domain(const std::string& email) { return email.substr(email.rfind('@') + 1); }

class ServiceProvider {
  public:
    static constexpr double SKEW = 60;  ///< seconds that two clocks may disagree

    explicit ServiceProvider(const std::string& entity_id = "https://app.example.com",
                             const std::string& acs_url = "https://app.example.com/sso/acs")
        : entity_id(entity_id), acs_url(acs_url) {}

    // ---- tenants and discovery

    void add_tenant(const Tenant& tenant) { tenants.insert_or_assign(tenant.name, tenant); }

    /// The tenant proves that it owns a domain by publishing a token we gave it in the domain's DNS.
    bool verify_domain(const std::string& tenant, const std::string& domain,
                       const Dict<std::string, std::string>& txt_records) {
        Tenant& t = tenants.at(tenant);
        t.claimed.insert(domain);
        if (txt_records.get(domain) != "app-verify=" + tenant) return false;
        t.verified.insert(domain);
        return true;
    }
    /// The tenant whose IdP this user must sign in with, if exactly one has proved the domain.
    std::optional<std::string> discover(const std::string& email) const {
        std::vector<std::string> owners;
        for (const auto& [name, t] : tenants)
            if (t.verified.count(email_domain(email))) owners.push_back(name);
        return owners.size() == 1 ? std::optional(owners[0]) : std::nullopt;
    }

    /// Start an SSO login from the browser session `session` (its session cookie, or a value that the
    /// SP also put in RelayState). The request ID is 128 random bits, so nobody can guess it, and it
    /// is bound to that session: a response is accepted only in the browser that asked for it. SAML
    /// IDs must not start with a digit, hence the underscore.
    std::string start_login(const std::string& tenant, const std::string& session) {
        const std::string request_id = "_" + hex(os_random_bytes(16));
        pending_[request_id] = {tenant, session};
        return request_id;
    }

    // ---- the safe assertion consumer service

    /// Validate a SAML-style response posted by the browser whose session is `session`. The order is:
    /// exactly one assertion, and it is the signed one; issuer = the IdP of the tenant for which the
    /// request ID was issued; signature; only then use up InResponseTo, which must be THIS session's
    /// request (else: login CSRF); audience, recipient, expiry (plus SKEW), replay cache. Returns the
    /// reason to reject, or "ok" and the account key (tenant, issuer, subject); the account keeps
    /// the email only if its domain is verified. README section 5, enterprise federation. Graded by
    /// security_check.cpp section 8: "legitimate SSO ...", "safe ACS rejects ...", "login CSRF ...".
    SsoResult acs(const Response& response, double now, const std::string& session) {
        if (response.assertions.size() != 1) return {false, "exactly one assertion allowed"};
        const Assertion& a = response.assertions[0];
        if (a.id != response.signed_id) return {false, "assertion is not the signed element"};
        const auto request = pending_.find(a.in_response_to);
        if (request == pending_.end()) return {false, "unsolicited or replayed InResponseTo"};
        const auto [tenant_name, started_in] = request->second;
        const Tenant& tenant = tenants.at(tenant_name);
        if (a.issuer != tenant.idp_issuer) return {false, "issuer is not this tenant's IdP"};
        if (!tenant.idp_key.verify(canonical(a), response.signature)) return {false, "bad signature"};
        // Use up the request only now: unsigned junk that names a victim's request ID cannot burn it.
        if (started_in != session) return {false, "InResponseTo belongs to another browser session"};
        pending_.erase(request);
        if (a.audience != entity_id || a.recipient != acs_url) return {false, "wrong audience or recipient"};
        if (now > a.not_on_or_after + SKEW) return {false, "expired"};
        std::erase_if(seen_, [&](const auto& old) { return old.second + SKEW < now; });  // expired ones fail anyway
        if (!seen_.emplace(a.id, a.not_on_or_after).second) return {false, "replayed assertion"};

        const AccountKey key{tenant_name, a.issuer, a.subject};
        const bool verified = tenant.verified.count(email_domain(a.email)) != 0;
        accounts[key] = {a.groups, verified ? std::optional(a.email) : std::nullopt};
        return {true, "ok", key};
    }

    std::string entity_id, acs_url;
    std::map<std::string, Tenant> tenants;
    Dict<AccountKey, Account> accounts;

  private:
    std::unordered_map<std::string, std::pair<std::string, std::string>> pending_;  // request id -> (tenant, session)
    std::unordered_map<std::string, double> seen_;                                  // assertion id -> expiry
};

/// Negative control. Verifies whichever element the signature references, then trusts the first
/// assertion; links users to accounts by email across all tenants; no InResponseTo, no recipient, no
/// replay cache.
inline SsoResult naive_acs(const ServiceProvider& sp, const Response& response, double now) {
    const auto signed_one = std::find_if(response.assertions.begin(), response.assertions.end(),
                                         [&](const Assertion& a) { return a.id == response.signed_id; });
    if (signed_one == response.assertions.end()) return {false, "no signed element"};
    const auto tenant = std::find_if(sp.tenants.begin(), sp.tenants.end(),
                                     [&](const auto& t) { return t.second.idp_issuer == signed_one->issuer; });
    if (tenant == sp.tenants.end() || !tenant->second.idp_key.verify(canonical(*signed_one), response.signature))
        return {false, "bad signature"};
    const Assertion& a = response.assertions[0];  // BUG: not necessarily the signed one
    if (a.audience != sp.entity_id || now > a.not_on_or_after + ServiceProvider::SKEW)
        return {false, "wrong audience or expired"};
    for (const auto& [key, account] : sp.accounts)  // BUG: link by email, in any tenant
        if (account.email == a.email) return {true, "ok", key};
    return {true, "ok", AccountKey{tenant->first, tenant->second.idp_issuer, a.subject}};
}

/// XML signature wrapping: keep the real signed assertion, so that the signature still verifies, and
/// put a forged one first, where a naive SP reads.
inline Response wrap_attack(Response signed_response, const std::string& subject, const std::string& email,
                            const std::vector<std::string>& groups) {
    Assertion forged = signed_response.assertions[0];
    forged.id = "_evil", forged.subject = subject, forged.email = email, forged.groups = groups;
    signed_response.assertions.insert(signed_response.assertions.begin(), forged);
    return signed_response;
}

// ---------------------------------------------------------------- joining and leaving

enum class Provisioning {
    jit,  ///< the app creates an account at the first sign-in and never hears that somebody left
    scim  ///< the IdP pushes active=false within minutes; the app disables the account and its tokens
};
struct LifecycleReport {
    double leavers = 0;            ///< people with an account who left during the year
    double orphans = 0;            ///< of these: accounts that still exist
    double over_1h = 0;            ///< still able to get in more than 1 hour after leaving
    double via_token = 0;          ///< of these: through a personal API token
    double mean_h = 0, max_h = 0;  ///< access after leaving, in hours
};
struct LifecycleOptions {
    int employees = 1000, days = 365;
    double attrition = 0.15;     ///< share of the people who leave per year; each one is replaced
    double session_days = 30;    ///< an app session ends after this long without use
    double token_share = 0.2;    ///< share of the app users who create a personal API token
    double token_days = 365;     ///< its lifetime
    double scim_delay_min = 40;  ///< the IdP's push arrives within this many minutes
};

/// One tenant for one year. 70% of the people use the app and sign in through SSO on about 60% of the
/// days. When somebody leaves, HR disables them in the IdP at once and they stop using the app, so
/// their last session dies `session_days` after their last sign-in. (Somebody who goes on using a
/// SLIDING session would extend it for ever: sliding sessions also need an absolute maximum lifetime.)
inline LifecycleReport lifecycle_simulation(Provisioning mode, int seed = 0, const LifecycleOptions& o = {}) {
    constexpr double never = std::numeric_limits<double>::infinity();
    struct Person {
        double start, end = never;  // days
        bool uses_app = false, wants_token = false, has_account = false;
        std::optional<double> last_login{}, token_at{};
    };
    Random rng(seed);
    std::vector<Person> people;
    const auto hire = [&](double t) {
        Person p{t};
        p.uses_app = rng.random() < 0.7;
        p.wants_token = rng.random() < o.token_share;
        people.push_back(p);
    };
    for (int i = 0; i < o.employees; ++i) hire(-rng.uniform(30, 1000));
    for (int day = 0; day < o.days; ++day) {
        const std::size_t staff = people.size();  // today's hires cannot leave today
        for (std::size_t i = 0; i < staff; ++i)
            if (people[i].end == never && rng.random() < o.attrition / 365) {
                people[i].end = day + rng.random();
                hire(people[i].end + rng.uniform(1, 14));
            }
        for (Person& p : people) {
            const double t = day + rng.uniform(0.35, 0.7);  // working hours
            if (p.uses_app && p.start <= t && t < p.end && rng.random() < 0.6) {
                p.has_account = true;
                p.last_login = t;
                if (p.wants_token && !p.token_at) p.token_at = t;
            }
            if (mode == Provisioning::scim && p.uses_app && p.start <= day)
                p.has_account = true;  // before the first sign-in
        }
    }

    LifecycleReport r;
    double total = 0;
    for (const Person& p : people) {
        if (!(p.end < o.days) || !p.has_account) continue;
        ++r.leavers;
        double hours;
        if (mode == Provisioning::scim) {
            hours = rng.uniform(0, o.scim_delay_min) / 60;
        } else {
            ++r.orphans;
            r.via_token += p.token_at.has_value();
            double until = p.end;
            if (p.last_login) until = std::max(until, *p.last_login + o.session_days);
            if (p.token_at) until = std::max(until, *p.token_at + o.token_days);
            hours = std::max(0.0, std::min<double>(until, o.days) - p.end) * 24;
        }
        r.over_1h += hours > 1;
        r.max_h = std::max(r.max_h, hours);
        total += hours;
    }
    r.mean_h = total / std::max(1.0, r.leavers);
    return r;
}

// ---------------------------------------------------------------- two tenants for the demo and the check

/// acme owns acme.com. mallory-inc owns mallory.io, and also claims acme.com without proof.
struct DemoWorld {
    ServiceProvider sp;
    IdP acme, mallory;

    explicit DemoWorld(int seed = 1)
        : acme("https://idp.acme.example", seed), mallory("https://idp.mallory.example", seed + 1) {
        sp.add_tenant(Tenant("acme", acme));
        sp.add_tenant(Tenant("mallory-inc", mallory));
        sp.verify_domain("acme", "acme.com", {{"acme.com", "app-verify=acme"}});
        sp.verify_domain("mallory-inc", "mallory.io", {{"mallory.io", "app-verify=mallory-inc"}});
        sp.verify_domain("mallory-inc", "acme.com", {});
    }
    /// A response of `idp` for a login that starts now in the browser `session`.
    Response respond(IdP& idp, const std::string& tenant, const std::string& session, const std::string& subject,
                     const std::string& email, const std::string& group, double now) {
        const std::string request_id = sp.start_login(tenant, session);
        return idp.issue(subject, email, {group}, sp.entity_id, sp.acs_url, request_id, now);
    }
};

}  // namespace security
