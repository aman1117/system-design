#pragma once
/// @file
/// Graceful shutdown from scratch: what a rolling deploy does to requests when an instance is
/// killed abruptly, when it only drains, and when it goes lame duck first.
///
/// The key idea: stopping an instance races two things. The platform tells the load balancer to
/// stop sending it traffic, and that news takes time to arrive (Kubernetes endpoint updates reaching
/// kube-proxy and ingress controllers, a cloud load balancer's deregistration, every client-side
/// balancer's next refresh). Meanwhile the process receives SIGTERM. If it exits at once, its
/// in-flight requests die AND the requests the load balancer still routes to it are refused. If it
/// only stops accepting and drains, in-flight work finishes, but the still-arriving requests are
/// refused. Lame-duck mode fixes the race: on SIGTERM keep serving (readiness already failing, so
/// no NEW routing decisions pick it) for a pre-stop delay longer than the propagation delay, then
/// stop accepting, finish in-flight work within the grace period, and exit.
///
///     Kill        stop accepting = exit = T                              (no SIGTERM handling)
///     Drain       stop accepting = T, exit when idle or at T + grace
///     LameDuck    stop accepting = T + pre_stop, exit when idle or at T + grace
///                 (Kubernetes: a preStop sleep, then SIGTERM; the grace period, 30 s by
///                 default, counts from the start of termination, preStop included)
///
/// A request is *refused* if it reaches an instance that stopped accepting while the balancer still
/// routes to it, and *killed* if the process exits before it completes. `lb_retry` lets the
/// balancer retry a refused connection on another instance: safe, because the request never
/// started; a killed in-flight request is not safely retryable unless it is idempotent.
///
/// draining.cpp compares the policies: ./run reliability/draining

#include <algorithm>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace reliability {

using namespace lab;

enum class StopMode { Kill, Drain, LameDuck };

struct Shutdown {
    StopMode mode = StopMode::LameDuck;
    double pre_stop = 0.0;  ///< seconds the instance keeps accepting after termination (LameDuck)
    double grace = 30.0;    ///< seconds from termination until SIGKILL
    bool lb_retry = false;  ///< the balancer retries a refused connection elsewhere, once
};

struct DeployOptions {
    int n_instances = 4;
    double rate = 200.0;                                 ///< requests per second
    double step = 30.0;                                  ///< seconds between two replacements
    std::pair<double, double> propagation = {1.0, 3.0};  ///< the balancer hears of a termination this late (uniform)
    u64 seed = 0;
};
/// What happened to the requests of one rolling deploy.
struct Deploy {
    int total = 0, served = 0, refused = 0, killed = 0, retried = 0;
    double expected_refused = 0;  ///< by draining instances: rate share x propagation delay
    int failed() const { return refused + killed; }
};

/// Mostly short API calls, plus 3% long requests (uploads, reports, streams) of 2-8 s.
inline double service_time(Random& rng) {
    if (rng.random() < 0.03) return rng.uniform(2.0, 8.0);
    return 0.02 + rng.expovariate(1 / 0.1);
}

/// Replace every instance once, `step` seconds apart, with a surge instance ready before each old
/// one is terminated (maxSurge=1, maxUnavailable=0), under Poisson traffic.
inline Deploy rolling_deploy(const Shutdown& policy, const DeployOptions& o = {}) {
    constexpr double NEVER = std::numeric_limits<double>::infinity();
    struct Instance {
        double up;                 // the balancer routes to it from here
        double lb_until = NEVER;   // ... until here: it has heard of the termination
        double stop = NEVER;       // refuses new work from here
        double grace_end = NEVER;  // SIGKILL
    };
    Random rng(o.seed);
    Deploy r;
    std::vector<Instance> instances(static_cast<std::size_t>(o.n_instances), Instance{0.0});
    for (int k = 0; k < o.n_instances; ++k) {
        const double terminate = o.step * (k + 1);
        instances.push_back({terminate});  // the surge instance is ready
        Instance& old = instances[k];
        old.lb_until = terminate + rng.uniform(o.propagation.first, o.propagation.second);
        old.stop = terminate + (policy.mode == StopMode::LameDuck ? policy.pre_stop : 0.0);
        old.grace_end = terminate + (policy.mode == StopMode::Kill ? 0.0 : policy.grace);
        // The surge instance is already in rotation, so each of n + 1 instances gets rate/(n + 1).
        r.expected_refused += o.rate / (o.n_instances + 1) * std::max(0.0, old.lb_until - old.stop);
    }

    const double duration = o.step * (o.n_instances + 1);
    for (double t = rng.expovariate(o.rate); t < duration; t += rng.expovariate(o.rate)) {
        std::vector<int> targets, accepting;  // where the balancer may send it; who would take it
        for (int i = 0; i < std::ssize(instances); ++i) {
            if (t < instances[i].up || t >= instances[i].lb_until) continue;
            targets.push_back(i);
            if (t < instances[i].stop) accepting.push_back(i);
        }
        ++r.total;
        int i = rng.choice(targets);
        if (t >= instances[i].stop) {
            if (!policy.lb_retry || accepting.empty()) {
                ++r.refused;
                continue;
            }
            i = rng.choice(accepting);
            ++r.retried;
        }
        const double done = t + service_time(rng);
        ++(done > instances[i].grace_end ? r.killed : r.served);
    }
    return r;
}

// ---------------------------------------------------------------- comparisons

struct NamedPolicy {
    std::string name;
    Shutdown policy;
};
inline const std::vector<NamedPolicy> POLICIES = {
    {"kill on SIGTERM", {.mode = StopMode::Kill}},
    {"drain only", {.mode = StopMode::Drain}},
    {"drain + LB retries refused", {.mode = StopMode::Drain, .lb_retry = true}},
    {"lame duck, preStop 5 s", {.pre_stop = 5.0}},
    {"lame duck, preStop 1 s", {.pre_stop = 1.0}},
    {"lame duck, grace 6 s", {.pre_stop = 5.0, .grace = 6.0}}};

struct PolicyRow {
    std::string name;
    double refused = 0, killed = 0, total = 0;  ///< per rolling deploy, averaged over the seeds
};
inline std::vector<PolicyRow> policy_table(u64 seeds = 5) {
    std::vector<PolicyRow> rows;
    for (const auto& [name, policy] : POLICIES) {
        PolicyRow row{name};
        for (u64 s = 0; s < seeds; ++s) {
            const Deploy r = rolling_deploy(policy, {.seed = s});
            row.refused += r.refused, row.killed += r.killed, row.total += r.total;
        }
        row.refused /= seeds, row.killed /= seeds, row.total /= seeds;
        rows.push_back(row);
    }
    return rows;
}

/// Failed requests per deploy as the pre-stop delay grows, for one propagation range.
inline std::vector<double> pre_stop_sweep(const std::vector<double>& pre_stops, std::pair<double, double> propagation,
                                          u64 seeds = 5) {
    std::vector<double> failed;
    for (const double pre_stop : pre_stops) {
        double sum = 0;
        for (u64 s = 0; s < seeds; ++s)
            sum += rolling_deploy({.pre_stop = pre_stop}, {.propagation = propagation, .seed = s}).failed();
        failed.push_back(sum / seeds);
    }
    return failed;
}

}  // namespace reliability
