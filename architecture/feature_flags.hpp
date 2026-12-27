#pragma once
/// @file
/// Feature flags and dynamic configuration, from scratch.
///
/// What it builds:
///   - bucket(salt, unit_id): deterministic, consistent bucketing. SHA-256 of "salt.unit_id", top 53
///     bits / 2^53 -> a number in [0, 1) that is the same for that (flag, user) pair on every
///     machine, in every process and in every language that has SHA-256.
///   - Flag + evaluate(): kill switch first, then targeting rules in order (first match wins), then
///     a percentage rollout: ON iff bucket < percent / 100. The bucket never changes and the
///     threshold only grows, so raising 5% -> 20% adds users and never removes one.
///   - Per-flag salts make two flags' cohorts independent. Without a salt every 10% flag lands on
///     the SAME 10% of users (unsalted_bucket, the negative control), and every experiment on them is
///     confounded with every other.
///   - validate(): config is code. A payload is checked (types, ranges, known operators, unique
///     salts, a size limit) BEFORE any evaluator sees it.
///   - ConfigServer / FlagClient: poll-based distribution with last-known-good (LKG) caching: the
///     client keeps serving its last valid config when the control plane is down or publishes
///     garbage, persists it to local disk, and boots from disk when the server is unreachable.
///     NaiveClient applies whatever arrives and boots with compiled-in defaults.
///   - propagation_delays(): how long a kill switch takes to reach N clients, poll vs push.
///
/// Key idea: a flag separates deploy (ship the code dark) from release (turn it on, for whom, when),
/// so a release becomes a fast, reversible, measurable config change. That config change needs the
/// same validation and staged rollout as code, because it is code.
///
/// The program is feature_flags.cpp: ./run architecture/feature_flags

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/json.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"

namespace architecture {

using namespace lab;

// ---------------------------------------------------------------- bucketing

/// Maps (salt, unit id) to [0, 1). All the functions below have this signature, so evaluate() can be
/// run with a good or a broken one.
using BucketFn = double (*)(const std::string& salt, const std::string& unit_id);

/// Uniform in [0, 1). Only the top 53 bits of the hash are used: a double cannot hold 64 of them, and
/// (2^64 - 1) / 2^64 rounds to exactly 1.0, a bucket that no rollout below 100% could ever exclude.
inline double bucket(const std::string& salt, const std::string& unit_id) {
    const std::string digest = sha256(salt + "." + unit_id);
    return static_cast<double>(from_be(digest.substr(0, 8)) >> 11) / 9007199254740992.0;  // 2^53
}
/// Negative control: ignores the flag, so all flags share one ordering of users.
inline double unsalted_bucket(const std::string&, const std::string& unit_id) { return bucket("", unit_id); }
/// Negative control: a "hash" that is deterministic but far from uniform.
inline double sum_of_chars_bucket(const std::string& salt, const std::string& unit_id) {
    int sum = 0;
    for (const char c : salt + "." + unit_id) sum += static_cast<unsigned char>(c);
    return (sum % 1000) / 1000.0;
}
/// Negative control: the stage is part of the hash, so every stage re-rolls everyone.
inline double rerolled_bucket(const std::string& salt, const std::string& unit_id, double percent) {
    return bucket(f("{}@{:g}", salt, percent), unit_id);
}

inline bool in_rollout(const std::string& salt, const std::string& unit_id, double percent, bool reroll = false) {
    return (reroll ? rerolled_bucket(salt, unit_id, percent) : bucket(salt, unit_id)) < percent / 100;
}

// ---------------------------------------------------------------- flags and evaluation

/// A targeting rule: if the attribute of the request matches, serve this answer.
struct Rule {
    std::string attribute, op;  ///< op is one of OPS
    std::vector<Json> values;   ///< "in", "not_in": the list; "gte", "lt": one number to compare with
    bool serve = true;

    bool matches(const Json& ctx) const {
        const Json v = ctx.get(attribute);
        if (v.is_null()) return false;  // the request does not say
        const bool listed = std::find(values.begin(), values.end(), v) != values.end();
        if (op == "in") return listed;
        if (op == "not_in") return !listed;
        return v.is_number() && (op == "gte" ? v.number() >= values[0].number() : v.number() < values[0].number());
    }
};
inline const std::vector<std::string> OPS = {"in", "not_in", "gte", "lt"};

struct Flag {
    std::string key, salt;
    /// Rollout in percent. Empty if the config said `null`: evaluating it then throws, which is what
    /// a bad config does to a client that applies it unchecked.
    std::optional<double> percent = 0.0;
    std::vector<Rule> rules;
    bool killed = false;
    std::string unit = "user_id";  ///< the attribute that is hashed: a user, a device, a tenant
};

struct Decision {
    bool on;
    std::string reason;  ///< "kill switch", "rule <i>", "no unit id" or "rollout"
};
/// Decide one flag for one request `ctx` (a JSON object such as {"user_id": "u42", "employee": true}):
/// kill switch > targeting rules in order (first match) > percentage rollout, ON iff the bucket of
/// the unit is below percent / 100. The reason belongs in the exposure log of an experiment.
/// README section 13; graded by architecture_check.cpp section 7 ("targeting: deny list beats 100%",
/// "last-known-good ...").
inline Decision evaluate(const Flag& flag, const Json& ctx, BucketFn bucket_fn = bucket) {
    if (flag.killed) return {false, "kill switch"};
    for (std::size_t i = 0; i < flag.rules.size(); ++i)
        if (flag.rules[i].matches(ctx)) return {flag.rules[i].serve, f("rule {}", i)};
    const Json unit = ctx.get(flag.unit);
    if (unit.is_null()) return {false, "no unit id"};
    const std::string id = unit.is_string() ? unit.str() : unit.dump();
    return {bucket_fn(flag.salt, id) < flag.percent.value() / 100, "rollout"};
}

// ---------------------------------------------------------------- config as code

inline const std::size_t MAX_FLAGS = 200;

/// Every reason to refuse this payload; an empty list means it is safe to apply.
inline std::vector<std::string> validate(const Json& payload) {
    if (!payload.is_object()) return {"payload is not an object"};
    std::vector<std::string> errors;
    if (!payload.get("version").is_int()) errors.push_back("version must be an integer");
    const Json flags = payload.get("flags");
    if (!flags.is_object()) {
        errors.push_back("flags must be an object");
        return errors;
    }
    if (flags.size() > MAX_FLAGS) errors.push_back(f("{} flags > limit {}", flags.size(), MAX_FLAGS));
    std::set<std::string> salts;
    for (const auto& [key, flag] : flags.members()) {
        const auto refuse = [&, name = key](const std::string& why) { errors.push_back(name + ": " + why); };
        if (!flag.is_object()) {
            refuse("not an object");
            continue;
        }
        const Json salt = flag.get("salt"), percent = flag.get("percent"), rules = flag.get("rules", Json::array());
        if (!salt.is_string() || salt.str().empty()) refuse("salt must be a non-empty string");
        else if (!salts.insert(salt.str()).second) refuse("salt reused (cohorts would be correlated)");
        if (!percent.is_number() || !(percent.number() >= 0 && percent.number() <= 100))
            refuse("percent must be a number in [0, 100], got " + percent.dump());
        if (!flag.get("killed", false).is_bool()) refuse("killed must be a boolean");
        if (!rules.is_array()) {
            refuse("rules must be a list");
            continue;
        }
        for (std::size_t i = 0; i < rules.size(); ++i) {
            const Json& r = rules.items()[i];
            const Json op = r.is_object() ? r.get("op") : Json();
            const bool known = op.is_string() && std::find(OPS.begin(), OPS.end(), op.str()) != OPS.end();
            const bool needs_number = op == "gte" || op == "lt";
            const bool ok = known && r.get("attribute").is_string() && r.get("values").is_array() && !r["values"].empty() &&
                            (!needs_number || r["values"][0].is_number()) && r.get("serve").is_bool();
            if (!ok) refuse(f("rule {} malformed", i));
        }
    }
    return errors;
}

/// Payload -> flags, without any check: validate() first.
inline std::map<std::string, Flag> parse(const Json& payload) {
    std::map<std::string, Flag> flags;
    for (const auto& [key, j] : payload["flags"].members()) {
        Flag& flag = flags[key];
        flag.key = key;
        flag.salt = j["salt"].str();
        flag.percent.reset();
        if (!j["percent"].is_null()) flag.percent = j["percent"].number();
        const Json rules = j.get("rules", Json::array());
        for (const Json& r : rules.items())
            flag.rules.push_back({r["attribute"].str(), r["op"].str(), r["values"].items(), r["serve"].boolean()});
        flag.killed = j.get("killed", false).boolean();
        flag.unit = j.get("unit", "user_id").str();
    }
    return flags;
}

// ---------------------------------------------------------------- distribution and last-known-good

struct Unavailable : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// The control plane: an ordered list of published payloads (JSON text, as on the wire) and the
/// minutes during which it is down.
class ConfigServer {
  public:
    void publish(double at, const Json& payload) { published_.push_back({at, payload.dump()}); }
    void add_outage(double from, double to) { outages_.push_back({from, to}); }

    /// The newest payload published by minute `now`; throws Unavailable during an outage.
    std::string fetch(double now) const {
        for (const auto& [from, to] : outages_)
            if (from <= now && now < to) throw Unavailable("control plane down");
        const std::string* newest = nullptr;
        for (const auto& [at, text] : published_)
            if (at <= now) newest = &text;
        if (!newest) throw Unavailable("nothing published yet");
        return *newest;
    }

  private:
    std::vector<std::pair<double, std::string>> published_;
    std::vector<std::pair<double, double>> outages_;
};

/// What the two clients share: the flags in use, evaluated in-process.
class Client {
  public:
    bool is_on(const std::string& key, const Json& ctx) const {
        const auto it = flags_.find(key);
        return it != flags_.end() && evaluate(it->second, ctx).on;  // an unknown flag is off
    }
    std::optional<i64> version;  ///< of the config in use; none = compiled-in defaults, every flag off
    int rejected = 0;            ///< payloads refused by validate()

  protected:
    explicit Client(const ConfigServer& server) : server_(&server) {}
    void use(const Json& payload) {
        flags_ = parse(payload);
        version = payload["version"].integer();
    }
    const ConfigServer* server_;

  private:
    std::map<std::string, Flag> flags_;
};

/// In-process SDK: validate, then apply, then persist as last-known-good. `disk` is this host's local
/// file with the last good payload; it survives a restart.
class FlagClient : public Client {
  public:
    FlagClient(const ConfigServer& server, std::string& disk) : Client(server), disk_(&disk) {}

    void boot(double now) {
        try {
            poll(now);
        } catch (const Unavailable&) {
            if (!disk_->empty()) use(Json::parse(*disk_));
        }
    }
    /// Throws Unavailable if the server is down: the caller keeps serving what it has.
    void poll(double now) {
        const std::string text = server_->fetch(now);
        Json payload;
        try {
            payload = Json::parse(text);
        } catch (const std::invalid_argument&) {
            // not even JSON: leave it null, which validate() refuses
        }
        if (!validate(payload).empty()) {  // any error: reject it and keep the last-known-good
            ++rejected;
            return;
        }
        if (!version || payload["version"].integer() > *version) {
            use(payload);
            *disk_ = text;  // the new last-known-good
        }
    }

  private:
    std::string* disk_;
};

/// Negative control: the same evaluator, but it applies whatever arrives without validating, keeps
/// nothing on disk, and boots with compiled-in defaults (every flag off) when the server is
/// unreachable.
class NaiveClient : public Client {
  public:
    NaiveClient(const ConfigServer& server, std::string& /*disk*/) : Client(server) {}
    void boot(double now) {
        try {
            poll(now);
        } catch (const Unavailable&) {
            // no config anywhere: compiled-in defaults
        }
    }
    void poll(double now) { use(Json::parse(server_->fetch(now))); }
};

/// 130 minutes in the life of a flag service.
struct Scenario {
    ConfigServer server;
    std::set<i64> valid_versions;
    double kill_at = 0;
};
/// Minute 0: 5%; 20: 20%; 40: a generator bug publishes percent = null (like "blank fields"); 60:
/// fixed, 50%; 70-100: control plane down, with a fleet restart at 80; 110: kill switch.
inline Scenario scenario_server() {
    const auto config = [](int version, const Json& percent, bool killed = false) {
        const Json employees = Json::object({{"attribute", "employee"}, {"op", "in"}, {"values", Json::array({true})}, {"serve", true}});
        const Json checkout = Json::object({{"salt", "nc-7f3a"}, {"percent", percent}, {"killed", killed}, {"rules", Json::array({employees})}});
        const Json search = Json::object({{"salt", "s2-91bc"}, {"percent", 100}});
        const Json flags = Json::object({{"new_checkout", checkout}, {"search_v2", search}});
        return Json::object({{"version", version}, {"flags", flags}});
    };
    Scenario s;
    s.server.publish(0, config(1, 5));
    s.server.publish(20, config(2, 20));
    s.server.publish(40, config(3, nullptr));
    s.server.publish(60, config(4, 50));
    s.server.publish(110, config(5, 50, true));
    s.server.add_outage(70, 100);
    s.valid_versions = {1, 2, 4, 5};
    s.kill_at = 110;
    return s;
}

struct FleetStats {
    int requests = 0;
    int errors = 0;    ///< requests whose evaluation threw
    int defaults = 0;  ///< requests decided by compiled-in defaults although a valid config exists
    int invalid = 0;   ///< requests decided by the bad push
    int rejected = 0;  ///< polls whose payload was refused
    double kill_latency = std::numeric_limits<double>::quiet_NaN();  ///< minutes until every client is killed
};
/// Run a fleet of `Sdk` clients (FlagClient or NaiveClient) through the scenario. Each client polls
/// once a minute at its own phase and serves requests every minute; minute `restart_at` restarts all.
template <class Sdk>
FleetStats run_fleet(int n_clients = 20, int requests_per_min = 50, int minutes = 130, int restart_at = 80, int seed = 0) {
    Random rng(seed);
    const Scenario world = scenario_server();
    std::vector<std::string> disks(n_clients);
    std::vector<double> phase;
    for (int i = 0; i < n_clients; ++i) phase.push_back(rng.random());
    std::vector<Sdk> clients;
    for (int i = 0; i < n_clients; ++i) {
        clients.emplace_back(world.server, disks[i]);
        clients[i].boot(phase[i] * 0.01);
    }
    FleetStats out;
    for (int minute = 0; minute < minutes; ++minute) {
        for (int i = 0; i < n_clients; ++i) {
            const double t = minute + phase[i];
            if (minute == restart_at) {
                out.rejected += clients[i].rejected;
                clients[i] = Sdk(world.server, disks[i]);  // memory is gone, the disk is not
                clients[i].boot(t);
            } else {
                try {
                    clients[i].poll(t);
                } catch (const Unavailable&) {
                    // keep serving the config in memory
                }
            }
            for (int r = 0; r < requests_per_min; ++r) {
                const std::string user = f("u{}", rng.randrange(100'000));
                const Json ctx = Json::object({{"user_id", user}, {"employee", rng.random() < 0.01}});
                ++out.requests;
                try {
                    clients[i].is_on("new_checkout", ctx);
                } catch (const std::bad_optional_access&) {  // percent = null
                    ++out.errors;
                }
                if (!clients[i].version) ++out.defaults;
                else if (!world.valid_versions.count(*clients[i].version)) ++out.invalid;
            }
        }
        const bool killed = std::all_of(clients.begin(), clients.end(), [](const Sdk& c) { return c.version == 5; });
        if (killed && minute >= world.kill_at && std::isnan(out.kill_latency)) out.kill_latency = minute + 1 - world.kill_at;
    }
    for (const Sdk& c : clients) out.rejected += c.rejected;
    return out;
}

// ---------------------------------------------------------------- propagation

/// Seconds until each of n clients applies a change published at t = 0. `mode` is one of
///   poll: the next poll is uniform in [0, P) after the change, plus a fetch (~50 ms).
///   push: a streamed update (~200 ms through a fan-out tree); a client whose stream is down learns
///         on reconnect, uniform in [0, reconnect_s).
///   push+poll: the disconnected clients also keep polling every P as a backstop, whichever is first.
inline std::vector<double> propagation_delays(int n, const std::string& mode, double poll_s = 30, int seed = 0,
                                              double disconnected = 0.02, double reconnect_s = 120) {
    if (mode != "poll" && mode != "push" && mode != "push+poll") throw std::invalid_argument("unknown mode " + mode);
    Random rng(seed);
    std::vector<double> out;
    for (int i = 0; i < n; ++i) {
        const double fetch = rng.lognormvariate(std::log(0.05), 0.5);
        const double poll = rng.uniform(0, poll_s) + fetch;
        if (mode == "poll") {
            out.push_back(poll);
        } else if (rng.random() >= disconnected) {
            out.push_back(rng.lognormvariate(std::log(0.2), 0.5));
        } else {
            const double reconnect = rng.uniform(0, reconnect_s) + fetch;
            out.push_back(mode == "push" ? reconnect : std::min(reconnect, poll));
        }
    }
    return out;
}

// ---------------------------------------------------------------- statistics helpers

/// How far counts are from "all equal": the sum over the bins of (count - expected)^2 / expected. A
/// fair hash gives about (number of bins - 1); an unfair one gives much more.
inline double chi_square(const std::vector<int>& counts) {
    double total = 0;
    for (const int c : counts) total += c;
    const double expected = total / static_cast<double>(counts.size());
    double sum = 0;
    for (const int c : counts) sum += (c - expected) * (c - expected) / expected;
    return sum;
}

/// The value that chi_square exceeds with probability p when the counts are fair (df = number of bins - 1).
/// The probability only falls when the value grows, so halve the interval until it is found.
inline double chi2_critical(int df, double p = 0.001) {
    double low = 0, high = 10.0 * df + 100;
    for (int i = 0; i < 100; ++i) {
        const double middle = (low + high) / 2;
        (chi2_sf(middle, df) > p ? low : high) = middle;
    }
    return high;
}

/// How many of the users user-0 .. user-(n-1) fall into each of `bins` equal slices of [0, 1).
inline std::vector<int> bucket_counts(BucketFn fn, int n_users, int bins = 100, const std::string& salt = "nc-7f3a") {
    std::vector<int> counts(bins);
    for (int i = 0; i < n_users; ++i) ++counts[static_cast<int>(fn(salt, f("user-{}", i)) * bins)];
    return counts;
}

/// The users (by number, in increasing order) who have the feature.
using Cohort = std::vector<int>;

/// The cohort at each stage of a rollout, for users user-0 .. user-(n-1).
inline std::vector<Cohort> rollout_cohorts(const std::vector<double>& stages, int n_users, bool reroll,
                                           const std::string& salt = "nc-7f3a") {
    std::vector<Cohort> out;
    for (const double percent : stages) {
        Cohort c;
        for (int i = 0; i < n_users; ++i)
            if (in_rollout(salt, f("user-{}", i), percent, reroll)) c.push_back(i);
        out.push_back(c);
    }
    return out;
}

/// Users who had the feature at one stage and lost it at the next (should be 0 every time).
inline std::vector<int> removed_between_stages(const std::vector<Cohort>& stages) {
    std::vector<int> out;
    for (std::size_t i = 1; i < stages.size(); ++i) {
        const Cohort &before = stages[i - 1], &after = stages[i];
        Cohort lost;
        std::set_difference(before.begin(), before.end(), after.begin(), after.end(), std::back_inserter(lost));
        out.push_back(static_cast<int>(lost.size()));
    }
    return out;
}

struct CohortOverlap {
    double b_given_a = 0;  ///< share of flag A's users who are also in flag B
    double phi = 0;        ///< correlation of "in A" and "in B": 0 = independent, 1 = the same users
};
inline CohortOverlap cohort_overlap(double p_a, double p_b, int n_users, BucketFn fn) {
    int in_a = 0, in_b = 0, both = 0;
    for (int i = 0; i < n_users; ++i) {
        const std::string user = f("user-{}", i);
        const bool a = fn("flag-a", user) < p_a, b = fn("flag-b", user) < p_b;
        in_a += a, in_b += b, both += a && b;
    }
    const double n = n_users, pa = in_a / n, pb = in_b / n, pab = both / n;
    const double var = pa * (1 - pa) * pb * (1 - pb);
    return {static_cast<double>(both) / in_a, var > 0 ? (pab - pa * pb) / std::sqrt(var) : 0.0};
}

}  // namespace architecture
