#pragma once
/// @file
/// Real-time delivery at scale: WebSocket connection servers + a pub/sub layer, the architecture of
/// most chat, presence, notification and collaborative-editing back ends.
///
///   ConnServerSpec / servers_needed   capacity model: how many connection servers for C
///                                     concurrent users, bound by connections (memory per
///                                     connection, file descriptors) or by outbound messages
///   Cluster                           users hold a persistent connection to one connection server;
///                                     a server subscribes to a channel's topic only while at least
///                                     one local member is online; publish() sends one copy per
///                                     subscribed server, which writes to each local member socket
///   reconnect_storm                   a connection server dies and its clients reconnect: no
///                                     backoff vs exponential backoff with full jitter, against a
///                                     cluster that can only complete so many TLS handshakes per
///                                     second
///
/// Key idea: a stateful connection tier scales on memory and fan-out, not on request rate.
/// Fan-out cost is (servers subscribed) + (sockets written), so routing a message only to servers
/// that host members, instead of broadcasting to every server, is what keeps the pub/sub tier
/// from growing quadratically with the fleet.
///
///     ./run networking/ws_fanout

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace networking {

using namespace lab;

// ---------------------------------------------------------------- how many connection servers?

/// One connection-server box. Every number is an assumption to replace with a
/// measurement from your own load test; the defaults are round, plausible values.
struct ConnServerSpec {
    double ram_gb = 64;
    double usable_frac = 0.5;          ///< the rest: OS, runtime, buffers for bursts
    double per_conn_kb = 32;           ///< kernel socket + TLS state + app session/subscriptions
    double max_fds = 1000000;          ///< per-process file-descriptor limit (raised from 1,024), one per connection
    double msgs_per_sec = 200000;      ///< outbound frames/s the box can encrypt and write
    double handshakes_per_sec = 5000;  ///< new TLS + WebSocket upgrades/s: the limit in reconnect_storm
};

struct Sizing {
    double conns_per_box = 0;
    double by_conns = 0, by_msgs = 0;  ///< boxes that each constraint asks for
    std::string binding;               ///< the constraint that needs more boxes
    int servers = 0;
};
/// Boxes needed by each constraint at target utilization, the binding one, plus `spare`
/// boxes (N+2) so one failure plus one deploy still fit.
inline Sizing servers_needed(double concurrent, double msgs_out_per_user_s, const ConnServerSpec& spec = {},
                             double target_util = 0.7, int spare = 2) {
    const double conns_by_memory = spec.ram_gb * 1024 * 1024 * spec.usable_frac / spec.per_conn_kb;
    Sizing s;
    s.conns_per_box = std::min(conns_by_memory, spec.max_fds) * target_util;
    s.by_conns = concurrent / s.conns_per_box;
    s.by_msgs = concurrent * msgs_out_per_user_s / (spec.msgs_per_sec * target_util);
    const int conns = static_cast<int>(std::ceil(s.by_conns)), msgs = static_cast<int>(std::ceil(s.by_msgs));
    s.binding = msgs > conns ? "fan-out cpu" : "memory/fds";
    s.servers = std::max(conns, msgs) + spare;
    return s;
}

// ---------------------------------------------------------------- connection servers + pub/sub

/// Connection servers + topic-based pub/sub, with brute-force-checkable delivery.
class Cluster {
  public:
    explicit Cluster(int n_servers, int seed = 0) : rng_(seed) {
        for (int s = 0; s < n_servers; ++s) every_server_.insert(s);
    }

    void join(const std::string& user, const std::string& channel) {
        members[channel].insert(user);
        channels_of_[user].insert(channel);
        if (const auto it = server_of.find(user); it != server_of.end()) attach(user, channel, it->second);
    }
    /// The user comes online on this server (-1: a random one, as behind a load balancer). Returns it.
    int connect(const std::string& user, int server = -1) {
        if (server < 0) server = static_cast<int>(rng_.below(static_cast<i64>(every_server_.size())));
        server_of[user] = server;
        for (const std::string& channel : channels_of_[user]) attach(user, channel, server);
        return server;
    }
    void disconnect(const std::string& user) {
        const int server = server_of.at(user);
        server_of.erase(user);
        for (const std::string& channel : channels_of_[user]) {
            std::set<std::string>& local = local_[{server, channel}];
            local.erase(user);
            if (local.empty()) subscribers_[channel].erase(server);  // the last local member left
        }
    }
    /// Deliver one message. broadcast = true models the naive design: every server gets a
    /// copy and filters locally. Returns the users written to, in delivery order.
    std::vector<std::string> publish(const std::string& channel, bool broadcast = false) {
        std::vector<std::string> delivered;
        for (const int server : broadcast ? every_server_ : subscribers_[channel]) {
            ++broker_msgs;
            for (const std::string& user : local_[{server, channel}]) {
                ++socket_writes;
                delivered.push_back(user);
            }
        }
        return delivered;
    }

    std::map<std::string, int> server_of;                  ///< online users and where they are connected
    std::map<std::string, std::set<std::string>> members;  ///< of each channel, online or not
    i64 broker_msgs = 0;                                   ///< copies sent from the pub/sub layer to servers
    i64 socket_writes = 0;

  private:
    void attach(const std::string& user, const std::string& channel, int server) {
        local_[{server, channel}].insert(user);
        subscribers_[channel].insert(server);
    }

    std::set<int> every_server_;
    Random rng_;
    std::map<std::string, std::set<std::string>> channels_of_;
    std::map<std::pair<int, std::string>, std::set<std::string>> local_;  ///< online members per (server, channel)
    std::map<std::string, std::set<int>> subscribers_;                    ///< servers with an online member
};

/// Expected number of distinct servers that host an online member, when each of `members` people is
/// online with probability `online` on a random one of S servers. One person misses a given server
/// with probability 1 - online/S, all of them with that to the power `members`, so
///
///     E[servers hit] = S (1 - (1 - online/S)^members)
///
/// This is the pub/sub copies per message with topic routing.
inline double expected_servers(int n_servers, int members, double online = 1) {
    return n_servers * (1 - std::pow(1 - online / n_servers, members));
}

struct Fanout {
    double topic = 0;      ///< mean broker -> server copies per message, measured
    double expected = 0;   ///< the same by formula
    double broadcast = 0;  ///< copies when every server gets every message
    double writes = 0;     ///< mean socket writes per message
};
/// Groups of group_size members, each member online with probability `online` on a random server;
/// one message per group.
inline Fanout fanout_experiment(int n_servers, int group_size, int n_groups = 300, double online = 0.6, int seed = 0) {
    Random rng(seed);
    Cluster cluster(n_servers, seed);
    const auto group = [](int g) { return "g" + std::to_string(g); };
    const auto user = [&](int g, int m) { return group(g) + "-u" + std::to_string(m); };
    for (int g = 0; g < n_groups; ++g)
        for (int m = 0; m < group_size; ++m) cluster.join(user(g, m), group(g));
    for (int g = 0; g < n_groups; ++g)
        for (int m = 0; m < group_size; ++m)
            if (rng.random() < online) cluster.connect(user(g, m));
    for (int g = 0; g < n_groups; ++g) cluster.publish(group(g));
    const auto per_message = [&](i64 count) { return static_cast<double>(count) / n_groups; };
    return {per_message(cluster.broker_msgs), expected_servers(n_servers, group_size, online),
            static_cast<double>(n_servers), per_message(cluster.socket_writes)};
}

// ---------------------------------------------------------------- reconnect storms

enum class Retry {
    fixed,  ///< every base_s = 1 s, no jitter: clients stay in lockstep
    jitter  ///< exponential backoff with full jitter: sleep uniform(0, min(cap, base * 2^attempt))
};
struct StormOptions {
    double base_s = 1, cap_s = 60;
    double step_s = 0.1;  ///< time advances in steps; an attempt takes one step
    double horizon_s = 600;
    int seed = 0;
};
struct Storm {
    std::vector<int> per_step;  ///< attempts in each step
    double step_s = 0;
    double recovered_s = 0;  ///< when the last client is back
    double p50_reconnect_s = 0;
    double peak_per_s = 0;
    i64 attempts = 0;
};
/// n_clients lose their server at t = 0 and reconnect to the surviving fleet, which can complete
/// accept_per_s handshakes per second. In each step it accepts a random subset of the attempts and
/// refuses the rest; a refused client learns that at the end of the step, waits, and tries again.
inline Storm reconnect_storm(int n_clients, double accept_per_s, Retry policy, const StormOptions& o = {}) {
    Random rng(o.seed);
    std::map<int, std::vector<int>> trying;  // step -> clients that try to connect in it
    std::vector<int> failures(n_clients, 0);
    for (int c = 0; c < n_clients; ++c) {
        const double first = policy == Retry::fixed ? 0 : rng.uniform(0, o.base_s);
        trying[static_cast<int>(first / o.step_s)].push_back(c);
    }
    Storm out;
    std::vector<double> connected_at;
    const int capacity = static_cast<int>(accept_per_s * o.step_s), horizon = static_cast<int>(o.horizon_s / o.step_s);
    int step = 0;
    for (; static_cast<int>(connected_at.size()) < n_clients && step < horizon; ++step) {
        std::vector<int> now = std::move(trying[step]);
        trying.erase(step);
        rng.shuffle(now);
        const int accepted = std::min(capacity, static_cast<int>(now.size()));
        connected_at.insert(connected_at.end(), accepted, (step + 1) * o.step_s);
        for (std::size_t k = accepted; k < now.size(); ++k) {
            const int c = now[k];
            ++failures[c];
            const double ceiling = std::min(o.cap_s, o.base_s * std::pow(2, failures[c]));
            const double wait = policy == Retry::fixed ? o.base_s : rng.uniform(0, ceiling);
            trying[step + 1 + static_cast<int>(wait / o.step_s)].push_back(c);
        }
        out.per_step.push_back(static_cast<int>(now.size()));
        out.attempts += out.per_step.back();
    }
    out.step_s = o.step_s;
    out.recovered_s = step * o.step_s;
    out.p50_reconnect_s = connected_at[connected_at.size() / 2];
    out.peak_per_s = *std::max_element(out.per_step.begin(), out.per_step.end()) / o.step_s;
    return out;
}

}  // namespace networking
