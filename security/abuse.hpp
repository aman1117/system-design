#pragma once
/// @file
/// Abuse at the login form: a credential-stuffing simulation with layered defences, and the
/// k-anonymity range query that checks a password against a breach corpus without sending it anywhere.
///
/// Credential stuffing: an attacker replays (email, password) pairs leaked from SOME OTHER site and
/// hopes that people reuse passwords. It is not brute force: each account is tried about once, from
/// thousands of IP addresses, so the defences people think of first behave very differently:
///
///     per-account lockout   useless against stuffing (one try per account), and a way for attackers to
///                           lock users out
///     per-IP rate limit     stops a botnet of 100 IPs, not one of 20,000 home connections
///     breached-password     users whose password is in a known breach must change it, so the stolen
///     check (k-anonymity)   pair stops working before the attacker arrives
///     risk-based challenge  an alarm on the site-wide share of failed logins switches on a CAPTCHA or
///                           a second step for logins from unknown devices
///     MFA                   a correct password is no longer enough
///
/// The k-anonymity range API (the design of Pwned Passwords): the client sends the first 5 hex digits
/// of SHA-1(password), which are 20 bits; the server returns every suffix in that bucket; the client
/// compares on its own machine. Every query fits all the passwords of the bucket, so it points to no
/// single one: that is k-anonymity, with k = the size of the bucket.
///
/// All attacker and user parameters below are MODEL ASSUMPTIONS, chosen to be plausible, not
/// measurements of a real site. What matters is the relative effect of each layer.
///
///     ./run security/abuse

#include <algorithm>
#include <cmath>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace security {

using namespace lab;

// ---------------------------------------------------------------- k-anonymity breach lookups

inline std::string sha1_hex(const std::string& password) { return upper(hex(sha1(password))); }

/// Stores SHA-1 hashes in buckets by prefix, answers range queries, and logs what it sees.
class PwnedRangeServer {
  public:
    using Bucket = std::unordered_map<std::string, int>;  ///< rest of the hash -> how often it was leaked

    explicit PwnedRangeServer(const std::vector<std::string>& passwords, std::size_t prefix_len = 5)
        : prefix_len(prefix_len) {
        for (const std::string& p : passwords) {
            const std::string h = sha1_hex(p);
            ++buckets_[h.substr(0, prefix_len)][h.substr(prefix_len)];
        }
    }
    /// All suffixes that share this prefix.
    const Bucket& range(const std::string& prefix) {
        static const Bucket empty;
        seen_queries.push_back(prefix);
        const auto it = buckets_.find(prefix);
        return it == buckets_.end() ? empty : it->second;
    }
    std::vector<int> bucket_sizes() const {
        std::vector<int> sizes;
        for (const auto& [prefix, bucket] : buckets_) sizes.push_back(static_cast<int>(bucket.size()));
        return sizes;
    }

    std::size_t prefix_len;
    std::vector<std::string> seen_queries;  ///< everything the server ever learns

  private:
    std::unordered_map<std::string, Bucket> buckets_;
};

/// The client: only the prefix leaves the machine; the comparison happens here.
inline bool is_breached(const std::string& password, PwnedRangeServer& server) {
    const std::string h = sha1_hex(password);
    return server.range(h.substr(0, server.prefix_len)).count(h.substr(server.prefix_len)) != 0;
}

inline double expected_bucket_size(double corpus_size, int prefix_hex = 5) {
    return corpus_size / std::pow(16.0, prefix_hex);
}

// ---------------------------------------------------------------- the credential-stuffing model

constexpr double ATTACK_HOURS = 6;
constexpr std::size_t IP_FAIL_LIMIT = 10;      ///< failed logins per IP and hour before the IP is blocked
constexpr std::size_t ACCOUNT_FAIL_LIMIT = 5;  ///< failed logins per account and hour before lockout
constexpr double ALARM_WINDOW_S = 300;
constexpr double ALARM_RATIO = 0.30;    ///< site-wide share of failed logins that switches on challenges
constexpr double CAPTCHA_SOLVE = 0.30;  ///< share of the challenges the attacker's tools pass
constexpr double MFA_ENROLLED = 0.50;
constexpr double KNOWN_DEVICE = 0.90;  ///< share of real logins that show a known device cookie

/// The site's users and the attacker's list. Half of the leaked pairs belong to people with an account
/// here; 2% of those people reused the leaked password.
struct World {
    std::vector<std::string> passwords;               ///< by user number
    std::vector<bool> mfa;                            ///< by user number
    std::vector<std::pair<int, std::string>> combos;  ///< leaked (user, password) pairs, shuffled
    std::vector<std::string> corpus;                  ///< what the breach-check service knows

    World(int seed, int n_users, int n_combos, double reuse = 0.02, double corpus_coverage = 0.8) {
        Random rng(seed);
        for (int i = 0; i < 50'000; ++i) corpus.push_back(f("leaked-noise-{}", i));
        std::vector<std::string> common;
        for (int year = 2000; year < 2030; ++year) common.push_back(f("Summer{}!", year));
        common.insert(common.end(), {"123456", "password1"});
        corpus.insert(corpus.end(), common.begin(), common.end());

        for (int u = 0; u < n_users; ++u) {
            passwords.push_back(rng.random() < 0.1 ? rng.choice(common)
                                                   : f("unique-{}-{}-{}", seed, u, rng.getrandbits(40)));
            mfa.push_back(rng.random() < MFA_ENROLLED);
        }
        for (const i64 target : rng.sample_indices(n_users, n_combos / 2)) {
            const int u = static_cast<int>(target);
            std::string password;
            if (rng.random() < reuse) {  // this user reused the leaked password here
                password = passwords[target] = f("breached-{}-{}", seed, u);
                if (rng.random() < corpus_coverage) corpus.push_back(password);
            } else {
                password = f("other-site-{}-{}", u, rng.getrandbits(32));
            }
            combos.emplace_back(u, password);
        }
        for (int i = 0; static_cast<int>(combos.size()) < n_combos; ++i)
            combos.emplace_back(n_users + i, f("x-{}", i));  // no account here
        rng.shuffle(combos);
    }
    bool correct(int user, const std::string& password) const {
        return user < static_cast<int>(passwords.size()) && passwords[static_cast<std::size_t>(user)] == password;
    }
};

struct Defences {
    bool account_lockout = false, ip_limit = false, breach_check = false, challenge = false, mfa = false;
};
struct AttackReport {
    int compromised = 0;
    int hash_computations = 0;  ///< attacker attempts that reached the (expensive) password hash
    int legit_blocked = 0, legit_challenged = 0, forced_resets = 0;
    int valid_pairs = 0;  ///< pairs that still work after the forced resets
};

/// Counts the events of the last `window` seconds: forget the older ones, count the rest.
class RecentTimes {
  public:
    void add(double t) { times_.push_back(t); }
    std::size_t count(double now, double window) {
        times_.erase(times_.begin(), std::lower_bound(times_.begin(), times_.end(), now - window));
        return times_.size();
    }

  private:
    std::vector<double> times_;  // in increasing order
};

/// Simulate a 6-hour attack mixed with the normal logins of a quarter of the users.
inline AttackReport credential_stuffing(const Defences& on, int botnet_ips, int seed = 0, int n_users = 50'000,
                                        int n_combos = 60'000) {
    World world(seed, n_users, n_combos);
    Random rng(seed + 1);
    AttackReport out;
    if (on.breach_check) {
        PwnedRangeServer server(world.corpus);
        for (std::size_t u = 0; u < world.passwords.size(); ++u)
            if (is_breached(world.passwords[u], server)) {
                world.passwords[u] = f("reset-{}-{}", u, rng.getrandbits(32));
                ++out.forced_resets;
            }
    }

    struct Login {
        double time;
        bool attacker;
        int user;
        std::string password, ip;
        bool known_device;
    };
    std::vector<Login> logins;
    const double horizon = ATTACK_HOURS * 3600;
    for (const auto& [user, password] : world.combos) {
        const double t = rng.uniform(0, horizon);
        logins.push_back({t, true, user, password, f("bot{}", rng.randrange(botnet_ips)), false});
    }
    for (const i64 u : rng.sample_indices(n_users, n_users / 4)) {
        double t = rng.uniform(0, horizon);
        const bool office = rng.random() < 0.05;  // many people behind one address
        const std::string ip = office ? f("corp-nat-{}", rng.randrange(20)) : f("home-{}", u);
        const bool known_device = rng.random() < KNOWN_DEVICE;
        const int user = static_cast<int>(u);
        if (rng.random() < 0.08) {  // a typo first
            logins.push_back({t, false, user, "typo", ip, known_device});
            t += 10;
        }
        logins.push_back({t, false, user, world.passwords[static_cast<std::size_t>(u)], ip, known_device});
    }
    std::stable_sort(logins.begin(), logins.end(), [](const Login& a, const Login& b) { return a.time < b.time; });

    std::unordered_map<std::string, RecentTimes> ip_failures;
    std::unordered_map<int, RecentTimes> account_failures;
    std::deque<std::pair<double, bool>> recent;  // (time, failed) of all logins in the alarm window
    int recent_failures = 0;
    std::unordered_set<int> blocked, challenged;
    for (const Login& a : logins) {
        while (!recent.empty() && recent.front().first < a.time - ALARM_WINDOW_S) {
            recent_failures -= recent.front().second;
            recent.pop_front();
        }
        const bool ip_blocked = on.ip_limit && ip_failures[a.ip].count(a.time, 3600) >= IP_FAIL_LIMIT;
        if (ip_blocked || (on.account_lockout && account_failures[a.user].count(a.time, 3600) >= ACCOUNT_FAIL_LIMIT)) {
            if (!a.attacker) blocked.insert(a.user);
            continue;
        }
        const bool alarm = recent.size() >= 50 && recent_failures / static_cast<double>(recent.size()) > ALARM_RATIO;
        if (on.challenge && alarm && !a.known_device) {
            if (!a.attacker) challenged.insert(a.user);
            else if (rng.random() > CAPTCHA_SOLVE) continue;
        }
        out.hash_computations += a.attacker;
        bool ok = world.correct(a.user, a.password);
        if (ok && a.attacker && on.mfa && world.mfa[static_cast<std::size_t>(a.user)]) ok = false;  // no second factor
        recent.emplace_back(a.time, !ok);
        recent_failures += !ok;
        if (!ok) {
            ip_failures[a.ip].add(a.time);
            account_failures[a.user].add(a.time);
        } else if (a.attacker) {
            ++out.compromised;
        }
    }
    out.legit_blocked = static_cast<int>(blocked.size());
    out.legit_challenged = static_cast<int>(challenged.size());
    for (const auto& [user, password] : world.combos) out.valid_pairs += world.correct(user, password);
    return out;
}

/// Each layer is added to the ones above it.
inline const std::vector<std::pair<std::string, Defences>> LAYERS = {
    {"none", {}},
    {"account lockout", {.account_lockout = true}},
    {"+ per-IP limit", {.account_lockout = true, .ip_limit = true}},
    {"+ breach check", {.account_lockout = true, .ip_limit = true, .breach_check = true}},
    {"+ challenge", {.account_lockout = true, .ip_limit = true, .breach_check = true, .challenge = true}},
    {"+ MFA (50% enrolled)",
     {.account_lockout = true, .ip_limit = true, .breach_check = true, .challenge = true, .mfa = true}},
};

}  // namespace security
