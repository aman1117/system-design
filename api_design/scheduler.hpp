#pragma once
/// @file
/// A tiny deterministic scheduler for interleaving concurrent requests, so races are reproducible.
///
/// Real servers run handlers on threads; a race happens when two handlers interleave between a
/// read and a write. Threads make that non-deterministic, so tests either miss the race or flake.
/// Here every "concurrent" actor is a coroutine: a function that can pause in the middle and
/// continue later. Every `co_await yield()` is a point where the scheduler may switch to another
/// actor. A seeded generator picks who runs next, so a seed IS an interleaving: the same seed
/// reproduces the same race, a different seed explores another.
///
///     Task<> client(Server& server, Request request) {
///         const Response r = co_await server.handle(request);  // may lose the CPU at each yield inside
///         ...
///     }
///
///     Scheduler sched(7);
///     sched.spawn(client(server, a));
///     sched.spawn(client(server, b));
///     sched.run();
///
/// `sched.now` counts steps, which we use as simulated time (lock timeouts, TTLs, backoff).
///
/// A coroutine outlives the statement that creates it, so it takes its own data by value; the
/// references it takes (a server, a log) must stay alive until run() returns.
///
///     ./run api_design/scheduler     (the demo, scheduler.cpp)

#include <coroutine>
#include <exception>
#include <optional>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace api_design {

using namespace lab;

namespace detail {
/// What every coroutine remembers while it is paused, whatever its result type.
struct Frame {
    std::coroutine_handle<> self;
    Frame* inner = nullptr;  // the task we wait for in `co_await task`
    std::exception_ptr error;

    /// Continue the innermost call. True if it paused, false if this call has finished.
    bool step() {
        for (;;) {
            if (inner) {
                if (inner->step()) return true;
                inner = nullptr;  // the call we waited for has returned: go on with our own code
            }
            self.resume();
            if (self.done()) return false;
            if (!inner) return true;
        }
    }
    std::suspend_always initial_suspend() noexcept { return {}; }  // nothing runs before the first step
    std::suspend_always final_suspend() noexcept { return {}; }    // keep the result until it is read
    void unhandled_exception() { error = std::current_exception(); }
};
template <class T> struct Result : Frame {
    std::optional<T> value;
    void return_value(T v) { value = std::move(v); }
    T take() {
        if (error) std::rethrow_exception(error);
        return std::move(*value);
    }
};
template <> struct Result<void> : Frame {
    void return_void() {}
    void take() {
        if (error) std::rethrow_exception(error);
    }
};
}  // namespace detail

/// A paused call that will return a T. Creating it runs nothing yet: each step() runs it up to the
/// next `co_await yield()`, its own or one inside a task it waits for.
template <class T = void> class Task {
  public:
    struct promise_type : detail::Result<T> {
        Task get_return_object() {
            this->self = std::coroutine_handle<promise_type>::from_promise(*this);
            return Task(this);
        }
    };
    Task(Task&& other) noexcept : frame_(std::exchange(other.frame_, nullptr)) {}
    Task& operator=(Task&& other) noexcept {
        std::swap(frame_, other.frame_);
        return *this;
    }
    ~Task() {
        if (frame_) frame_->self.destroy();
    }

    /// Run to the next pause. False if the function has returned (or thrown) instead.
    bool step() { return frame_->step(); }
    /// What a finished function returned; if it threw, this throws the same exception.
    T result() { return frame_->take(); }
    /// Run to the end with nobody else in between.
    T run() {
        while (step()) {}
        return result();
    }

    // `co_await task` in another coroutine: that one waits, and step() runs this one first.
    bool await_ready() const noexcept { return false; }
    template <class Caller> void await_suspend(std::coroutine_handle<Caller> caller) noexcept {
        caller.promise().inner = frame_;
    }
    T await_resume() { return result(); }

  private:
    explicit Task(promise_type* frame) : frame_(frame) {}
    promise_type* frame_;
};

/// `co_await yield()`: another actor may run here.
inline std::suspend_always yield() { return {}; }
/// `co_await sleep(n)`: give up the CPU n times (simulated waiting).
inline Task<> sleep(i64 steps) {
    for (i64 i = 0; i < steps; ++i) co_await yield();
}

/// Runs tasks one step at a time in a seeded random order.
class Scheduler {
  public:
    explicit Scheduler(u64 seed = 0) : rng_(seed) {}

    void spawn(Task<> task) { tasks_.push_back(std::move(task)); }

    /// Until every task has finished. Returns the number of steps taken.
    i64 run(i64 max_steps = 1'000'000) {
        while (!tasks_.empty() && now < max_steps) {
            const i64 i = rng_.randrange(static_cast<i64>(tasks_.size()));
            ++now;
            if (!tasks_[i].step()) {
                tasks_[i].result();  // an exception nobody caught stops the whole run
                tasks_.erase(tasks_.begin() + i);
            }
        }
        return now;
    }

    i64 now = 0;

  private:
    Random rng_;
    std::vector<Task<>> tasks_;
};

}  // namespace api_design
