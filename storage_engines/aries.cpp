/// One crash, recovered step by step with ARIES (aries.hpp): the durable log, the pages on disk, the
/// three recovery passes and the records they write.
///
///     ./run storage_engines/aries
#include "storage_engines/aries.hpp"

using namespace storage_engines;

int main() {
    Scenario crash = scenario();
    StableStorage& st = crash.storage;
    print("Pages p0..p2 with 2 slots each, a 2-frame buffer pool (so it must STEAL).\n");
    print("Durable log at the crash:");
    for (const Rec& r : st.log) print("    {}", r);
    std::map<int, std::pair<i64, std::vector<i64>>> pages;
    for (int p = 0; p < 3; ++p) pages[p] = {st.pages[p].lsn, st.pages[p].slots};
    print("\nDisk pages at the crash (pageLSN, slots): {}", pages);
    print("T1 committed; T2 is in flight; T3 aborted. Power cut.\n");

    ARIES db(st, 2);
    const RecoveryStats s = db.recover();
    print("Analysis from LSN {}: {} loser (T{}).", s.analysis_start, s.losers, crash.t2);
    print(
        "Redo from min recLSN = {}: {} redone ({} of them the loser's: repeating history), {} skipped by pageLSN, {} "
        "by recLSN.",
        s.redo_start, s.redone, s.redone_loser, s.skipped_page_lsn, s.skipped_dpt);
    print("Undo: {} change(s) of T{} rolled back with CLRs.", s.undone, crash.t2);
    print("Records written by recovery (the log was then truncated to LSN {} by the end-of-recovery checkpoint):",
          st.base);
    for (const Rec& r : db.recovery_log) print("    {}", r);
    print("\nDatabase after recovery: {}", db.read_all());
    print("Expected (T1 only):       {}", EXPECTED_AFTER_SCENARIO);
}
