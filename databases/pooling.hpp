#pragma once
/// @file
/// Connection pooling: why 5,000 application threads must not each hold a database connection, and
/// how big the pool should be. A discrete-event simulation, no real database.
///
/// What it builds:
///   - `simulate_pool(arrival_rate, mean_tx_ms, pool_size)`: transactions arrive as a Poisson
///     process, each needs a connection for an exponentially distributed time (the transaction), and
///     waits in line when all `pool_size` connections are busy. It measures the mean number of busy
///     connections, the wait for a connection (mean and p99) and the utilization.
///   - `erlang_c(c, load)`: the closed-form probability of waiting in an M/M/c queue, to check the
///     simulation.
///   - `session_vs_transaction(...)`: session pooling (each client owns a server connection while it
///     is connected, PgBouncer's pool_mode=session or no pooler at all) vs transaction pooling (a
///     server connection is lent only for one transaction, pool_mode=transaction).
///
/// Key idea: Little's law. The number of connections *actually busy* is arrival rate x transaction
/// time (2,000 tx/s x 5 ms = 10), regardless of how many clients exist. A pool slightly larger than
/// that absorbs bursts; a pool 100x larger just costs memory, context switches and lock contention on
/// the database server.
///
///     ./run databases/pooling

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <queue>
#include <vector>

#include "common/random.hpp"
#include "common/stats.hpp"

namespace databases {

using namespace lab;

/// The smallest value with at least p percent of the values at or below it (nearest rank): with 100
/// values, p99 is the 99th in increasing order.
inline double nearest_rank(std::vector<double> values, double p) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    const auto rank = static_cast<std::int64_t>(std::ceil(p / 100 * static_cast<double>(values.size())));
    return values[static_cast<std::size_t>(
        std::clamp<std::int64_t>(rank - 1, 0, static_cast<std::int64_t>(values.size()) - 1))];
}

struct PoolStats {
    double mean_busy = 0;  ///< connections in use, on average over time
    double mean_wait_ms = 0;
    double p99_wait_ms = 0;
    double p_wait = 0;  ///< share of the transactions that had to wait
    double utilization = 0;
};
/// M/M/c queue of transactions waiting for one of `pool_size` connections. `arrival_rate` is in
/// transactions per second, `mean_tx_ms` the mean time a transaction holds a connection.
inline PoolStats simulate_pool(double arrival_rate, double mean_tx_ms, int pool_size, int n_tx = 40'000,
                               std::int64_t seed = 0) {
    Random rng(seed);
    const double mean_tx = mean_tx_ms / 1000;
    // When each connection becomes free, the earliest on top.
    std::priority_queue<double, std::vector<double>, std::greater<>> free_at;
    for (int i = 0; i < pool_size; ++i) free_at.push(0.0);
    double t = 0, busy_time = 0;
    std::vector<double> waits;
    for (int i = 0; i < n_tx; ++i) {
        t += rng.expovariate(arrival_rate);
        const double start = std::max(t, free_at.top());
        free_at.pop();
        const double service = rng.expovariate(1 / mean_tx);
        waits.push_back(start - t);
        busy_time += service;
        free_at.push(start + service);
    }
    const auto waited = static_cast<double>(std::count_if(waits.begin(), waits.end(), [](double w) { return w > 0; }));
    return {.mean_busy = busy_time / t,
            .mean_wait_ms = 1000 * average(waits),
            .p99_wait_ms = 1000 * nearest_rank(waits, 99),
            .p_wait = waited / n_tx,
            .utilization = busy_time / (t * pool_size)};
}

/// Erlang C: the probability that an arrival finds all c servers of an M/M/c queue busy and has to
/// wait. `load` is arrival rate x service time, the mean number of busy servers; it must be < c.
///
///     P(wait) = T / (1 + a + a^2/2! + ... + a^(c-1)/(c-1)! + T)   with a = load, T = a^c/c! * c/(c-a)
inline double erlang_c(int c, double load) {
    double term = 1, sum = 1;  // term = a^k / k!
    for (int k = 1; k < c; ++k) {
        term *= load / k;
        sum += term;
    }
    const double all_busy = term * load / c * c / (c - load);
    return all_busy / (sum + all_busy);
}

struct PoolingModes {
    int clients = 0;      ///< application threads
    double busy = 0;      ///< connections in use on average (Little's law)
    int session = 0;      ///< server connections with session pooling: one per client
    int transaction = 0;  ///< server connections with transaction pooling
};
/// Server connections needed by session pooling vs transaction pooling. Transaction pooling gets the
/// smallest pool in which at most `p_wait_target` of the transactions have to wait.
inline PoolingModes session_vs_transaction(int app_servers = 50, int threads_per_server = 100, double tx_per_s = 2000,
                                           double tx_ms = 5, double p_wait_target = 0.01) {
    const int clients = app_servers * threads_per_server;
    const double load = tx_per_s * tx_ms / 1000;
    int c = static_cast<int>(std::floor(load)) + 1;
    while (erlang_c(c, load) > p_wait_target) ++c;
    return {.clients = clients, .busy = load, .session = clients, .transaction = c};
}

}  // namespace databases
