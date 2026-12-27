#pragma once
/// @file
/// What a service boundary costs: availability, latency and dollars of a call graph, monolith vs
/// microservices, computed from first principles.
///
/// What it builds:
///   - Availability of a call tree. A request succeeds only if every service on its REQUIRED path is
///     up; an OPTIONAL dependency has a fallback (cached value, default, degraded page) and cannot
///     fail the request. tree_availability() is the closed form (a product over the required
///     nodes); brute_force_availability() enumerates every up/down state to prove it.
///   - Latency of a request that crosses `hops` service boundaries in sequence, or fans out to k
///     services in parallel, by simulation: each service does lognormal work; each remote hop adds
///     serialization + network + proxy time and, rarely, a slow hop (GC pause, retransmission). The
///     monolith does the same work with in-process calls.
///   - Fan-out tail: if each of k parallel calls is slow with probability p, the request is slow
///     with probability 1 - (1 - p)^k.
///   - A monthly cost model (compute, sidecars, per-service minimum footprint, cross-AZ traffic,
///     internet egress, storage, per-step orchestration charges) for a monolith vs microservices,
///     and the cost of orchestrating every request with a per-transition workflow service (the Prime
///     Video lesson).
///
/// Key idea: every boundary you draw multiplies availabilities, adds a tail, and sends bytes over a
/// wire someone bills you for. Draw boundaries where the org and the data need them.
///
/// The program is service_graph.cpp: ./run architecture/service_graph

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"

namespace architecture {

using namespace lab;

// ---------------------------------------------------------------- availability

struct Node {
    std::string name;
    double availability = 1;
    std::vector<Node> required;
    std::vector<Node> optional;  ///< these have a fallback

    /// This node, then the required subtrees, then the optional ones.
    std::vector<const Node*> all_nodes() const {
        std::vector<const Node*> out = {this};
        for (const auto* children : {&required, &optional})
            for (const Node& c : *children) {
                const auto below = c.all_nodes();
                out.insert(out.end(), below.begin(), below.end());
            }
        return out;
    }
};

/// All of them must be up: availabilities multiply.
inline double serial(const std::vector<double>& availabilities) {
    double p = 1;
    for (const double a : availabilities) p *= a;
    return p;
}

/// At least one of several redundant replicas is up (independent failures).
inline double parallel(const std::vector<double>& availabilities) {
    double all_down = 1;
    for (const double a : availabilities) all_down *= 1 - a;
    return 1 - all_down;
}

/// P(the request succeeds): the node itself and every required subtree must be up.
inline double tree_availability(const Node& node) {
    double below = 1;
    for (const Node& c : node.required) below *= tree_availability(c);
    return node.availability * below;
}

inline bool request_ok(const Node& node, const Dict<std::string, bool>& up) {
    if (!up.at(node.name)) return false;
    return std::all_of(node.required.begin(), node.required.end(), [&](const Node& c) { return request_ok(c, up); });
}

/// The same probability without any formula: add up the probability of every up/down state in which
/// the request succeeds (2^n states for n services).
inline double brute_force_availability(const Node& root) {
    const std::vector<const Node*> nodes = root.all_nodes();
    const std::size_t n = nodes.size();
    double total = 0;
    for (std::size_t state = 0; state < std::size_t{1} << n; ++state) {
        Dict<std::string, bool> up;
        double p = 1;
        for (std::size_t i = 0; i < n; ++i) {
            const bool alive = !(state >> (n - 1 - i) & 1);  // state 0: everything is up
            up[nodes[i]->name] = alive;
            p *= alive ? nodes[i]->availability : 1 - nodes[i]->availability;
        }
        if (request_ok(root, up)) total += p;
    }
    return total;
}

/// A checkout request: 6 required services and 4 optional ones (recommendations, reviews, ads,
/// loyalty) that degrade gracefully.
inline Node example_tree(double a = 0.999) {
    const auto leaf = [a](const char* name) { return Node{name, a, {}, {}}; };
    const Node pricing{"pricing", a, {leaf("tax")}, {}};
    const Node cart{"cart", a, {pricing}, {leaf("recommendations")}};
    return {"gateway", a, {leaf("auth"), cart, leaf("payments")}, {leaf("reviews"), leaf("ads"), leaf("loyalty")}};
}

// ---------------------------------------------------------------- latency

/// Times in milliseconds. "Lognormal" means: most calls take about the median, a few take several
/// times longer, and none is negative; sigma says how wide that spread is.
struct LatencyModel {
    double work_ms = 2.0;  ///< median work per service
    double work_sigma = 0.5;
    double hop_ms = 0.6;  ///< median cost of a remote call: serialize, network, proxies
    double hop_sigma = 0.4;
    double p_slow_hop = 0.002;  ///< rare slow hop: GC pause, retransmission, cold connection
    double slow_ms = 50.0;
    double inproc_ms = 0.002;  ///< an in-process function call
};

inline double one_call(const LatencyModel& m, Random& rng, bool remote) {
    double t = rng.lognormvariate(std::log(m.work_ms), m.work_sigma);
    if (!remote) return t + m.inproc_ms;
    t += rng.lognormvariate(std::log(m.hop_ms), m.hop_sigma);
    if (rng.random() < m.p_slow_hop) t += m.slow_ms;
    return t;
}

/// Latencies of n requests that run the same business logic as `hops` + 1 sequential steps.
/// remote = true puts a network boundary between consecutive steps (microservices), false keeps
/// them in one process.
inline std::vector<double> chain_latency(int hops, bool remote, int n, int seed, const LatencyModel& m = {}) {
    Random rng(seed);
    std::vector<double> out;
    for (int i = 0; i < n; ++i) {
        double t = rng.lognormvariate(std::log(m.work_ms), m.work_sigma);
        for (int h = 0; h < hops; ++h) t += one_call(m, rng, remote);
        out.push_back(t);
    }
    return out;
}

/// Measured share of requests that wait for at least one slow leaf out of k.
inline double fanout_slow_fraction(int k, double p, int n, int seed) {
    Random rng(seed);
    int slow = 0;
    for (int i = 0; i < n; ++i) {
        bool any = false;
        for (int leaf = 0; leaf < k && !any; ++leaf) any = rng.random() < p;
        slow += any;
    }
    return static_cast<double>(slow) / n;
}

/// The smallest measured value that at least q percent of the requests do not exceed ("nearest
/// rank": always a latency that really happened, never an average of two).
inline double nearest_rank(std::vector<double> xs, double q) {
    std::sort(xs.begin(), xs.end());
    const double rank = std::max(1.0, std::ceil(q / 100 * static_cast<double>(xs.size())));  // counted from 1
    return xs[static_cast<std::size_t>(rank) - 1];
}

// ---------------------------------------------------------------- cost

inline const double SECONDS_PER_MONTH = 30 * 24 * 3600;
inline const double HOURS_PER_MONTH = 730;

/// Approximate public list prices in dollars (AWS us-east-1 on-demand, rounded), for illustration
/// only; check current prices before you quote a number in a design review.
struct Prices {
    double vcpu_hour = 0.048;        ///< general-purpose instance, per vCPU-hour
    double cross_az_gb = 0.02;       ///< $0.01/GB charged on each side of an inter-AZ transfer
    double egress_gb = 0.09;         ///< internet egress, first pricing tier
    double storage_gb_month = 0.10;  ///< replicated block or database storage, per GB-month
    double transition = 0.000025;    ///< standard workflow service, per state transition
};

struct Architecture {
    std::string name;
    int services;
    double cpu_ms_per_request;    ///< business logic
    int internal_calls;           ///< RPCs per user request
    double cpu_ms_per_call;       ///< serialization + proxy CPU per RPC (both sides)
    double bytes_per_call;        ///< request + response
    double min_vcpu_per_service;  ///< floor: 3 replicas x 2 vCPU across 3 AZs, etc.
    double target_utilization;
    int transitions_per_request = 0;

    double floor_vcpu() const { return services * min_vcpu_per_service; }
};

struct Workload {
    double requests_per_s = 2000;
    double response_bytes = 30'000;
    double storage_gb = 5'000;
    double cross_az_fraction = 2.0 / 3;  ///< random routing over 3 AZs
};

/// One month in dollars, line by line.
struct Bill {
    double app = 0, rpc = 0, cross_az = 0, egress = 0, storage = 0, orchestration = 0;
    double vcpus = 0;  ///< size of the fleet (not dollars)

    std::vector<std::pair<std::string, double>> lines() const {
        return {{"compute (app)", app},     {"compute (RPC + sidecars)", rpc}, {"cross-AZ traffic", cross_az},
                {"internet egress", egress}, {"storage", storage},              {"orchestration", orchestration}};
    }
    double total() const { return app + rpc + cross_az + egress + storage + orchestration; }
};

/// CPU is priced by busy time: a rate times the work per request is the number of vCPUs busy at any
/// moment (2,000 req/s x 10 ms = 20 vCPU). Dividing by the target utilization gives the fleet, and
/// each service has a floor below which it cannot shrink.
inline Bill monthly_bill(const Architecture& a, const Workload& w, const Prices& p = {}) {
    const double requests = w.requests_per_s * SECONDS_PER_MONTH;
    const double app_vcpu = w.requests_per_s * a.cpu_ms_per_request / 1000;
    const double rpc_vcpu = w.requests_per_s * a.internal_calls * a.cpu_ms_per_call / 1000;
    const double app_share = app_vcpu / (app_vcpu + rpc_vcpu);
    const double internal_gb = requests * a.internal_calls * a.bytes_per_call / 1e9;
    Bill b;
    b.vcpus = std::max((app_vcpu + rpc_vcpu) / a.target_utilization, a.floor_vcpu());
    const double compute = b.vcpus * HOURS_PER_MONTH * p.vcpu_hour;
    b.app = compute * app_share;
    b.rpc = compute * (1 - app_share);
    b.cross_az = internal_gb * w.cross_az_fraction * p.cross_az_gb;
    b.egress = requests * w.response_bytes / 1e9 * p.egress_gb;
    b.storage = w.storage_gb * p.storage_gb_month;
    b.orchestration = requests * a.transitions_per_request * p.transition;
    return b;
}

inline const Architecture MONOLITH{.name = "modular monolith",
                                   .services = 1,
                                   .cpu_ms_per_request = 10,
                                   .internal_calls = 0,
                                   .cpu_ms_per_call = 0,
                                   .bytes_per_call = 0,
                                   .min_vcpu_per_service = 12,
                                   .target_utilization = 0.5};
/// The monolith autoscales one big pool at 50% CPU. Each of 12 small services keeps its own headroom
/// (N+1 replicas, independent spikes, per-service autoscaling lag), so the fleet averages a lower
/// 35%. MICRO_EQUAL_UTIL removes that assumption to isolate the rest.
inline const Architecture MICRO{.name = "microservices (12 services)",
                                .services = 12,
                                .cpu_ms_per_request = 10,
                                .internal_calls = 8,
                                .cpu_ms_per_call = 0.6,
                                .bytes_per_call = 6'000,
                                .min_vcpu_per_service = 6,
                                .target_utilization = 0.35};
inline const Architecture MICRO_EQUAL_UTIL = [] {
    Architecture a = MICRO;
    a.name = "microservices at 50% utilization";
    a.target_utilization = 0.5;
    return a;
}();

/// Dollars per month when every request runs `transitions` steps of a workflow service that bills
/// per state transition.
inline double orchestration_cost(double requests_per_s, int transitions, const Prices& p = {}) {
    return requests_per_s * SECONDS_PER_MONTH * transitions * p.transition;
}

}  // namespace architecture
