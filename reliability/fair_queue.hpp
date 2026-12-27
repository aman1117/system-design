#pragma once
/// @file
/// Per-tenant fair queueing with Deficit Round Robin (DRR, Shreedhar and Varghese, SIGCOMM 1995),
/// and what it buys against a noisy neighbour compared with one shared FIFO queue.
///
/// The key idea: a shared FIFO serves tenants in proportion to how much they SEND, so a tenant that
/// floods the queue takes almost all of the capacity and makes everyone wait behind it. DRR keeps a
/// queue per tenant and visits the non-empty queues in round robin; on each visit a tenant earns a
/// `quantum` (times its weight) of credit, its "deficit", and may dequeue requests while their cost
/// fits in the credit. Unused credit carries over while the tenant stays backlogged, so requests of
/// different costs are handled fairly in O(1) per request (when quantum x weight >= the largest
/// request cost, the paper's condition; smaller quanta cost extra rounds). The result is max-min
/// fairness: tenants asking for less than their share get everything they ask for, and the rest is
/// split by weight. Over any interval in which two tenants stay backlogged, their weight-normalised
/// service differs by at most quantum + 2 x (max request cost) (the check tests it by brute force).
///
/// fair_queue.cpp prints what a flooder does to its neighbours: ./run reliability/fair_queue

#include <algorithm>
#include <deque>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/random.hpp"

namespace reliability {

using namespace lab;

struct Request {
    std::string tenant;
    double cost = 1;     ///< work units
    double sent_at = 0;  ///< seconds
};

/// Deficit Round Robin over per-tenant FIFO queues, each capped at `per_tenant_limit`.
class DRRQueue {
  public:
    explicit DRRQueue(double quantum = 3.0, Dict<std::string, double> weights = {},
                      std::optional<int> per_tenant_limit = {})
        : quantum_(quantum), weights_(std::move(weights)), limit_(per_tenant_limit) {}

    /// False (shed) if the tenant's own queue is full: a flood fills only its own.
    bool push(const Request& r) {
        Tenant& t = tenants_[r.tenant];
        if (limit_ && std::ssize(t.queue) >= *limit_) return false;
        if (t.queue.empty()) active_.push_back(r.tenant);
        t.queue.push_back(r);
        return true;
    }

    /// The next request to serve, or nothing if all queues are empty.
    std::optional<Request> pop() {
        while (!active_.empty()) {
            const std::string name = active_.front();
            Tenant& t = tenants_.at(name);
            if (!granted_) {
                t.deficit += quantum_ * weights_.get(name, 1.0);
                granted_ = true;
            }
            const Request next = t.queue.front();
            if (next.cost <= t.deficit) {
                t.queue.pop_front();
                t.deficit -= next.cost;
                if (t.queue.empty()) {  // an idle tenant keeps no credit
                    t.deficit = 0;
                    active_.pop_front();
                    granted_ = false;
                }
                return next;
            }
            active_.pop_front();  // not enough credit: next tenant's turn
            active_.push_back(name);
            granted_ = false;
        }
        return std::nullopt;
    }

    bool empty() const { return active_.empty(); }
    /// The tenants with waiting requests.
    std::set<std::string> backlogged() const { return {active_.begin(), active_.end()}; }

  private:
    struct Tenant {
        std::deque<Request> queue;
        double deficit = 0;  // credit in work units
    };
    double quantum_;
    Dict<std::string, double> weights_;
    std::optional<int> limit_;
    Dict<std::string, Tenant> tenants_;
    std::deque<std::string> active_;  // tenants with a non-empty queue, in visit order
    bool granted_ = false;            // has the tenant at the head had its quantum?
};

/// One shared FIFO with `limit` slots: the negative control.
class FifoQueue {
  public:
    explicit FifoQueue(std::optional<int> limit = {}) : limit_(limit) {}

    bool push(const Request& r) {
        if (limit_ && std::ssize(queue_) >= *limit_) return false;
        queue_.push_back(r);
        return true;
    }
    std::optional<Request> pop() {
        if (queue_.empty()) return std::nullopt;
        const Request next = queue_.front();
        queue_.pop_front();
        return next;
    }
    bool empty() const { return queue_.empty(); }
    std::set<std::string> backlogged() const {
        std::set<std::string> tenants;
        for (const Request& r : queue_) tenants.insert(r.tenant);
        return tenants;
    }

  private:
    std::optional<int> limit_;
    std::deque<Request> queue_;
};

// ---------------------------------------------------------------- how fair is it? brute force

struct ServiceStep {
    Dict<std::string, double> served;  ///< cumulative cost served per tenant
    std::set<std::string> before;      ///< tenants backlogged just before this pop
    std::set<std::string> after;       ///< tenants still backlogged just after it
};

/// Interleave pushes and pops on a queue: before each pop, push a random number (0-3) of the next
/// arrivals. Returns one step per pop.
template <class Queue>
std::vector<ServiceStep> service_trace(Queue queue, const std::vector<Request>& arrivals, int n_pops, Random rng) {
    Dict<std::string, double> served;
    std::vector<ServiceStep> trace;
    std::size_t i = 0;
    for (int p = 0; p < n_pops; ++p) {
        for (auto n = rng.randint(0, 3); n > 0; --n)
            if (i < arrivals.size()) queue.push(arrivals[i++]);
        const std::set<std::string> before = queue.backlogged();
        if (const auto r = queue.pop()) served[r->tenant] += r->cost;
        trace.push_back({served, before, queue.backlogged()});
    }
    return trace;
}

/// Brute force over every run of consecutive pops during which both tenants stay backlogged (an
/// interval may end with the pop that empties one of them): the largest
/// |service_a / w_a - service_b / w_b| gained within any sub-interval.
inline double max_unfairness(const std::vector<ServiceStep>& trace, const std::string& a, const std::string& b,
                             double wa = 1.0, double wb = 1.0) {
    double worst = 0, previous = 0;
    std::optional<double> lo, hi;  // extremes of the difference since both became backlogged
    for (const auto& [served, before, after] : trace) {
        const double d = served.get(a, 0.0) / wa - served.get(b, 0.0) / wb;
        if (before.count(a) && before.count(b)) {
            lo = std::min(lo.value_or(previous), d);  // an interval starts just before its first pop
            hi = std::max(hi.value_or(previous), d);
            worst = std::max(worst, *hi - *lo);
        }
        if (!(before.count(a) && before.count(b) && after.count(a) && after.count(b))) lo = hi = std::nullopt;
        previous = d;
    }
    return worst;
}

// ---------------------------------------------------------------- a flooder against quiet tenants

struct TenantOptions {
    double capacity = 200.0;  ///< work units per second: 100 req/s at the mean cost of 2
    double duration = 60.0;
    int queue_limit = 50;  ///< requests: in the shared queue, or per tenant with DRR
    double quantum = 3.0;
    Dict<std::string, double> weights = {};
    u64 seed = 0;
};
/// Per second, and the p99 of queueing + service latency in seconds.
struct TenantResult {
    double offered = 0, served = 0, shed = 0, p99 = 0;
};

/// Serve all arrivals (sorted by time) with one server of `capacity` units/s.
template <class Queue>
Dict<std::string, TenantResult> serve(Queue queue, const std::vector<Request>& arrivals, const TenantOptions& o) {
    Dict<std::string, TenantResult> stats;
    Dict<std::string, std::vector<double>> latencies;
    double free_at = 0;
    for (std::size_t i = 0; i < arrivals.size() || !queue.empty();) {
        const double next_arrival = i < arrivals.size() ? arrivals[i].sent_at : std::numeric_limits<double>::infinity();
        if (!queue.empty() && free_at <= next_arrival) {
            const Request r = *queue.pop();
            free_at = std::max(free_at, r.sent_at) + r.cost / o.capacity;
            if (free_at <= o.duration) {
                ++stats[r.tenant].served;
                latencies[r.tenant].push_back(free_at - r.sent_at);
            }
        } else {
            const Request& r = arrivals[i++];
            ++stats[r.tenant].offered;
            if (!queue.push(r)) ++stats[r.tenant].shed;
        }
    }
    for (auto& [tenant, s] : stats) {
        std::vector<double>& l = latencies[tenant];
        std::sort(l.begin(), l.end());
        s.p99 = l.empty() ? std::numeric_limits<double>::quiet_NaN()
                          : l[std::min(l.size() - 1, static_cast<std::size_t>(0.99 * static_cast<double>(l.size())))];
        s.offered /= o.duration, s.served /= o.duration, s.shed /= o.duration;
    }
    return stats;
}

/// Poisson arrivals per tenant (`rates` in req/s); each request costs 1, 2 or 3 work units. Policy
/// "fifo": one shared queue of `queue_limit` requests; "drr": a queue of `queue_limit` per tenant.
inline Dict<std::string, TenantResult> simulate_tenants(const std::string& policy,
                                                        const Dict<std::string, double>& rates,
                                                        const TenantOptions& o = {}) {
    Random rng(o.seed);
    std::vector<std::string> tenants = rates.keys();
    std::sort(tenants.begin(), tenants.end());
    std::vector<Request> arrivals;
    for (const std::string& tenant : tenants) {
        const double rate = rates.at(tenant);
        for (double t = rng.expovariate(rate); t < o.duration; t += rng.expovariate(rate))
            arrivals.push_back({tenant, static_cast<double>(1 + rng.below(3)), t});
    }
    std::sort(arrivals.begin(), arrivals.end(),
              [](const Request& a, const Request& b) { return a.sent_at < b.sent_at; });

    if (policy != "fifo" && policy != "drr") throw std::invalid_argument("unknown policy " + policy);
    const auto found = policy == "drr" ? serve(DRRQueue(o.quantum, o.weights, o.queue_limit), arrivals, o)
                                       : serve(FifoQueue(o.queue_limit), arrivals, o);
    Dict<std::string, TenantResult> result;  // in the order of `rates`
    for (const auto& [tenant, rate] : rates) result[tenant] = found.get(tenant);
    return result;
}

inline const Dict<std::string, double> NOISY = {{"flooder", 400.0}, {"a", 10.0}, {"b", 10.0}, {"c", 10.0}};

}  // namespace reliability
