#pragma once
/// @file
/// One run: start the servers, let clients work while the nemesis breaks things, repair everything, read every key
/// once more, and judge the history.
///
/// The last reads matter. They find a write that was acknowledged and then lost, even if no client looked for it.

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common/random.hpp"
#include "projects/02-raft-kv/client.hpp"
#include "projects/02-raft-kv/nemesis.hpp"

namespace raftkv {

struct RunOptions {
    Cluster::Options cluster;
    i64 seed = 1;
    double seconds = 10;
    int clients = 5;
    std::set<std::string> faults = FAULT_GROUPS;
    double scale = 1;            ///< of the length of every fault
    double ready_ms = 10'000;    ///< the first write must succeed within this time after the start
    double recover_ms = 10'000;  ///< and another one after everything is repaired
    ClientOptions client{};
};

struct TestRun {
    enum Verdict { Correct, Violation, Unavailable } verdict = Unavailable;
    std::string why;
    i64 done = 0, failed = 0, unknown = 0;
    std::vector<double> recovery_ms;  ///< see recovery_times()
    std::vector<LogLine> log;
    std::vector<Op> history;
    std::string bad_key;
};
inline std::string name(TestRun::Verdict v) {
    return v == TestRun::Correct ? "correct" : v == TestRun::Violation ? "VIOLATION" : "UNAVAILABLE";
}

/// Random operations on few keys, so that clients meet. The keys change every few seconds: a write with unknown outcome
/// doubles the work of the judge, but only for its own key.
inline void work(Client& client, Recorder& recorder, int number, i64 seed, double seconds) {
    Random rng("client " + std::to_string(number) + " " + std::to_string(seed));
    std::map<std::string, Value> last_seen;
    const double start = now_ms();
    for (int i = 0; now_ms() < start + 1000 * seconds; ++i) {
        const int epoch = static_cast<int>((now_ms() - start) / 4000);
        Op op;
        op.key = f("k{}-{}", epoch, rng.randrange(3));
        const double dice = rng.random();
        op.kind = dice < 0.4 ? Kind::Get : dice < 0.75 ? Kind::Put : Kind::Cas;
        const std::string fresh = f("c{}.{}", number, i);  // every value is written once, so a read names its writer
        if (op.kind == Kind::Put) op.a = fresh;
        if (op.kind == Kind::Cas) {
            op.a = last_seen[op.key];
            op.b = fresh;
        }
        const Outcome outcome = client.perform(op);
        if (outcome == Outcome::Done) {
            if (op.kind == Kind::Get) last_seen[op.key] = op.result;
            if (op.kind == Kind::Put) last_seen[op.key] = op.a;
            if (op.kind == Kind::Cas && op.result == Value(true)) last_seen[op.key] = op.b;
        }
        recorder.add(op, outcome);
        sleep_ms(rng.uniform(1, 20));
    }
}

/// Try until one write succeeds.
inline bool wait_for_write(Client& client, Recorder& recorder, const std::string& key, double limit_ms) {
    const double start = now_ms();
    for (int i = 0; now_ms() < start + limit_ms; ++i) {
        Op op{"", Kind::Put, key, key + "." + std::to_string(i)};
        const Outcome outcome = client.perform(op);
        recorder.add(op, outcome);
        if (outcome == Outcome::Done) return true;
    }
    return false;
}

/// How long the store could not write after it lost its leader and nothing else. Moments with a second fault are left
/// out: without a majority no store can recover.
inline std::vector<double> recovery_times(const std::vector<LogLine>& log, const std::vector<Op>& history) {
    std::vector<double> out;
    bool network_ok = true, all_running = true;
    for (std::size_t i = 0; i < log.size(); ++i) {
        const LogLine& line = log[i];
        const bool healthy = network_ok && all_running;
        if (line.what == "heal") network_ok = true;
        else if (line.what == "restart") all_running = true;
        else (line.what.starts_with("kill") ? all_running : network_ok) = false;
        if (!healthy || (line.what != "kill the leader" && line.what != "isolate the leader")) continue;
        double first = consensus::INF;
        for (const Op& op : history)
            if (op.kind != Kind::Get && op.response && op.invoke >= line.at) first = std::min(first, *op.response);
        const auto next = std::find_if(log.begin() + static_cast<std::ptrdiff_t>(i) + 1, log.end(),
                                       [](const LogLine& l) { return l.what != "heal" && l.what != "restart"; });
        if (first < consensus::INF && (next == log.end() || first < next->at)) out.push_back(first - line.at);
    }
    return out;
}

/// Is the history one that a single correct copy could have produced?
inline void judge(TestRun& r) {
    for (const auto& [key, ops] : consensus::detail::by_key(r.history)) {
        const consensus::Verdict v = consensus::check_key(ops);
        if (v.ok) continue;
        r.verdict = TestRun::Violation;
        r.bad_key = key;
        r.why = "key " + key + ": " + v.explanation;
        return;
    }
    r.verdict = TestRun::Correct;
}

inline TestRun run(const RunOptions& o) {
    TestRun r;
    Recorder recorder;
    std::atomic<int> leader{-1};
    Cluster cluster(o.cluster);
    Nemesis nemesis(cluster, leader);
    Client tester(cluster, "tester", o.seed, leader, {o.client.attempt_ms, o.client.give_up_ms, 0, 0});

    const bool ready = wait_for_write(tester, recorder, "ready", o.ready_ms);
    bool recovered = false;
    int unread = 0;
    if (ready) {
        std::atomic<bool> stop{false};
        std::vector<std::thread> threads;
        for (int c = 0; c < o.clients; ++c)
            threads.emplace_back([&, c] {
                Client client(cluster, "c" + std::to_string(c), 1000 * o.seed + c, leader, o.client);
                work(client, recorder, c, o.seed, o.seconds);
            });
        std::thread enemy(
            [&] { nemesis.run(schedule(o.seed, cluster.count(), 1000 * o.seconds, o.faults, o.scale), stop); });
        for (std::thread& t : threads) t.join();
        stop = true;
        enemy.join();
        nemesis.finish();
        recovered = wait_for_write(tester, recorder, "recovered", o.recover_ms);
        std::set<std::string> keys;
        for (const Op& op : recorder.ops()) keys.insert(op.key);
        for (const std::string& key : keys) {
            Op op{"", Kind::Get, key};
            const Outcome outcome = recovered ? tester.perform(op) : Outcome::Failed;
            recorder.add(op, outcome);
            unread += outcome != Outcome::Done;
        }
    }
    r.done = recorder.done();
    r.failed = recorder.failed();
    r.unknown = recorder.unknown();
    r.history = recorder.ops();
    r.log = nemesis.log();
    r.recovery_ms = recovery_times(r.log, r.history);
    judge(r);
    if (r.verdict == TestRun::Violation) return r;
    // A store that never answers makes no mistakes. That is not a pass.
    if (!ready) r.why = f("no write succeeded within {:.0f} ms of the start", o.ready_ms);
    else if (!recovered) r.why = f("no write succeeded within {:.0f} ms after everything was repaired", o.recover_ms);
    else if (unread) r.why = f("{} keys could not be read at the end", unread);
    if (!r.why.empty()) r.verdict = TestRun::Unavailable;
    return r;
}

}  // namespace raftkv
