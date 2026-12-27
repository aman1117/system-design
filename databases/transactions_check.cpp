/// Correctness checks for transactions and isolation in databases/: every engine is compared with the
/// brute-force serializability oracle over scripted and randomized interleavings.
///
///   1. the oracle itself: serial schedules are serializable on every engine; a lost update is not
///   2. the anomaly x isolation-level table measured by anomalies.hpp == the documented table
///      (Berenson et al. 1995, PostgreSQL and MySQL manuals), column by column
///   3. random concurrent histories: SSI and strict 2PL are always serializable; snapshot isolation
///      reads always come from one consistent snapshot (no dirty, non-repeatable or skewed reads) yet
///      some histories are NOT serializable (write skew exists); READ COMMITTED is worse; lock-based
///      READ COMMITTED (short read locks) is not serializable
///   4. lost updates: first-updater-wins and 2PL keep every increment; READ COMMITTED loses some
///   5. the 2PL lock manager: compatibility matrix, deadlock cycle detection, youngest victim
///   6. MVCC vacuum never removes a version an active snapshot can see, and reclaims the rest
///   7. negative controls: dirty read at READ UNCOMMITTED, dirty write without locks, SSI without
///      predicate (range) tracking lets the double booking through
///   8. contention: SI beats 2PL throughput on a read-heavy hot-spot workload; 2PL deadlocks more
///
///     ./run databases/transactions_check
#include "common/check.hpp"
#include "common/text.hpp"
#include "databases/anomalies.hpp"
#include "databases/contention.hpp"

using namespace databases;

namespace {

Checks checks("Transactions");

const std::vector<std::pair<std::string, Runner>> engines = {
    {"READ COMMITTED", on_mvcc(Level::ReadCommitted)},
    {"SNAPSHOT", on_mvcc(Level::Snapshot)},
    {"SERIALIZABLE (SSI)", on_mvcc(Level::Serializable)},
    {"2PL", on_2pl()},
    {"2PL short read locks", on_2pl({.short_read_locks = true})},
};

void check_oracle() {
    checks.section("1. The serializability oracle");
    Random rng(7);
    int bad = 0, total = 0;
    std::size_t aborts = 0;
    for (int i = 0; i < 40; ++i) {
        const Programs programs = random_history(rng, 3).programs;
        const Schedule serial = one_after_another(programs);
        for (const auto& [label, run_on] : engines) {
            const Outcome out = run_on(INITIAL, programs, serial);
            ++total;
            aborts += out.aborted.size();
            bad += !find_serial_order(programs, INITIAL, out);
        }
    }
    checks.report("serial schedules are serializable on every engine, with no aborts", bad == 0 && aborts == 0,
                  f("{} runs, {} anomalies, {} aborts", total, bad, aborts));

    const Program increment = [] { return read_then_add("x", 1); };
    Outcome lost;
    lost.committed = {"T1", "T2"};
    lost.reads = {{"T1", {Value(0)}}, {"T2", {Value(0)}}};
    lost.final_state = {{"x", 1}};
    checks.report("oracle rejects a lost update (both read 0, final 1)",
                  !find_serial_order({{"T1", increment}, {"T2", increment}}, {{"x", 0}}, lost),
                  "no serial order of 2 increments ends at 1");
}

void check_matrix() {
    checks.section("2. Anomaly x isolation level: measured == documented");
    const Matrix<std::string> measured = matrix();
    const Matrix<bool> expected = documented();
    for (const EngineColumn& e : ENGINES) {
        std::vector<std::string> seen, want;
        for (const Anomaly& a : ANOMALIES) {
            if (measured.at(a.key).at(e.label) == "ANOMALY") seen.push_back(a.key);
            if (expected.at(a.key).at(e.label)) want.push_back(a.key);
        }
        checks.report(f("{:8} allows exactly the documented anomalies", e.label), seen == want,
                      f("{}/{}: {}", seen.size(), ANOMALIES.size(), seen.empty() ? "none" : join(seen, ", ")));
    }
}

/// Did every committed transaction read exactly what it would read alone on the state of its
/// snapshot (the writes committed at or before its start, in commit order)?
bool snapshot_reads_ok(const MVCCStore& store, const Programs& programs, const Outcome& out) {
    std::map<i64, std::string> commits;  // commit time -> transaction
    for (const auto& [name, tx] : store.txns)
        if (tx.status == Status::Committed) commits[*tx.commit_ts] = name;
    for (const std::string& name : out.committed) {
        State state = INITIAL;
        for (const auto& [time, other] : commits)
            if (time <= *store.txns.at(name).start_ts)
                for (const auto& [key, chain] : store.versions)
                    for (const Version& v : chain)
                        if (v.creator == other) state[key] = v.value;
        if (run_alone(programs.at(name), state).reads != out.reads.at(name)) return false;
    }
    return true;
}

void check_random_histories() {
    checks.section("3. Random concurrent histories (3-4 transactions, 2-4 statements each)");
    Random rng(2024);
    std::vector<History> histories;
    std::size_t txns = 0;
    for (int i = 0; i < 250; ++i) {
        histories.push_back(random_history(rng, rng.choice(std::vector{3, 4})));
        txns += histories.back().programs.size();
    }
    const std::size_t n = histories.size();

    struct Result {
        bool serializable;
        std::size_t aborted;
    };
    std::map<std::string, std::vector<Result>> results;  // engine -> one per history
    for (const auto& [label, run_on] : engines)
        for (const History& h : histories) {
            const Outcome out = run_on(INITIAL, h.programs, h.schedule);
            results[label].push_back({find_serial_order(h.programs, INITIAL, out).has_value(), out.aborted.size()});
        }
    const auto bad = [&](const std::string& label) {
        const auto& r = results.at(label);
        return std::count_if(r.begin(), r.end(), [](const Result& x) { return !x.serializable; });
    };
    const auto aborted = [&](const std::string& label) {
        std::size_t sum = 0;
        for (const Result& r : results.at(label)) sum += r.aborted;
        return sum;
    };

    for (const std::string label : {"SERIALIZABLE (SSI)", "2PL"})
        checks.report(label + ": every history serializable", bad(label) == 0,
                      f("{} histories, {} anomalies, {}/{} txns aborted", n, bad(label), aborted(label), txns));
    int violations = 0;
    for (const History& h : histories) {
        MVCCStore store(INITIAL, Level::Snapshot);
        const Outcome out = run(store, h.programs, h.schedule);
        violations += !snapshot_reads_ok(store, h.programs, out);
    }
    checks.report("SNAPSHOT: every committed txn read one consistent snapshot", violations == 0,
                  f("{} histories, {} violations", n, violations));
    checks.report("SNAPSHOT: yet some histories are not serializable (write skew exists)", bad("SNAPSHOT") > 0,
                  f("{}/{} histories, {}/{} txns aborted", bad("SNAPSHOT"), n, aborted("SNAPSHOT"), txns));
    checks.report("READ COMMITTED: more anomalies than SNAPSHOT", bad("READ COMMITTED") > bad("SNAPSHOT"),
                  f("{}/{} vs {}/{}", bad("READ COMMITTED"), n, bad("SNAPSHOT"), n));
    checks.report("negative control: 2PL with short read locks is not serializable", bad("2PL short read locks") > 0,
                  f("{}/{} histories", bad("2PL short read locks"), n));

    int false_positives = 0;
    const std::vector<Result>& si = results.at("SNAPSHOT");
    const std::vector<Result>& ssi = results.at("SERIALIZABLE (SSI)");
    for (std::size_t i = 0; i < n; ++i) false_positives += si[i].serializable && ssi[i].aborted > si[i].aborted;
    checks.report("SSI pays with extra aborts, some of them false positives",
                  aborted("SERIALIZABLE (SSI)") > aborted("SNAPSHOT") && false_positives > 0,
                  f("{} vs {} aborted txns; {} histories where SI was already serializable but SSI aborted more",
                    aborted("SERIALIZABLE (SSI)"), aborted("SNAPSHOT"), false_positives));
}

void check_lost_updates() {
    checks.section("4. Lost updates under contention (8 clients, 10 hot rows, 1,500 ticks)");
    for (const std::string engine : {"SI", "SSI", "2PL"}) {
        const Metrics m = simulate(engine, 10, {.ticks = 1500, .seed = 5});
        checks.report(f("{:4} keeps every committed increment", engine), m.lost_increments() == 0,
                      f("{} increments, final sum {}, abort rate {:.1%}", m.increments, m.final_sum, m.abort_rate()));
    }
    const Metrics plain = simulate("RC", 10, {.ticks = 1500, .seed = 5});
    checks.report("negative control: READ COMMITTED read-modify-write loses increments", plain.lost_increments() > 0,
                  f("lost {} of {} ({:.0%})", plain.lost_increments(), plain.increments, plain.lost_share()));
    const Metrics locked = simulate("RC", 10, {.ticks = 1500, .seed = 5, .for_update = true});
    checks.report("READ COMMITTED + SELECT FOR UPDATE loses none", locked.lost_increments() == 0,
                  f("{} increments", locked.increments));
}

/// Is the lock granted at once?
bool granted(LockManager& lm, const std::string& tx, const std::string& key, LockManager::Mode mode) {
    try {
        lm.acquire(tx, key, mode);
        return true;
    } catch (const Blocked&) {
        return false;
    }
}
Transaction write_two(std::string first, std::string second) {
    co_await write(first, 1);
    co_await write(second, 2);
}

void check_locks() {
    checks.section("5. 2PL lock manager");
    const auto S = LockManager::S, X = LockManager::X;
    bool ok = true;
    for (const auto held : {S, X})
        for (const auto wanted : {S, X}) {
            LockManager lm;
            lm.acquire("T1", "k", held);
            const bool together = held == S && wanted == S;
            ok &= granted(lm, "T2", "k", wanted) == together && LockManager::COMPATIBLE[held][wanted] == together;
        }
    checks.report("compatibility: only S+S is granted together", ok, "4 combinations");

    LockManager lm;
    using Requests = std::vector<std::pair<std::string, std::string>>;  // transaction, key
    for (const auto& [tx, key] : Requests{{"T1", "x"}, {"T2", "y"}, {"T3", "z"}}) lm.acquire(tx, key, X);
    for (const auto& [tx, key] : Requests{{"T1", "y"}, {"T2", "z"}, {"T3", "x"}}) granted(lm, tx, key, X);
    const auto cycle = lm.detect_deadlock();
    checks.report("3-transaction wait-for cycle detected", cycle.size() == 3, f("cycle {}", cycle));

    bool victims_ok = true;
    for (int n = 2; n <= 6; ++n) {  // T1 locks k0 then k1, T2 locks k1 then k2, ..., the last one closes the circle
        Programs programs;
        for (int i = 0; i < n; ++i)
            programs[f("T{}", i + 1)] = [a = f("k{}", i), b = f("k{}", (i + 1) % n)] { return write_two(a, b); };
        const std::vector<std::string> names = programs.keys();
        Schedule twice = names;
        twice.insert(twice.end(), names.begin(), names.end());
        Outcome out = on_2pl()({}, programs, twice);
        std::sort(out.committed.begin(), out.committed.end());
        victims_ok &= out.aborted == Dict<std::string, std::string>{{names.back(), "deadlock"}} &&
                      out.committed == std::vector<std::string>(names.begin(), names.end() - 1);
    }
    checks.report("deadlock broken by aborting the youngest; the others commit", victims_ok,
                  "wait-for cycles of 2-6 transactions");

    LockManager ranges;
    ranges.acquire_range("T1", "b", "c");
    checks.report("range lock blocks an insert into the scanned range (no phantoms)", !granted(ranges, "T2", "b5", X),
                  "S range [b, c) vs X(b5)");
}

void check_vacuum() {
    checks.section("6. MVCC vacuum");
    Random rng(11);
    State zeros;
    for (const std::string& key : KEYS) zeros[key] = 0;
    MVCCStore store(zeros, Level::Snapshot);
    std::vector<MVCCStore::Txn*> active;
    const auto everything_visible = [&] {
        std::map<std::pair<std::string, std::string>, Value> seen;
        for (MVCCStore::Txn* tx : active)
            for (const std::string& key : KEYS) seen[{tx->name, key}] = MVCCStore::value_of(store.visible(*tx, key));
        return seen;
    };
    int started = 0, mismatches = 0;
    i64 removed = 0;
    for (int step = 0; step < 600; ++step) {
        const double r = rng.random();
        if (r < 0.25 || active.empty()) {
            active.push_back(&store.begin(f("t{}", ++started)));
            store.execute(*active.back(), read(rng.choice(KEYS)));
        } else if (r < 0.6) {
            MVCCStore::Txn& tx = *rng.choice(active);
            try {
                store.execute(tx, write(rng.choice(KEYS), step));
            } catch (const Blocked&) {  // try something else in the next step
            } catch (const Aborted&) {
            }
        } else if (r < 0.85) {
            const auto one = active.begin() + rng.randrange(static_cast<i64>(active.size()));
            store.commit(**one);
        } else {
            const auto before = everything_visible();
            removed += store.vacuum();
            mismatches += before != everything_visible();
        }
        std::erase_if(active, [](const MVCCStore::Txn* tx) { return tx->status != Status::Active; });
    }
    checks.report("vacuum never changes what an active snapshot sees", mismatches == 0,
                  f("600 random steps, {} versions reclaimed while transactions were open", removed));
    for (MVCCStore::Txn* tx : active) store.commit(*tx);
    store.vacuum();
    std::vector<std::size_t> per_key;
    for (const std::string& key : KEYS) per_key.push_back(store.versions.at(key).size());
    checks.report("after all transactions end, one version per row remains", per_key == std::vector<std::size_t>(4, 1),
                  f("versions per key {}", per_key));

    const i64 with_long =
        simulate("SI", 50, {.ticks = 1200, .seed = 4, .long_txn_from = 100, .long_txn_to = 1100}).peak_versions();
    const i64 without = simulate("SI", 50, {.ticks = 1200, .seed = 4}).peak_versions();
    checks.report("a long-running snapshot blocks vacuum (version bloat)", with_long > 5 * without,
                  f("peak versions {:,} with a 1,000-tick open snapshot vs {:,}", with_long, without));
}

void check_negative_controls() {
    checks.section("7. Negative controls");
    Case c = run_case(anomaly("dirty_read"), on_mvcc(Level::ReadUncommitted));
    checks.report("READ UNCOMMITTED shows the dirty read", c.verdict == "ANOMALY",
                  f("T2 read {} from a transaction that aborted", c.outcome.reads.at("T2")));
    c = run_case(anomaly("dirty_write"), on_2pl({.locking = false}));
    checks.report("no write locks: dirty write leaves x and y inconsistent", c.verdict == "ANOMALY",
                  f("final {}", c.outcome.final_state));
    c = run_case(anomaly("phantom_skew"), on_mvcc(Level::Serializable, false));
    int bookings = 0;
    for (const auto& [key, value] : c.outcome.final_state) bookings += key.starts_with("r1:09");
    checks.report("SSI without predicate (range) tracking misses the double booking", c.verdict == "ANOMALY",
                  f("committed {}, final has {} bookings in 09-11", c.outcome.committed, bookings));
    c = run_case(anomaly("phantom_skew"), on_2pl({.range_locks = false}));
    checks.report("2PL with row locks only (no range locks) misses it too", c.verdict == "ANOMALY",
                  f("committed {}", c.outcome.committed));
}

void check_contention() {
    checks.section("8. Contention: pessimistic vs multi-version (8 clients, 20 hot rows)");
    const Metrics locking = simulate("2PL", 20, {.ticks = 1500, .seed = 9}),
                  si = simulate("SI", 20, {.ticks = 1500, .seed = 9});
    checks.report("SI commits more than 2PL on a read-heavy hot spot", si.throughput() > locking.throughput(),
                  f("{:.0f} vs {:.0f} commits/1k ticks", si.throughput(), locking.throughput()));
    checks.report("2PL spends more time blocked and deadlocks more",
                  locking.blocked_share() > si.blocked_share() && locking.deadlocks > si.deadlocks,
                  f("blocked {:.0%} vs {:.0%}, deadlocks {} vs {}", locking.blocked_share(), si.blocked_share(),
                    locking.deadlocks, si.deadlocks));
    auto cycle = find_cycle({{"a", {"b"}}, {"b", {"a"}}, {"c", {"a"}}});
    std::sort(cycle.begin(), cycle.end());
    checks.report("find_cycle ignores a waiter that is not on the cycle", cycle == std::vector<std::string>{"a", "b"},
                  f("cycle {}", cycle));
}

}  // namespace

int main() {
    check_oracle();
    check_matrix();
    check_random_histories();
    check_lost_updates();
    check_locks();
    check_vacuum();
    check_negative_controls();
    check_contention();
    return checks.finish();
}
