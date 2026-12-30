#pragma once
/// @file
/// The enemy of the store: a schedule of faults, drawn from a seed. Faults of the network and faults of the processes
/// run in two lanes at the same time, because many bugs need both: a leader crashes while another server is cut off.
///
/// The same seed gives the same schedule. The run itself is not repeatable to the last step, because real processes
/// and real clocks take part. So a bug that needs luck may need several runs of its seed.

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "common/random.hpp"
#include "projects/02-raft-kv/cluster.hpp"

namespace raftkv {

struct Fault {
    double at = 0;           ///< ms after the start
    std::string what;        ///< see Nemesis::apply
    std::vector<int> who{};  ///< the servers it is about; empty: the leader at that moment
    double ms = 0;           ///< for "slow"
};

inline const std::set<std::string> FAULT_GROUPS = {"partitions", "delays", "kills"};

/// Faults for `duration` ms. Each lasts `scale` times 0.4 to 1.6 s, with about the same time to recover after it.
inline std::vector<Fault> schedule(i64 seed, int nodes, double duration, const std::set<std::string>& groups,
                                   double scale = 1) {
    std::vector<Fault> out;
    const auto lane = [&](const std::string& name, const std::vector<std::string>& kinds, const std::string& end) {
        Random rng("nemesis " + name + " " + std::to_string(seed));
        const auto pause = [&] { return scale * rng.uniform(400, 1600); };
        for (double t = pause(); !kinds.empty() && t < duration;) {
            Fault fault{t, rng.choice(kinds)};
            std::vector<int> all(static_cast<std::size_t>(nodes));
            for (int i = 0; i < nodes; ++i) all[static_cast<std::size_t>(i)] = i;
            rng.shuffle(all);
            if (fault.what == "isolate a group") all.resize(static_cast<std::size_t>(rng.randint(1, nodes / 2)));
            if (fault.what == "kill" || fault.what == "mute") all.resize(1);
            const bool about_leader = fault.what.ends_with("the leader");
            if (!about_leader) fault.who = all;
            fault.ms = rng.uniform(10, 80);
            out.push_back(fault);
            t += pause();
            out.push_back({std::min(t, duration), end});
            t += pause();
        }
    };
    std::vector<std::string> network, processes;
    if (groups.contains("partitions"))
        network = {"isolate the leader", "isolate the leader", "isolate a group", "mute", "mute the leader"};
    if (groups.contains("delays")) network.insert(network.end(), {"slow", "break connections"});
    if (groups.contains("kills")) processes = {"kill the leader", "kill the leader", "kill", "kill all"};
    lane("network", network, "heal");
    lane("processes", processes, "restart");
    std::stable_sort(out.begin(), out.end(), [](const Fault& a, const Fault& b) { return a.at < b.at; });
    return out;
}

struct LogLine {
    double at;  ///< on the clock of the history
    std::string what;
    std::vector<int> who;
};

class Nemesis {
  public:
    Nemesis(Cluster& cluster, std::atomic<int>& leader) : cluster_(cluster), leader_(leader) {}

    /// Work through the schedule. Returns at its end, or early if `stop` becomes true.
    void run(const std::vector<Fault>& faults, const std::atomic<bool>& stop) {
        const double start = now_ms();
        for (const Fault& fault : faults) {
            while (now_ms() < start + fault.at && !stop) sleep_ms(std::clamp(start + fault.at - now_ms(), 0.0, 20.0));
            if (stop) return;
            apply(fault);
        }
    }
    /// End every fault.
    void finish() {
        apply({0, "heal"});
        apply({0, "restart"});
    }
    const std::vector<LogLine>& log() const { return log_; }

  private:
    void apply(const Fault& fault) {
        std::vector<int> who = fault.who;
        const int leader = leader_;
        if (fault.what.ends_with("the leader")) who = {leader < 0 ? 0 : leader};
        log_.push_back({now_ms(), fault.what + (fault.what == "slow" ? f(" by {:.0f} ms", fault.ms) : ""), who});
        if (fault.what.starts_with("isolate")) cluster_.isolate(who);
        else if (fault.what.starts_with("mute")) cluster_.mute(who[0]);
        else if (fault.what == "slow") cluster_.slow(fault.ms);
        else if (fault.what == "break connections") cluster_.break_connections();
        else if (fault.what == "heal") cluster_.heal();
        else if (fault.what.starts_with("kill"))
            for (const int i : who) cluster_.kill(i);
        else if (fault.what == "restart")
            for (int i = 0; i < cluster_.count(); ++i) cluster_.start(i);
    }

    Cluster& cluster_;
    std::atomic<int>& leader_;
    std::vector<LogLine> log_;
};

}  // namespace raftkv
