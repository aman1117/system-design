/// Does the harness itself work? A test that can't fail proves nothing. So this check gives it a correct server, which
/// must pass, and the same server with four classic bugs, which it must catch.
#include "common/check.hpp"
#include "common/stats.hpp"
#include "projects/02-raft-kv/experiment.hpp"
#include "projects/02-raft-kv/load.hpp"

using namespace raftkv;

namespace {

RunOptions options(const std::string& server, const std::string& mode, i64 seed) {
    RunOptions o;
    o.cluster = {program_path(server), mode, repo_path("projects/02-raft-kv/out/check"), 3};
    o.seed = seed;
    o.seconds = 3;
    o.scale = 0.4;
    return o;
}

/// The first of these seeds whose run ends with a violation, or 0.
i64 caught(const std::string& mode, const std::set<std::string>& faults, std::string& why) {
    for (i64 seed = 1; seed <= 12; ++seed) {
        RunOptions o = options("one_leader_server", mode, seed);
        o.faults = faults;
        const TestRun r = run(o);
        if (r.verdict != TestRun::Violation) continue;
        why = r.why;
        return seed;
    }
    return 0;
}

/// One message through a link and back. The time in ms, or -1 if no answer came within the limit.
double round_trip(Socket& s, double limit_ms) {
    s.set_timeout(limit_ms / 1000);
    const double start = now_ms();
    if (!send_message(s, Json("ping")) || !receive_message(s)) return -1;
    return now_ms() - start;
}

}  // namespace

int main() {
    Checks checks("Raft project harness");

    checks.section("1. The network between the servers");
    {
        Listener listener;
        std::atomic<bool> stop{false};
        std::thread echo([&] {
            std::vector<std::thread> open;
            while (!stop)
                if (std::optional<Socket> s = listener.accept(0.05))
                    open.emplace_back([socket = std::move(*s)]() mutable {
                        while (const std::optional<Json> m = receive_message(socket)) send_message(socket, *m);
                    });
            for (std::thread& t : open) t.join();
        });
        {
            Link link([&] { return listener.port(); });
            const auto dial = [&] { return Socket::connect("127.0.0.1", link.port()); };
            Socket s = dial();
            checks.report("a message goes through and comes back", round_trip(s, 5000) >= 0);
            link.slow(100);
            const double slow = round_trip(s, 5000);
            checks.report("100 ms of delay in each direction: at least 200 ms", slow >= 199, f("{:.0f} ms", slow));
            link.heal();
            link.cut(true, true);
            sleep_ms(50);
            const i64 before = link.delivered();
            checks.report("nothing passes a cut link", round_trip(s, 300) < 0 && link.delivered() == before);
            link.heal();
            s.set_timeout(5);
            checks.report("what was sent during the cut arrives after it, like TCP does it",
                          receive_message(s) == Json("ping"));
            link.reset();
            checks.report("a reset ends the connection", round_trip(s, 5000) < 0);
            Socket again = dial();
            checks.report("and a new one works", round_trip(again, 5000) >= 0);
        }
        stop = true;
        echo.join();
    }

    checks.section("2. The schedule of faults");
    const auto same = [](const std::vector<Fault>& a, const std::vector<Fault>& b) {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const Fault& x, const Fault& y) {
            return x.at == y.at && x.what == y.what && x.who == y.who;
        });
    };
    const auto plan = schedule(5, 5, 60'000, FAULT_GROUPS);
    checks.report("the same seed gives the same schedule, another seed another one",
                  same(plan, schedule(5, 5, 60'000, FAULT_GROUPS)) && !same(plan, schedule(6, 5, 60'000, FAULT_GROUPS)),
                  f("{} events in 60 s", plan.size()));
    checks.report("no faults on request", schedule(5, 5, 60'000, {}).empty());

    checks.section("3. A correct server passes");
    i64 done = 0, unknown = 0;
    std::size_t faults = 0;
    std::string trouble;
    for (i64 seed = 1; seed <= 3; ++seed) {
        const TestRun r = run(options("one_leader_server", "", seed));
        if (r.verdict != TestRun::Correct) trouble += f("seed {}: {}; ", seed, r.why);
        done += r.done;
        unknown += r.unknown;
        faults += r.log.size();
    }
    checks.report("3 runs with partitions, delays and kills are judged correct", trouble.empty(),
                  trouble.empty() ? f("{} operations, {} with unknown outcome, {} fault events", done, unknown, faults)
                                  : trouble);
    checks.report("and they were a real test: operations were done, and faults hit them", done > 100 && faults > 10);

    checks.section("4. Every bug is caught");
    std::string why;
    i64 seed = caught("stale-reads", {"partitions"}, why);
    checks.report("followers that answer reads from their own copy", seed > 0, f("seed {}: {}", seed, why));
    seed = caught("forgets", {"kills"}, why);
    checks.report("a write that is acknowledged before it is in the log file", seed > 0, f("seed {}: {}", seed, why));
    seed = caught("applies-twice", {}, why);
    checks.report("a repeated request that is carried out twice", seed > 0, f("seed {}: {}", seed, why));
    RunOptions silent = options("one_leader_server", "refuses", 1);
    silent.ready_ms = 500;
    silent.recover_ms = 500;
    const TestRun r = run(silent);
    checks.report("a server that never answers a write does not pass", r.verdict == TestRun::Unavailable, r.why);

    checks.section("5. The load test counts the waiting");
    {
        Cluster cluster({program_path("one_leader_server"), "stalls", repo_path("projects/02-raft-kv/out/check"), 3});
        LoadOptions o;
        o.rate = 200;
        o.seconds = 4;
        o.workers = 2;
        const LoadResult l = load_test(cluster, o);
        const auto slow = [](const std::vector<double>& ms) {
            return static_cast<double>(std::count_if(ms.begin(), ms.end(), [](double x) { return x > 50; })) /
                   static_cast<double>(ms.size());
        };
        std::vector<double> scheduled = l.reads;
        scheduled.insert(scheduled.end(), l.writes.begin(), l.writes.end());
        checks.report("a server that stalls for 300 ms per second delays many requests, measured from the schedule",
                      slow(scheduled) > 0.1, f("{:.0f}% take more than 50 ms", 100 * slow(scheduled)));
        checks.report("measured from the moment of sending, most of that is invisible",
                      slow(l.from_send) < slow(scheduled) / 3, f("{:.0f}%", 100 * slow(l.from_send)));
    }
    return checks.finish();
}
