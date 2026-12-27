/// Correctness checks for aries.hpp: ARIES-style recovery of a STEAL / NO-FORCE page store, crashed
/// at hundreds of random durable actions (log flushes, page write-backs, the master record, log
/// truncation), including crashes in the middle of recovery itself. After every successful recovery
/// the database must equal the reference: the writes of the acknowledged commits, applied in commit
/// order. Negative controls remove one ingredient at a time (undo, redo, the pageLSN test, CLRs, the
/// WAL rule, redo from min recLSN) and must FAIL.
///
///   1. the textbook scenario: winner kept, loser and aborted transaction gone, exact counts
///   2. random crashes: recovered == reference; WAL invariant; crashes inside recovery
///   3. recovery is idempotent; repeating history; checkpoints bound redo and the log
///   4. negative controls
///
///     ./run storage_engines/recovery_check
#include "storage_engines/aries.hpp"

#include "common/check.hpp"

using namespace storage_engines;

const int SEEDS = 500;

/// One crash test per seed, added up: `wrong` counts the seeds that ended with a wrong database.
CrashStats run_many(int n, const CrashTestOptions& o = {}) {
    CrashStats total;
    for (int seed = 0; seed < n; ++seed) total += crash_test(seed, o);
    return total;
}

void check_scenario(Checks& checks) {
    checks.section("1. The textbook scenario (T1 commits, T2 in flight, T3 aborted, fuzzy checkpoint)");
    Scenario crash = scenario();
    ARIES db(crash.storage, 2);
    const RecoveryStats s = db.recover();
    const std::vector<i64> got = db.read_all();
    checks.report("recovered == T1's writes only", got == EXPECTED_AFTER_SCENARIO,
                  f("{}; analysis from LSN {}, {} loser", got, s.analysis_start, s.losers));
    std::vector<int> written;
    for (std::size_t i = 0; i < 4; ++i) written.push_back(db.recovery_log.at(i).kind);
    checks.report("redo from min recLSN, skips what pageLSN says is on disk; undo writes CLRs",
                  s.redo_start == 2 && s.redone == 3 && s.skipped_page_lsn == 3 && s.undone == 3 &&
                      written == std::vector<int>{Rec::Clr, Rec::Clr, Rec::Clr, Rec::End},
                  f("redo from LSN {}: {} redone, {} skipped by pageLSN; {} undone with CLRs", s.redo_start, s.redone,
                    s.skipped_page_lsn, s.undone));
}

CrashStats check_random_crashes(Checks& checks) {
    checks.section(f("2. Random power cuts ({} seeds x 3 rounds; recovery itself cut at random)", SEEDS));
    const CrashStats t = run_many(SEEDS);
    Dict<std::string, i64> phases;  // of the crashes inside recovery
    for (const auto& [site, n] : t.sites)
        if (!contains(site, "normal operation") && !contains(site, "between"))
            phases[replace_all(split(site, " during ").at(1), "end-of-recovery ", "")] += n;
    std::vector<std::string> per_phase;
    for (const auto& [phase, n] : most_common(phases)) per_phase.push_back(f("{} in {}", n, phase));

    checks.report("ARIES: recovered == committed writes after every crash", t.wrong == 0 && t.crashes >= 1000,
                  f("{:,} crashes, {:,} commits, {:,} aborts, {:,} losers rolled back; {} of {} trials wrong",
                    t.crashes, t.commits, t.aborts, t.losers, t.wrong, SEEDS));
    checks.report("crashes during recovery are recovered from too (CLRs, idempotent redo)",
                  t.recovery_crashes >= 300 && t.wrong == 0,
                  f("{} crashes inside recovery: {}; {} of {} trials wrong", t.recovery_crashes, join(per_phase, ", "),
                    t.wrong, SEEDS));
    checks.report("WAL rule: no page on disk ever has a pageLSN beyond the durable log", t.wal_violations == 0,
                  f("{} violations at {:,} crashes", t.wal_violations, t.crashes));
    return t;
}

void check_properties(Checks& checks, const CrashStats& t) {
    checks.section("3. Idempotence, repeating history, bounded recovery");
    int same = 0;
    i64 redone_again = 0;
    for (int seed = 0; seed < 100; ++seed) {
        Random rng(seed);
        StableStorage st(6, 3);
        {
            ARIES db(st, 3);
            const std::vector<int> running = {db.begin(), db.begin(), db.begin()};
            for (int i = 0; i < 40; ++i) {
                const int txn = rng.choice(running);
                const int page = static_cast<int>(rng.randrange(6)), slot = static_cast<int>(rng.randrange(3));
                const Action::Kind kind = rng.choice(std::vector<Action::Kind>{Action::Set, Action::Add});
                db.update(txn, page, slot, {kind, rng.randrange(1, 100)});
                if (rng.random() < 0.2) db.flush_random_page(rng);
            }
            db.commit(running[0]);  // the first wins, the other two are losers
        }
        StableStorage once = st;
        ARIES reference(once, 2);
        reference.recover();
        ARIES(st, 2).recover();  // and crash at once: its dirty pages were never written back
        redone_again += ARIES(st, 2).recover().redone;
        ARIES db(st, 2);
        redone_again += db.recover().redone;
        same += db.read_all() == reference.read_all();
    }
    checks.report("recover, crash, recover, crash, recover == recover once", same == 100 && redone_again > 0,
                  f("{}/100 histories identical; the 2nd and 3rd recoveries redid {} records (NO-FORCE: pages recovery "
                    "dirtied but never wrote back are redone)",
                    same, redone_again));
    checks.report("redo repeats history: it reapplies losers' changes too, then undo removes them",
                  t.redone_loser > 0 && t.undone > 0,
                  f("{:,} loser updates redone, {:,} changes undone, {:,} redo records skipped by pageLSN",
                    t.redone_loser, t.undone, t.skipped_page_lsn));
    const double written = static_cast<double>(t.log_span) / static_cast<double>(t.crashes);
    const double span = static_cast<double>(t.redo_span) / static_cast<double>(t.crashes);
    checks.report("fuzzy checkpoints bound recovery: redo starts at min recLSN, log truncated",
                  span < written && t.max_log < 120,
                  f("redo scanned {:.0f} of the {:.0f} LSNs written so far, on average; the durable log never held "
                    "more than {} records",
                    span, written, t.max_log));
    const CrashStats physical = run_many(200, {.ops = {Action::Set}, .knobs = {.page_lsn_check = false}});
    checks.report("physical before/after images: even redo WITHOUT the pageLSN test is correct", physical.wrong == 0,
                  f("{} crashes, set-only workload, {} of 200 trials wrong", physical.crashes, physical.wrong));
}

void check_negative(Checks& checks) {
    checks.section("4. Negative controls: remove one ingredient, the same test must fail");
    const std::vector<std::pair<std::string, CrashTestOptions>> cases = {
        {"redo-only recovery (no undo) under STEAL", {.knobs = {.undo = false}}},
        {"undo-only recovery (no redo) under NO-FORCE", {.knobs = {.redo = false}}},
        {"redo ignores pageLSN with 'add' updates (non-idempotent)", {.knobs = {.page_lsn_check = false}}},
        {"undo without CLRs", {.knobs = {.clrs = false}}},
        {"undo without CLRs, no crash during recovery", {.recovery_crash_p = 0.0, .knobs = {.clrs = false}}},
        {"pages written before their log records (no WAL rule)", {.knobs = {.wal_rule = false}}},
        {"redo starts at the checkpoint instead of min recLSN", {.knobs = {.redo_from_checkpoint = true}}},
    };
    for (const auto& [name, options] : cases) {
        const CrashStats t = run_many(200, options);
        checks.report("negative control: " + name, t.wrong > 0,
                      f("{} of 200 trials end wrong{}", t.wrong,
                        options.knobs.wal_rule ? "" : f(", {} WAL violations", t.wal_violations)));
    }
}

int main() {
    Checks checks("Recovery (ARIES)");
    check_scenario(checks);
    const CrashStats t = check_random_crashes(checks);
    check_properties(checks, t);
    check_negative(checks);
    return checks.finish();
}
