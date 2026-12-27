#pragma once
/// @file
/// Metastable failure from scratch: a discrete-event simulation of a service whose overload outlives
/// its trigger, and of the mitigations that let it recover.
///
/// The setup (Bronson et al., "Metastable Failures in Distributed Systems", HotOS 2021):
///   - clients send new calls at `rate` req/s (Poisson); each attempt has a `timeout`; when it fires
///     the client gives up on that attempt and retries immediately, up to `max_attempts` attempts;
///   - one server works through a FIFO queue at `capacity` req/s (exponential service times) and does
///     NOT know that a client has given up, so it keeps serving dead requests;
///   - a trigger temporarily cuts capacity (a deploy, a GC storm, a noisy neighbour, a cache flush).
///
/// The key idea: before the trigger the system is stable at 70% utilisation. During the trigger the
/// queue grows until queueing delay > timeout. From then on every attempt times out, every timeout
/// becomes a retry, so the server sees up to `max_attempts` x the offered load, the queue keeps
/// growing and the server spends 100% of its time on requests nobody is waiting for. Removing the
/// trigger does not help: the retries are the sustaining effect. That is a metastable failure.
///
/// Mitigations compared:
///   "none"         the vulnerable system above
///   "no_retries"   control: same trigger, clients never retry -> recovers by itself
///   "budget"       clients retry only within a 10% retry budget (RetryBudget in resilience.hpp)
///   "shed"         the server drops requests whose deadline has passed before working on them, and
///                  rejects new ones at the door when the estimated queueing delay (queue length /
///                  capacity) exceeds `max_queue_delay` (half the client timeout); a rejected client
///                  cancels its timer and retries at once
///   "lifo"         adaptive LIFO: under overload serve the newest request first (fresh ones succeed)
///
/// goodput_curve() runs the same server without a trigger at increasing offered load: the
/// congestion-collapse curve.
///
/// metastable.cpp prints both tables: ./run reliability/metastable

#include <deque>
#include <numeric>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "common/random.hpp"
#include "reliability/resilience.hpp"  // Deadline, RetryBudget, MinHeap

namespace reliability {

using namespace lab;

inline const std::vector<std::string> MITIGATIONS = {"none", "no_retries", "budget", "shed", "lifo"};

struct Trigger {
    double from = 20.0, to = 30.0;  ///< seconds
    double factor = 0.4;            ///< what is left of the capacity in between
};
struct OverloadOptions {
    double duration = 120.0;               ///< seconds
    double rate = 70.0, capacity = 100.0;  ///< new calls per second, services per second
    double timeout = 1.0;                  ///< of one attempt
    int max_attempts = 4;
    std::optional<Trigger> trigger = Trigger{};
    double shed_cost = 0.05;  ///< dropping an expired request costs this share of its service time
    double budget_ratio = 0.1;
    double max_queue_delay = 0.5;  ///< admission control, in seconds of estimated waiting
    u64 seed = 0;
};
/// One entry per second.
struct OverloadSeries {
    std::vector<double> offered;   ///< new calls
    std::vector<double> arrivals;  ///< all attempts reaching the server
    std::vector<double> goodput;   ///< replies within the client's deadline
    std::vector<double> wasted;    ///< server seconds spent on requests the client had given up on
    std::vector<double> queue;     ///< length at the end of the second
    int most_attempts = 0;         ///< of any single call, over the whole run
};

/// The clients, the server and the event loop that connects them.
class OverloadSim {
  public:
    OverloadSim(const std::string& mitigation, const OverloadOptions& options)
        : o_(options),
          retries_on_(mitigation != "no_retries"),
          shed_(mitigation == "shed"),
          lifo_(mitigation == "lifo"),
          rng_(options.seed) {
        if (mitigation == "budget") budget_.emplace(o_.budget_ratio);
        const std::vector<double> zeros(static_cast<std::size_t>(o_.duration));
        series_ = {zeros, zeros, zeros, zeros, zeros, 0};
    }

    OverloadSeries run() {
        int calls = 0;
        for (double t = rng_.expovariate(o_.rate); t < o_.duration; t += rng_.expovariate(o_.rate))
            schedule(t, Kind::NewCall, calls++);
        answered_.assign(static_cast<std::size_t>(calls), false);
        for (int s = 0; s < static_cast<int>(o_.duration); ++s) schedule(s + 1 - 1e-9, Kind::Sample, s);

        while (!events_.empty()) {
            const Event e = pop_min(events_);
            if (e.t >= o_.duration) break;
            switch (e.kind) {
                case Kind::NewCall: new_call(e.t, e.id); break;
                case Kind::Arrive: arrive(e.t, e.id); break;
                case Kind::Done: done(e.t, e.id, e.service); break;
                case Kind::Timeout: timeout(e.t, e.id); break;
                case Kind::Sample: series_.queue[e.id] = static_cast<double>(queue_.size()); break;
            }
        }
        std::vector<int> per_call(static_cast<std::size_t>(calls));
        for (const Attempt& a : attempts_) series_.most_attempts = std::max(series_.most_attempts, ++per_call[a.call]);
        return series_;
    }

  private:
    enum class Kind { NewCall, Arrive, Done, Timeout, Sample };
    struct Event {
        double t;
        i64 order;  // ties: first scheduled, first handled
        Kind kind;
        int id;          // of a call (NewCall), of a second (Sample), else of an attempt
        double service;  // Done: the server time it took
        bool operator>(const Event& e) const { return std::tie(t, order) > std::tie(e.t, e.order); }
    };
    struct Attempt {
        Deadline deadline;
        int call, number;
        bool timer_on = true;  // until a rejection makes the client cancel it
    };

    void schedule(double t, Kind kind, int id, double service = 0) {
        events_.push({t, scheduled_++, kind, id, service});
    }
    double capacity_at(double t) const {
        const bool cut = o_.trigger && o_.trigger->from <= t && t < o_.trigger->to;
        return o_.capacity * (cut ? o_.trigger->factor : 1.0);
    }
    static std::size_t second(double t) { return static_cast<std::size_t>(t); }

    // ---- the client

    void new_call(double t, int call) {
        ++series_.offered[second(t)];
        if (budget_) budget_->record_request();
        send(t, call, 0);
    }
    void send(double t, int call, int number) {
        const int id = static_cast<int>(attempts_.size());
        attempts_.push_back({Deadline{t + o_.timeout}, call, number});
        schedule(t, Kind::Arrive, id);
        schedule(t + o_.timeout, Kind::Timeout, id);
    }
    void timeout(double t, int id) {
        if (attempts_[id].timer_on) retry(t, id);
    }
    void rejected(double t, int id) {
        attempts_[id].timer_on = false;  // one failure, one retry: not another one when the time is up
        retry(t, id);
    }
    /// A failed attempt becomes another one, unless the call was answered or the client may not retry.
    void retry(double t, int id) {
        const Attempt a = attempts_[id];
        if (answered_[a.call] || !retries_on_ || a.number + 1 >= o_.max_attempts) return;
        if (budget_ && !budget_->can_retry()) return;
        send(t + rng_.uniform(0, 0.01), a.call, a.number + 1);
    }

    // ---- the server

    void arrive(double t, int id) {
        ++series_.arrivals[second(t)];
        if (shed_ && static_cast<double>(queue_.size()) / capacity_at(t) > o_.max_queue_delay) {
            rejected(t, id);
            return;
        }
        queue_.push_back(id);
        if (!busy_) start_next(t);
    }
    void done(double t, int id, double service) {
        const Attempt& a = attempts_[id];
        if (a.deadline.expired(t)) {
            series_.wasted[second(t)] += service;
        } else if (!answered_[a.call]) {
            answered_[a.call] = true;
            ++series_.goodput[second(t)];
        }
        start_next(t);
    }
    /// Take the next request from the queue and start working on it.
    void start_next(double t) {
        busy_ = false;
        while (!queue_.empty()) {
            const bool newest_first = lifo_ && static_cast<double>(queue_.size()) > o_.capacity * 0.1;
            const int id = newest_first ? queue_.back() : queue_.front();
            if (newest_first) queue_.pop_back();
            else queue_.pop_front();
            const double service = rng_.expovariate(capacity_at(t));
            if (shed_ && attempts_[id].deadline.expired(t)) {  // nobody is waiting for it: drop it, cheaply
                t += service * o_.shed_cost;
                if (t < o_.duration) series_.wasted[second(t)] += service * o_.shed_cost;
                continue;
            }
            busy_ = true;
            schedule(t + service, Kind::Done, id, service);
            return;
        }
    }

    OverloadOptions o_;
    bool retries_on_, shed_, lifo_;
    std::optional<RetryBudget> budget_;
    Random rng_;
    OverloadSeries series_;

    MinHeap<Event> events_;
    i64 scheduled_ = 0;
    std::vector<Attempt> attempts_;
    std::vector<bool> answered_;  // per call: did a reply arrive in time?
    std::deque<int> queue_;       // attempts waiting at the server
    bool busy_ = false;
};

inline OverloadSeries simulate_overload(const std::string& mitigation = "none", const OverloadOptions& o = {}) {
    return OverloadSim(mitigation, o).run();
}

/// Mean of a per-second series over the seconds [from, to).
inline double mean_over(const std::vector<double>& per_second, std::ptrdiff_t from, std::ptrdiff_t to) {
    return std::accumulate(per_second.begin() + from, per_second.begin() + to, 0.0) / static_cast<double>(to - from);
}

/// Mean goodput over the last `last` seconds as a fraction of the offered rate.
inline double recovered(const OverloadSeries& s, double rate = 70.0, std::ptrdiff_t last = 30) {
    return mean_over(s.goodput, std::ssize(s.goodput) - last, std::ssize(s.goodput)) / rate;
}

/// Offered load (req/s) -> goodput (req/s) at steady state, no trigger.
inline std::vector<double> goodput_curve(const std::vector<double>& loads, const std::string& mitigation,
                                         double capacity = 100.0, double duration = 40.0, int warmup = 10,
                                         u64 seed = 1) {
    std::vector<double> goodput;
    for (const double load : loads) {
        const OverloadSeries s = simulate_overload(
            mitigation, {.duration = duration, .rate = load, .capacity = capacity, .trigger = {}, .seed = seed});
        goodput.push_back(mean_over(s.goodput, warmup, std::ssize(s.goodput)));
    }
    return goodput;
}

}  // namespace reliability
