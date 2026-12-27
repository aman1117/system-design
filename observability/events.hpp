#pragma once
/// @file
/// Wide structured events and dynamic sampling: logs you can afford and still query.
///
/// A metric answers questions you predicted ("error rate per endpoint"). An incident asks the
/// ones you did not ("which customer, on which build, behind which feature flag?"). The answer
/// needs **high-cardinality fields** (customer id, build id) that would explode a metrics
/// system (cardinality_ladder() in metrics.hpp), so you emit one wide, structured event per
/// request with every field you have, and you sample to pay for it.
///
/// Uniform sampling (keep 1 in N) throws away rare events with the common ones. **Dynamic
/// sampling** picks a rate per key: rare keys (errors, rare endpoints) are kept at rate 1, busy
/// keys at rate count/target. Every kept event carries its `sample_rate`, so
///
///     estimated count = sum of sample_rate over kept events      (right on average: unbiased)
///
///   make_events()              synthetic request events with a hidden problem (one customer
///                              on one build gets 503s)
///   uniform_sample / dynamic_sample   the two policies; both record sample_rate
///   estimate_counts()          weighted group-by over the kept events
///   find_needle()              group the errors by every field: which value is over-represented?
///
///     ./run observability/events

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/json.hpp"
#include "common/random.hpp"

namespace observability {

using namespace lab;

struct Event {
    double ts;  ///< unix seconds
    std::string endpoint, customer_id, build_id, region;
    bool flag_new_cart;
    double duration_ms;
    int status;
    i64 sample_rate = 1;  ///< how many real events this one stands for
    bool failed() const { return status >= 500; }
};
inline const std::string NEEDLE_CUSTOMER = "cust_4242", NEEDLE_BUILD = "build_7f3a";

/// The value of one field as text, so that any field can be grouped by.
inline std::string field_of(const Event& e, const std::string& field) {
    if (field == "endpoint") return e.endpoint;
    if (field == "customer_id") return e.customer_id;
    if (field == "build_id") return e.build_id;
    if (field == "region") return e.region;
    if (field == "flag_new_cart") return repr(e.flag_new_cart);
    if (field == "status") return repr(e.status);
    throw std::invalid_argument("no such field: " + field);
}

inline std::vector<Event> make_events(int n = 60'000, i64 seed = 0) {
    Random rng(seed);
    std::vector<std::string> endpoints = {"search",  "items",  "cart",    "checkout",  "login",
                                          "profile", "orders", "reviews", "recommend", "inventory",
                                          "price",   "ship",   "pay",     "refund",    "admin/export"};
    for (std::string& e : endpoints) e = "/api/v1/" + e;
    const std::vector<double> weights = {30, 25, 15, 5, 8, 5, 4, 3, 2, 1, 1, 0.5, 0.3, 0.1, 0.05};
    const std::vector<std::string> builds = {"build_1c2d", "build_9e01", NEEDLE_BUILD},
                                   regions = {"us-east", "us-west", "eu-west", "ap-south"};
    std::vector<Event> out;
    for (int i = 0; i < n; ++i) {
        Event e;
        e.ts = 1'700'000'000 + i * 0.05;
        e.customer_id = rng.random() > 0.0015 ? f("cust_{:04d}", rng.randrange(5000)) : NEEDLE_CUSTOMER;
        e.endpoint = rng.choices(endpoints, weights)[0];
        e.build_id = rng.choice(builds);
        e.region = rng.choice(regions);
        e.flag_new_cart = rng.random() < 0.2;
        e.duration_ms = round_to(std::exp(rng.gauss(std::log(40), 0.7)), 1);
        const bool broken = e.customer_id == NEEDLE_CUSTOMER && e.build_id == NEEDLE_BUILD;
        e.status = rng.random() < (broken ? 0.6 : 0.003) ? 503 : 200;
        out.push_back(e);
    }
    return out;
}

/// Keep each event with probability 1/rate.
inline std::vector<Event> uniform_sample(const std::vector<Event>& events, i64 rate, i64 seed = 1) {
    Random rng(seed);
    std::vector<Event> kept;
    for (const Event& e : events)
        if (rng.random() < 1 / static_cast<double>(rate)) {
            kept.push_back(e);
            kept.back().sample_rate = rate;
        }
    return kept;
}

/// Per key (endpoint, status): rate = max(1, count / target). Errors (status >= 500) are always
/// kept. In production the counts come from the previous window.
inline std::vector<Event> dynamic_sample(const std::vector<Event>& events, i64 target_per_key, i64 seed = 1) {
    using Key = std::pair<std::string, int>;
    Dict<Key, i64> counts;
    for (const Event& e : events) ++counts[{e.endpoint, e.status}];
    Random rng(seed);
    std::vector<Event> kept;
    for (const Event& e : events) {
        const i64 rate = e.failed() ? 1 : std::max<i64>(1, counts.at({e.endpoint, e.status}) / target_per_key);
        if (rng.random() < 1 / static_cast<double>(rate)) {
            kept.push_back(e);
            kept.back().sample_rate = rate;
        }
    }
    return kept;
}

/// Estimated number of real events per value of `field`: each kept event counts sample_rate times.
inline Dict<std::string, double> estimate_counts(const std::vector<Event>& kept, const std::string& field) {
    Dict<std::string, double> estimate;
    for (const Event& e : kept) estimate[field_of(e, field)] += static_cast<double>(e.sample_rate);
    return estimate;
}
inline Dict<std::string, double> exact_counts(const std::vector<Event>& events, const std::string& field) {
    Dict<std::string, double> counts;
    for (const Event& e : events) counts[field_of(e, field)] += 1;
    return counts;
}
inline double total_weight(const std::vector<Event>& kept) {
    double sum = 0;
    for (const Event& e : kept) sum += static_cast<double>(e.sample_rate);
    return sum;
}
inline std::vector<Event> failures(const std::vector<Event>& events) {
    std::vector<Event> out;
    for (const Event& e : events)
        if (e.failed()) out.push_back(e);
    return out;
}

struct Suspect {
    double lift;
    std::string field, value;
};
/// For each field value: lift = share of (weighted) errors / share of (weighted) traffic. The
/// "BubbleUp" idea: the values most over-represented among errors are the suspects.
inline std::vector<Suspect> find_needle(const std::vector<Event>& kept, double min_errors = 3) {
    const std::vector<Event> errors = failures(kept);
    const double all = total_weight(kept), failed = total_weight(errors);
    std::vector<Suspect> suspects;
    for (const char* field : {"customer_id", "build_id", "region", "endpoint", "flag_new_cart"}) {
        const auto traffic = estimate_counts(kept, field), seen = exact_counts(errors, field);
        for (const auto& [value, weight] : estimate_counts(errors, field))
            if (seen.at(value) >= min_errors)  // evidence = errors actually kept, not their weight
                suspects.push_back({(weight / failed) / (traffic.at(value) / all), field, value});
    }
    std::stable_sort(suspects.begin(), suspects.end(),
                     [](const Suspect& a, const Suspect& b) { return a.lift > b.lift; });
    return suspects;
}

/// Size of the event as compact JSON.
inline std::size_t event_bytes(const Event& e) {
    const Json json = Json::object({{"ts", e.ts},
                                    {"endpoint", e.endpoint},
                                    {"customer_id", e.customer_id},
                                    {"build_id", e.build_id},
                                    {"region", e.region},
                                    {"flag_new_cart", e.flag_new_cart},
                                    {"duration_ms", e.duration_ms},
                                    {"status", e.status}});
    return json.dump({-1, ",", ":", false, true}).size();
}

}  // namespace observability
