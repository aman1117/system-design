#pragma once
/// @file
/// A bad network, on purpose. Every server reaches every other server through a Link: a small TCP proxy that can hold
/// the bytes back (a partition), slow them down, or break the connection.
///
/// While a direction is cut, its bytes wait and arrive after the cut ends. Real TCP does the same: it sends again until
/// somebody answers. So a server can receive messages that are seconds old. When a connection breaks, bytes on
/// their way are lost.

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common/net.hpp"
#include "projects/02-raft-kv/wire.hpp"

namespace raftkv {

/// The way from one server to another. Requests go forward and their replies come back on the same connection.
class Link {
  public:
    /// `target` gives the current port of the server at the other end, or 0 while it is down.
    explicit Link(std::function<int()> target) : target_(std::move(target)), accepting_([this] { accept_loop(); }) {}
    ~Link() { stop(); }
    Link(const Link&) = delete;
    Link& operator=(const Link&) = delete;

    int port() const { return listener_.port(); }
    void cut(bool forward, bool backward) {
        cut_[0] = forward;
        cut_[1] = backward;
    }
    /// Every piece of data arrives this much later, in both directions.
    void slow(double ms) { delay_ = ms; }
    /// Break all open connections.
    void reset() { ++generation_; }
    void heal() {
        cut(false, false);
        slow(0);
    }
    /// Bytes that arrived, forward and backward.
    i64 delivered() const { return delivered_; }

    void stop() {
        stopping_ = true;
        if (accepting_.joinable()) accepting_.join();
        for (Open& o : open_) o.thread.join();
        open_.clear();
    }

  private:
    struct Open {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    struct Pair {
        Socket from, to;
        int generation = 0;
        std::atomic<bool> dead{false};
    };

    void accept_loop() {
        while (!stopping_) {
            std::optional<Socket> s = listener_.accept(0.02);
            std::erase_if(open_, [](Open& o) {
                if (*o.done) o.thread.join();
                return !o.thread.joinable();
            });
            if (!s) continue;
            keep_private(*s);
            auto pair = std::make_shared<Pair>();
            pair->from = std::move(*s);
            pair->generation = generation_;
            auto done = std::make_shared<std::atomic<bool>>(false);
            open_.push_back({std::thread([this, pair, done] {
                                 serve(*pair);
                                 *done = true;
                             }),
                             done});
        }
    }
    bool over(const Pair& p) const { return stopping_ || p.dead || p.generation != generation_; }

    void serve(Pair& p) {
        while (cut_[0] && !over(p)) sleep_ms(2);  // nobody can connect through a partition
        const int port = target_();
        if (over(p) || port == 0) return p.from.close();
        try {
            p.to = Socket::connect("127.0.0.1", port, 0);
        } catch (const std::exception&) {
            return p.from.close();
        }
        keep_private(p.to);
        p.from.no_delay();
        p.to.no_delay();
        std::thread back([&] { pump(p, p.to, p.from, 1); });
        pump(p, p.from, p.to, 0);
        back.join();
        p.from.close();
        p.to.close();
    }

    /// Carry bytes in one direction until the connection ends.
    void pump(Pair& p, Socket& in, Socket& out, std::size_t direction) {
        struct Piece {
            double due;
            std::string bytes;
        };
        std::deque<Piece> waiting;
        bool ended = false;
        double last_due = 0;
        while (!over(p)) {
            if (cut_[direction]) {
                sleep_ms(2);
                continue;
            }
            while (!waiting.empty() && waiting.front().due <= now_ms()) {
                if (!out.send_all(waiting.front().bytes)) p.dead = true;
                delivered_ += static_cast<i64>(waiting.front().bytes.size());
                waiting.pop_front();
            }
            if (ended && waiting.empty()) break;
            if (ended || waiting.size() > 1000) {
                sleep_ms(1);
                continue;
            }
            if (!readable(in, waiting.empty() ? 20 : 1)) continue;
            std::string bytes = in.receive(1 << 16);
            if (bytes.empty()) {
                ended = true;
                continue;
            }
            last_due = std::max(last_due, now_ms() + delay_);  // never overtake: TCP keeps the order
            waiting.push_back({last_due, std::move(bytes)});
        }
        p.dead = true;
    }

    std::function<int()> target_;
    Listener listener_;
    std::array<std::atomic<bool>, 2> cut_{};
    std::atomic<double> delay_{0};
    std::atomic<int> generation_{0};
    std::atomic<i64> delivered_{0};
    std::atomic<bool> stopping_{false};
    std::vector<Open> open_;  // used by the accepting thread, and by stop() after that has ended
    std::thread accepting_;   // last: it uses everything above
};

}  // namespace raftkv
