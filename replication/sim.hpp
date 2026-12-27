#pragma once
/// @file
/// Simulated time: the event queue under leaderless.hpp and membership.hpp.
///
/// A simulation is a list of entries "at time t, do this". Take the earliest entry, set the clock to
/// its time, run it (it usually adds more entries), and repeat. Nothing sleeps, so a day of cluster
/// time takes seconds, and the same seed always gives exactly the same run.

#include <algorithm>
#include <functional>
#include <utility>
#include <vector>

#include "common/fmt.hpp"

namespace replication {

using namespace lab;

class Sim {
  public:
    using Action = std::function<void()>;

    double now = 0;  ///< ms

    void at(double t, Action action) {
        queue_.push_back({t, added_++, std::move(action)});
        std::push_heap(queue_.begin(), queue_.end(), later);
    }
    void after(double delay, Action action) { at(now + delay, std::move(action)); }

    /// Run events until done() is true, but for at most `timeout` ms. Returns whether it was done.
    template <class Done>
    bool run_until(Done done, double timeout) {
        const double deadline = now + timeout;
        while (!done())
            if (!step(deadline)) return false;
        return true;
    }
    /// Run every event up to time `t_end`.
    void run_to(double t_end) {
        while (step(t_end)) {
        }
    }
    void run_for(double dt) { run_to(now + dt); }

  private:
    struct Entry {
        double t;
        u64 number;
        Action action;
    };
    /// Entries for the same time run in the order in which they were added.
    static bool later(const Entry& a, const Entry& b) { return a.t != b.t ? a.t > b.t : a.number > b.number; }

    /// Run the next event if it is due by `deadline`; otherwise only move the clock there.
    bool step(double deadline) {
        if (queue_.empty() || queue_.front().t > deadline) {
            now = deadline;
            return false;
        }
        std::pop_heap(queue_.begin(), queue_.end(), later);
        const Entry next = std::move(queue_.back());
        queue_.pop_back();
        now = next.t;
        next.action();
        return true;
    }

    std::vector<Entry> queue_;  // a heap with the earliest entry in front
    u64 added_ = 0;
};

}  // namespace replication
