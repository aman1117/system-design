/// Test a store under faults, or measure it under load.
///
///     ./run projects/02-raft-kv/run                                    5 runs of 10 s with every kind of fault
///     ./run projects/02-raft-kv/run --server one_leader_server         the same for the simple test server
///     ./run projects/02-raft-kv/run --faults kills --seed 7 --runs 1   one kind of fault, one seed
///     ./run projects/02-raft-kv/run --runs 200 --seconds 60 --parallel 4      the acceptance test
///     ./run projects/02-raft-kv/run --mode local-reads --expect-violation     the negative control
///     ./run projects/02-raft-kv/run --load 500 1000 2000 --seconds 600        latency at three rates
///
/// Each call writes out/report.md; each bad run also writes its schedule and history.
#include <algorithm>
#include <mutex>
#include <thread>

#include "common/args.hpp"
#include "common/stats.hpp"
#include "projects/02-raft-kv/experiment.hpp"
#include "projects/02-raft-kv/load.hpp"

using namespace raftkv;

namespace {

const std::string REPORTS = repo_path("projects/02-raft-kv/out");

std::string show(const std::vector<int>& who) {
    std::vector<std::string> names;
    for (const int i : who) names.push_back(std::to_string(i));
    return join(names, ", ");
}

/// The faults and the operations of one key, in the order of time.
std::string story(const TestRun& r, i64 seed) {
    std::vector<std::pair<double, std::string>> lines;
    for (const LogLine& l : r.log) lines.push_back({l.at, f("{:>9.0f} ms  ** {} {}", l.at, l.what, show(l.who))});
    for (const Op& op : r.history)
        if (op.key == r.bad_key) lines.push_back({op.invoke, f("{:>9.0f} ms  {}", op.invoke, consensus::describe(op))});
    std::stable_sort(lines.begin(), lines.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::string out = f("seed {}: {}\n{}\n\n", seed, name(r.verdict), r.why);
    for (const auto& [at, line] : lines) out += line + "\n";
    return out;
}

std::string percentiles(const std::vector<double>& ms) {
    return ms.empty() ? "- | - | -"
                      : f("{:.2f} | {:.2f} | {:.2f}", percentile(ms, 50), percentile(ms, 99), percentile(ms, 99.9));
}

int measure(const Cluster::Options& cluster_options, const std::vector<i64>& rates, LoadOptions load) {
    Cluster cluster(cluster_options);
    std::atomic<int> leader{-1};
    Client tester(cluster, "tester", 1, leader);
    Recorder recorder;
    if (!wait_for_write(tester, recorder, "ready", 10'000)) {
        print("UNAVAILABLE: no write succeeded within 10 s of the start");
        return 1;
    }
    std::string table =
        "| Offered (req/s) | Throughput | Reads p50 (ms) | p99 | p99.9 | Writes p50 (ms) | p99 | p99.9 | Errors | Sent "
        "late, p99 (ms) |\n"
        "|---|---|---|---|---|---|---|---|---|---|\n";
    print("{}", std::string_view(rstrip(table)));
    for (const i64 rate : rates) {
        load.rate = static_cast<double>(rate);
        const LoadResult r = load_test(cluster, load);
        const std::string row =
            f("| {:.0f} | {:.0f} | {} | {} | {:.2f}% | {:.1f} |", r.offered, r.throughput, percentiles(r.reads),
              percentiles(r.writes), 100 * r.error_rate(), r.lag.empty() ? 0 : percentile(r.lag, 99));
        print("{}", row);
        table += row + "\n";
    }
    write_file(REPORTS + "/report.md",
               f("# Load test\n\n{} servers, {} s per rate, seed {}. Latency counts from the time on the schedule.\n\n",
                 cluster_options.nodes, load.seconds, load.seed) +
                   table);
    print("\nreport: {}", shown_path(REPORTS + "/report.md"));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Args args(argc, argv, "Test a replicated store: real processes, broken networks, kill -9, and a judge.");
    const std::string server = args.str("--server", "raft_server", "the server program in this folder");
    const std::string mode = args.str("--mode", "", "passed on to the server");
    const int nodes = static_cast<int>(args.integer("--nodes", 3, "number of servers"));
    const i64 seed = args.integer("--seed", 1, "of the first run; the next runs count up");
    const int runs = static_cast<int>(args.integer("--runs", 5, "how many runs"));
    const double seconds = args.real("--seconds", 10, "length of a run, or of each load");
    const int clients = static_cast<int>(args.integer("--clients", 5, "clients that work at the same time"));
    const std::string faults = args.str("--faults", "partitions,delays,kills", "kinds of faults, or none");
    const int parallel = static_cast<int>(args.integer("--parallel", 1, "runs at the same time"));
    const double max_recovery = args.real("--max-recovery", 0, "fail if a new leader takes longer than this (ms)");
    const bool expect_violation = args.flag("--expect-violation", "succeed only if the judge finds a violation");
    const bool show_output = args.flag("--show-output", "show what the servers print");
    const std::vector<i64> rates =
        args.integers("--load", {}, "measure latency at these rates (requests/s), without faults");
    args.done();

    RunOptions base;
    base.cluster = {program_path(server), mode, REPORTS + "/cluster", nodes, show_output};
    base.seconds = seconds;
    base.clients = clients;
    base.faults.clear();
    for (const std::string& kind : split(faults, ",")) {
        if (kind == "none" || kind.empty()) continue;
        if (!FAULT_GROUPS.contains(kind)) {
            eprint("unknown kind of fault: {} (choose from partitions, delays, kills, none)", kind);
            return 2;
        }
        base.faults.insert(kind);
    }
    if (!file_exists(base.cluster.server)) {
        eprint("no program {}; build it first: ./run projects/02-raft-kv/{} --help", server, server);
        return 2;
    }
    if (nodes < 1 || runs < 1 || parallel < 1 || seconds <= 0) {
        eprint("--nodes, --runs, --parallel and --seconds must be positive");
        return 2;
    }
    std::filesystem::create_directories(REPORTS);
    if (!rates.empty()) {
        LoadOptions load;
        load.seconds = seconds;
        load.seed = seed;
        return measure(base.cluster, rates, load);
    }

    print("{}{}: {} servers, {} runs of {} s, faults: {}\n", server, mode.empty() ? "" : " (" + mode + ")", nodes, runs,
          seconds, faults);
    std::string table =
        "| Seed | Verdict | Done | Failed | Unknown | Slowest recovery (ms) |\n|---|---|---|---|---|---|\n";
    std::string bad;
    std::vector<double> recovery;
    int violations = 0, unavailable = 0, too_slow = 0;
    std::mutex m;
    std::atomic<int> next{0};
    const auto worker = [&] {
        for (int i; (i = next++) < runs;) {
            RunOptions o = base;
            o.seed = seed + i;
            o.cluster.folder += "-" + std::to_string(o.seed);
            const TestRun r = run(o);
            const std::lock_guard lock(m);
            const double slowest =
                r.recovery_ms.empty() ? 0 : *std::max_element(r.recovery_ms.begin(), r.recovery_ms.end());
            recovery.insert(recovery.end(), r.recovery_ms.begin(), r.recovery_ms.end());
            violations += r.verdict == TestRun::Violation;
            unavailable += r.verdict == TestRun::Unavailable;
            too_slow += max_recovery > 0 && slowest > max_recovery;
            print(
                "seed {:>4}  {:12} {:>6} done, {:>4} failed, {:>4} unknown, {:>3} faults, slowest recovery {:>5.0f} ms",
                o.seed, name(r.verdict), r.done, r.failed, r.unknown, r.log.size() / 2, slowest);
            table += f("| {} | {} | {} | {} | {} | {:.0f} |\n", o.seed, name(r.verdict), r.done, r.failed, r.unknown,
                       slowest);
            if (r.verdict != TestRun::Correct) {
                const std::string path = REPORTS + f("/seed-{}.txt", o.seed);
                write_file(path, story(r, o.seed));
                print("           {}\n           story: {}", std::string_view(r.why), shown_path(path));
                bad += f("- seed {}: {}\n", o.seed, r.why);
            }
            std::fflush(stdout);
        }
    };
    std::vector<std::thread> threads;
    for (int t = 0; t < std::min(parallel, runs); ++t) threads.emplace_back(worker);
    for (std::thread& t : threads) t.join();

    const bool good = expect_violation ? violations > 0 : violations == 0 && unavailable == 0 && too_slow == 0;
    std::string summary = f("{} runs: {} correct, {} with a violation, {} unavailable.", runs,
                            runs - violations - unavailable, violations, unavailable);
    if (!recovery.empty())
        summary += f(" Recovery after the loss of a leader: median {:.0f} ms, longest {:.0f} ms.", median(recovery),
                     percentile(recovery, 100));
    if (too_slow) summary += f(" {} runs took longer than {:.0f} ms to recover.", too_slow, max_recovery);
    if (violations == 0 && unavailable == 0)
        summary +=
            f(" (No violation in {} runs shows only that fewer than about {:.0f}% of runs have one, with 95% "
              "confidence.)",
              runs, std::min(100.0, 300.0 / runs));
    print("\n{}\n{}", std::string_view(summary), good ? "PASSED" : "FAILED");
    write_file(REPORTS + "/report.md",
               f("# Test under faults\n\nServer `{}`{}, {} servers, {} s per run, {} clients, faults: {}.\n\n{}\n\n",
                 server, mode.empty() ? "" : " in mode `" + mode + "`", nodes, seconds, clients, faults, summary) +
                   table + (bad.empty() ? "" : "\n" + bad));
    print("report: {}", shown_path(REPORTS + "/report.md"));
    return good ? 0 : 1;
}
