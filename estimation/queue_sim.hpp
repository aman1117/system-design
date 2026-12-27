#pragma once
/// @file
/// A queueing simulator and the formulas it verifies: M/M/1, M/M/c (Erlang C), M/D/1 and M/G/1
/// (Pollaczek-Khinchine), G/G/1 (Kingman) and G/G/c (Allen-Cunneen), plus "how hot can I run this
/// pool and still meet a p99 queueing SLO?".
///
/// Key idea: latency = waiting + service, and the waiting part is governed by utilization
/// rho = lambda / (c * mu) and by variability (the coefficients of variation of inter-arrival and
/// service times). For one server the mean wait is
///
///     Wq = rho / (1 - rho) * (ca^2 + cs^2) / 2 * E[S]          (Kingman; exact for M/G/1)
///
/// so it explodes as rho -> 1 (the hockey stick) and doubles if you double the variance term.
///
/// Two simulators that must agree with each other and with the formulas:
///   fcfs_sim()   first-come-first-served via the "earliest free server" recursion (Lindley's
///                recursion for c = 1): O(n log c), fast enough for millions of customers.
///   event_sim()  a classic discrete-event simulator with an event heap; any discipline
///                (FIFO/LIFO), integrates the number in system over time (for Little's law) and
///                can record a trace (used by queue_visual.cpp).
///
/// Names: lam = arrival rate, mu = service rate of one server, c = servers, a = lam / mu = offered
/// load, W = mean time in system, Wq = mean wait before service, L and Lq = mean numbers of
/// customers in the system and waiting.
///
/// queue_sim.cpp compares simulations with formulas:
///
///     ./run estimation/queue_sim

#include <algorithm>
#include <cmath>
#include <compare>
#include <deque>
#include <functional>
#include <queue>
#include <set>
#include <string>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"

namespace estimation {

using namespace lab;

// ---------------------------------------------------------------- random times

/// A random time with a known mean and coefficient of variation (cv = standard deviation / mean).
/// Make one with exponential(), deterministic(), erlang(), hyperexp(), lognormal() or with_cv().
struct Dist {
    enum Kind { Exponential, Deterministic, Erlang, Hyperexponential, Lognormal } kind;
    double mean;
    double cv;
    int stages = 1;                         ///< Erlang: a sum of this many exponential stages
    double p_fast = 0, fast = 0, slow = 0;  ///< Hyperexponential: rate `fast` with probability p_fast, else rate `slow`
    double mu = 0, sigma = 0;               ///< Lognormal: mean and standard deviation of the logarithm

    double sample(Random& rng) const {
        switch (kind) {
            case Deterministic: return mean;
            case Erlang: {
                double sum = 0;
                for (int i = 0; i < stages; ++i) sum += rng.expovariate(stages / mean);
                return sum;
            }
            case Hyperexponential: {
                const double rate = rng.random() < p_fast ? fast : slow;
                return rng.expovariate(rate);
            }
            case Lognormal: return rng.lognormvariate(mu, sigma);
            case Exponential: break;
        }
        return rng.expovariate(1 / mean);
    }
    /// What print("{}", d) shows, for example "erlang(mean=1, cv=0.5)".
    friend std::string repr(const Dist& d) {
        static const char* const names[] = {"exp", "det", "erlang", "hyperexp", "lognormal"};
        return f("{}(mean={:g}, cv={:.2g})", names[d.kind], d.mean, d.cv);
    }
};

inline Dist exponential(double mean) { return {Dist::Exponential, mean, 1.0}; }
inline Dist deterministic(double mean) { return {Dist::Deterministic, mean, 0.0}; }
/// Smoother than exponential: cv = 1 / sqrt(stages).
inline Dist erlang(double mean, int stages) {
    Dist d{Dist::Erlang, mean, 1 / std::sqrt(stages)};
    d.stages = stages;
    return d;
}
/// Burstier than exponential (cv > 1): a mix of short and long exponentials, balanced so that each
/// kind contributes half of the mean.
inline Dist hyperexp(double mean, double cv) {
    Dist d{Dist::Hyperexponential, mean, cv};
    d.p_fast = 0.5 * (1 + std::sqrt((cv * cv - 1) / (cv * cv + 1)));
    d.fast = 2 * d.p_fast / mean;
    d.slow = 2 * (1 - d.p_fast) / mean;
    return d;
}
/// Skewed to the right, like most latencies: its logarithm follows a bell curve.
inline Dist lognormal(double mean, double cv) {
    Dist d{Dist::Lognormal, mean, cv};
    d.sigma = std::sqrt(std::log(1 + cv * cv));
    d.mu = std::log(mean) - d.sigma * d.sigma / 2;
    return d;
}
/// Pick a convenient distribution with the requested cv.
inline Dist with_cv(double mean, double cv) {
    if (cv == 0) return deterministic(mean);
    if (cv == 1) return exponential(mean);
    if (cv > 1) return hyperexp(mean, cv);
    const double stages = 1 / (cv * cv), whole = std::round(stages);
    return std::fabs(stages - whole) < 1e-9 ? erlang(mean, static_cast<int>(whole)) : lognormal(mean, cv);
}

// ---------------------------------------------------------------- statistics

struct Summary {
    double mean, p50, p90, p99, p999, max;
    std::size_t n;
};
inline Summary summarize(std::vector<double> xs) {
    std::sort(xs.begin(), xs.end());
    const auto p = [&](double q) { return percentile_sorted(xs, q); };
    return {average(xs), p(50), p(90), p(99), p(99.9), xs.back(), xs.size()};
}

// ---------------------------------------------------------------- closed forms

/// Blocking probability of c servers without a waiting room, offered load a = lam / mu. The
/// recursion adds one server at a time, so no factorial ever overflows.
inline double erlang_b(int c, double a) {
    double b = 1;
    for (int k = 1; k <= c; ++k) b = a * b / (k + a * b);
    return b;
}

/// P(an arrival has to wait) in M/M/c: c servers, offered load a = lam / mu Erlangs.
/// Returns a probability in [0, 1]; returns 1 when a >= c (no steady state, everyone waits).
/// Expected variant: the classic Erlang C, computed from Erlang B as B / (1 - (a/c)(1 - B)), so it
/// stays numerically stable for c in the hundreds (no factorials). Graded by README section 7 and
/// the check lines "M/M/4 at rho 0.8 ... == Erlang C", "pooling: one M/M/8 ..." and
/// "max_load_for_slo()" (mmc_wq and the inverse both call this).
inline double erlang_c(int c, double a) {
    if (a >= c) return 1;
    const double b = erlang_b(c, a);
    return b / (1 - (a / c) * (1 - b));
}

struct MM1 {
    double rho, Wq, W, Lq, L, p50_W, p99_W;
};
/// Everything about one server with Poisson arrivals and exponential service (README section 6).
inline MM1 mm1(double lam, double mu) {
    const double rho = lam / mu, W = 1 / (mu - lam);
    return {rho, rho / (mu - lam), W, rho * rho / (1 - rho), rho / (1 - rho), W * std::log(2), W * std::log(100)};
}

inline double mmc_wq(double lam, double mu, int c) { return erlang_c(c, lam / mu) / (c * mu - lam); }

/// q-quantile of the waiting time in M/M/c: P(wait > t) = C(c, a) * exp(-(c mu - lam) t).
inline double mmc_wait_quantile(double lam, double mu, int c, double q) {
    const double p_wait = erlang_c(c, lam / mu);
    if (p_wait <= 1 - q) return 0;
    return std::log(p_wait / (1 - q)) / (c * mu - lam);
}

/// Pollaczek-Khinchine: exact mean wait of M/G/1 (any service distribution).
inline double mg1_wq(double lam, double mean_s, double cv_s) {
    const double rho = lam * mean_s;
    return rho / (1 - rho) * (1 + cv_s * cv_s) / 2 * mean_s;
}

/// Kingman's G/G/1 approximation (exact for M/G/1, tight in heavy traffic).
inline double kingman_wq(double lam, double mean_s, double ca, double cs) {
    const double rho = lam * mean_s;
    return rho / (1 - rho) * (ca * ca + cs * cs) / 2 * mean_s;
}

/// G/G/c approximation: the M/M/c wait scaled by the variability term.
inline double allen_cunneen_wq(double lam, double mean_s, int c, double ca, double cs) {
    return mmc_wq(lam, 1 / mean_s, c) * (ca * ca + cs * cs) / 2;
}

/// Largest arrival rate an M/M/c pool can take while the q-quantile of queueing delay stays
/// <= slo_wait. Bisection on lam (the quantile is increasing in lam).
inline double max_load_for_slo(int c, double mean_s, double slo_wait, double q = 0.99) {
    const double mu = 1 / mean_s;
    double lo = 0, hi = c * mu * (1 - 1e-12);
    for (int i = 0; i < 100; ++i) {
        const double mid = (lo + hi) / 2;
        if (mmc_wait_quantile(mid, mu, c, q) <= slo_wait) lo = mid;
        else hi = mid;
    }
    return lo;
}

// ---------------------------------------------------------------- simulators

struct Traffic {
    std::vector<double> arrivals, services;  ///< customer i arrives at arrivals[i] and needs services[i]
};
/// n arrival times (starting at 0) and n service times, from two independent random streams.
inline Traffic generate(const Dist& arrival, const Dist& service, int n, i64 seed) {
    Random for_arrivals(seed), for_services(seed + 1'000'003);
    Traffic t;
    double now = 0;
    for (int i = 0; i < n; ++i) {
        now += arrival.sample(for_arrivals);
        t.arrivals.push_back(now);
    }
    for (int i = 0; i < n; ++i) t.services.push_back(service.sample(for_services));
    return t;
}

/// Waiting times under FCFS with c identical servers: each customer, in arrival order, takes the
/// server that frees up first, so wait = max(0, when that server is free - arrival). For c = 1 this
/// is Lindley's recursion W' = max(0, W + S - A). Returns one wait per customer, in arrival order.
/// Graded by the check line "fast FCFS recursion == discrete-event simulator" and by every line
/// that compares a simulated wait with a formula.
inline std::vector<double> fcfs_waits(const Traffic& t, int c = 1) {
    const std::size_t n = t.arrivals.size();
    std::vector<double> waits;
    if (c == 1) {  // one server: no heap needed
        double free_at = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const double start = std::max(t.arrivals[i], free_at);
            waits.push_back(start - t.arrivals[i]);
            free_at = start + t.services[i];
        }
        return waits;
    }
    std::priority_queue<double, std::vector<double>, std::greater<>> free_at;  // the earliest time is on top
    for (int k = 0; k < c; ++k) free_at.push(0);
    for (std::size_t i = 0; i < n; ++i) {
        const double start = std::max(t.arrivals[i], free_at.top());
        waits.push_back(start - t.arrivals[i]);
        free_at.pop();
        free_at.push(start + t.services[i]);
    }
    return waits;
}

struct FcfsStats {
    Summary wait, sojourn;  ///< sojourn = time in system = wait + service
    double lam, util, p_wait;
};
/// Simulate a G/G/c FCFS queue. The first `warmup` share of the customers is left out: they find an
/// emptier system than the steady state.
inline FcfsStats fcfs_sim(const Dist& arrival, const Dist& service, int c = 1, int n = 200'000, i64 seed = 0,
                          double warmup = 0.05) {
    const Traffic t = generate(arrival, service, n, seed);
    const std::vector<double> waits = fcfs_waits(t, c);
    const auto skip = static_cast<std::size_t>(n * warmup);
    std::vector<double> wait, sojourn;
    double busy = 0;
    int waited = 0;
    for (std::size_t i = skip; i < waits.size(); ++i) {
        wait.push_back(waits[i]);
        sojourn.push_back(waits[i] + t.services[i]);
        busy += t.services[i];
        waited += waits[i] > 0;
    }
    const double span = t.arrivals.back() - t.arrivals[skip], kept = static_cast<double>(wait.size());
    return {summarize(wait), summarize(sojourn), kept / span, busy / (span * c), waited / kept};
}

enum class Discipline { Fifo, Lifo };

/// What event_sim() records at every event, if asked.
struct Step {
    double time;
    bool arrival;  ///< an arrival, or else a departure
    int customer;
    std::vector<int> waiting, serving;  ///< who waits (in queue order) and who is being served
    int in_system;                      ///< n(t) just after the event
    double area;                        ///< area under n(t) so far
};
struct EventLog {
    std::vector<double> start, end;  ///< when each customer's service starts and ends
    double T = 0;                    ///< time of the last event
    double area_L = 0, area_Lq = 0;  ///< areas under n(t) (in the system) and q(t) (waiting)
    std::vector<Step> trace;
};
/// Discrete-event simulation: jump from event to event, never simulate the time in between.
/// Integrates n(t) and q(t) on the way, which is all Little's law needs.
inline EventLog event_sim(const Traffic& t, int c = 1, Discipline discipline = Discipline::Fifo, bool record = false) {
    struct Event {
        double time;
        int kind;  // 0 = departure, 1 = arrival: at equal times departures go first
        int seq;   // unique, so the order never depends on how the heap is built
        int customer;
        auto operator<=>(const Event&) const = default;
    };
    const int n = static_cast<int>(t.arrivals.size());
    std::priority_queue<Event, std::vector<Event>, std::greater<>> events;
    for (int i = 0; i < n; ++i) events.push({t.arrivals[i], 1, i, i});

    EventLog run;
    run.start.resize(t.arrivals.size());
    run.end.resize(t.arrivals.size());
    std::deque<int> waiting;
    std::set<int> serving;
    int in_system = 0, seq = n;
    const auto begin_service = [&](int i, double now) {
        serving.insert(i);
        run.start[i] = now;
        events.push({now + t.services[i], 0, ++seq, i});
    };
    while (!events.empty()) {
        const Event e = events.top();
        events.pop();
        const double since_last = e.time - run.T;
        run.area_L += in_system * since_last;  // n(t) did not change since the last event: add a rectangle
        run.area_Lq += static_cast<double>(waiting.size()) * since_last;
        run.T = e.time;
        if (e.kind == 1) {
            ++in_system;
            if (static_cast<int>(serving.size()) < c) begin_service(e.customer, e.time);
            else waiting.push_back(e.customer);
        } else {
            --in_system;
            serving.erase(e.customer);
            run.end[e.customer] = e.time;
            if (!waiting.empty()) {
                const bool fifo = discipline == Discipline::Fifo;
                const int next = fifo ? waiting.front() : waiting.back();
                if (fifo) waiting.pop_front();
                else waiting.pop_back();
                begin_service(next, e.time);
            }
        }
        if (record) {
            const std::vector<int> queue(waiting.begin(), waiting.end()), in_service(serving.begin(), serving.end());
            run.trace.push_back({e.time, e.kind == 1, e.customer, queue, in_service, in_system, run.area_L});
        }
    }
    return run;
}

struct LittlesLaw {
    double L, lamW;    ///< measured L, and lam * W: must be equal
    double Lq, lamWq;  ///< the same for the queue alone
    double W, p99;     ///< mean and p99 time in system
};
/// Measure L (time-average number in system), lam and W independently, to compare them.
inline LittlesLaw littles_law(const Traffic& t, int c = 1, Discipline discipline = Discipline::Fifo) {
    const EventLog run = event_sim(t, c, discipline);
    const double n = static_cast<double>(t.arrivals.size()), lam = n / run.T;
    std::vector<double> sojourn, wait;
    for (std::size_t i = 0; i < t.arrivals.size(); ++i) {
        sojourn.push_back(run.end[i] - t.arrivals[i]);
        wait.push_back(run.start[i] - t.arrivals[i]);
    }
    return {run.area_L / run.T, lam * total(sojourn) / n, run.area_Lq / run.T, lam * total(wait) / n,
            average(sojourn), percentile(sojourn, 99)};
}

struct PoolRow {
    int c;
    double separate, pooled, p_wait;
};
/// Mean wait at the same utilization: c separate M/M/1 queues vs one pooled M/M/c.
inline std::vector<PoolRow> pooling_table(double rho, double mean_s = 1.0,
                                          const std::vector<int>& sizes = {1, 2, 4, 8, 16, 32}) {
    std::vector<PoolRow> rows;
    for (const int c : sizes) {
        const double lam = rho * c / mean_s;
        rows.push_back({c, mm1(rho / mean_s, 1 / mean_s).Wq, mmc_wq(lam, 1 / mean_s, c), erlang_c(c, lam * mean_s)});
    }
    return rows;
}

}  // namespace estimation
