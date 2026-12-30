#pragma once
/// @file
/// An open-loop load test: every request has its time on a schedule, whether or not earlier ones have been answered.
/// The latency counts from that time. A generator that waits for each answer sends almost nothing while the server
/// stalls, and so reports a good p99 for a server that kept everybody waiting (coordinated omission).

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/random.hpp"
#include "common/stats.hpp"
#include "projects/02-raft-kv/client.hpp"

namespace raftkv {

struct LoadOptions {
    double rate = 1000;  ///< requests per second
    double seconds = 10;
    double warm_up = 1;   ///< seconds before the measurement starts
    double writes = 0.5;  ///< share of writes
    int workers = 64;     ///< connections per server; at most this many requests are open at a time
    i64 seed = 1;
};

struct LoadResult {
    double offered = 0, throughput = 0;  ///< requests per second
    std::vector<double> reads, writes;   ///< latencies in ms, from the time on the schedule
    std::vector<double> from_send;       ///< the same requests, from the time they were really sent
    std::vector<double> lag;             ///< how late they were sent; more than a little: use more workers
    i64 requests = 0, errors = 0;
    double error_rate() const { return requests ? static_cast<double>(errors) / static_cast<double>(requests) : 0; }
};

inline LoadResult load_test(Cluster& cluster, const LoadOptions& o) {
    struct Request {
        double at;
        bool write;
        std::string key;
    };
    Random rng("load " + std::to_string(o.seed));
    std::vector<Request> plan;  // a Poisson process: the gaps are exponential
    for (double t = 0; t < 1000 * (o.warm_up + o.seconds);) {
        t += -std::log(1 - rng.random()) * 1000 / o.rate;
        plan.push_back({t, rng.random() < o.writes, "load" + std::to_string(rng.randrange(1000))});
    }

    LoadResult r;
    std::mutex m;
    std::atomic<std::size_t> next{0};
    std::atomic<int> leader{-1};
    const double start = now_ms() + 50;
    const auto worker = [&](int number) {
        Client client(cluster, f("load{}-{}-{:.0f}", number, o.seed, start), 7000 + number, leader, {1000, 3000, 0, 0});
        for (std::size_t i; (i = next++) < plan.size();) {
            const Request& q = plan[i];
            sleep_until_ms(start + q.at);
            Op op{"", q.write ? Kind::Put : Kind::Get, q.key};
            if (q.write) op.a = std::to_string(i);
            const bool ok = client.perform(op) == Outcome::Done;
            if (q.at < 1000 * o.warm_up) continue;
            const std::lock_guard lock(m);
            ++r.requests;
            if (!ok) {
                ++r.errors;
                continue;
            }
            (q.write ? r.writes : r.reads).push_back(*op.response - (start + q.at));
            r.from_send.push_back(*op.response - op.invoke);
            r.lag.push_back(op.invoke - (start + q.at));
        }
    };
    std::vector<std::thread> threads;
    for (int w = 0; w < o.workers; ++w) threads.emplace_back(worker, w);
    for (std::thread& t : threads) t.join();
    const double measured = (now_ms() - start) / 1000 - o.warm_up;
    r.offered = static_cast<double>(r.requests) / o.seconds;
    r.throughput = static_cast<double>(r.requests - r.errors) / measured;
    return r;
}

}  // namespace raftkv
