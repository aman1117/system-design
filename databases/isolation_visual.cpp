/// Step-by-step terminal walkthrough: two transactions interleaving under each isolation level.
///
/// What it shows: for three classic races (lost update, write skew, double booking) it runs the same
/// interleaving on READ COMMITTED, InnoDB REPEATABLE READ, snapshot isolation, SSI and strict 2PL,
/// printing every statement in a two-column timeline with its result, who waits for whom, who gets
/// aborted, the version chain of every row after each step (MVCC engines) or the locks (2PL), the SSI
/// read-write anti-dependency edges, and the oracle's verdict (is there a serial order that explains
/// what happened?).
///
/// Key idea: the same application code and the same timing produce a correct result, a silently wrong
/// result, a wait, or an abort depending only on the isolation level.
///
///     ./run databases/isolation_visual               (press Enter between scenarios)
///     ./run databases/isolation_visual --no-pause
#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"
#include "databases/anomalies.hpp"

using namespace databases;

namespace {

const std::size_t COLUMN = 34;  // characters per transaction in the timeline

using EngineChoice = std::optional<Level>;  // an isolation level of the MVCC store, or nothing for 2PL
const EngineChoice TWO_PHASE_LOCKING = std::nullopt;

std::string full_name(const EngineChoice& engine) {
    if (!engine) return "strict 2PL (lock-based SERIALIZABLE)";
    switch (*engine) {
        case Level::MySqlRepeatableRead:
            return "InnoDB REPEATABLE READ";
        case Level::Snapshot:
            return "SNAPSHOT (= PostgreSQL REPEATABLE READ)";
        case Level::Serializable:
            return "SERIALIZABLE (SSI, as in PostgreSQL)";
        default:
            return level_name(*engine);
    }
}

std::string statement_text(const Op& op) {
    switch (op.kind) {
        case Op::Read:
            return "read " + op.key;
        case Op::Write:
            return "write " + op.key + " " + op.value.text();
        case Op::Scan:
            return "scan " + op.key + " " + op.end;
        case Op::Increment:
            return f("UPDATE {} = {} + {}", op.key, op.key, op.value.text());
        case Op::ReadForUpdate:
            return "SELECT FOR UPDATE " + op.key;
        default:
            return "";
    }
}
std::string short_reason(const std::string& reason) {
    if (contains(reason, "read/write") || contains(reason, "SSI")) return "SSI rw-dependency pivot";
    if (contains(reason, "concurrent update")) return "concurrent update";
    return reason;
}
/// "read x -> 0", "write x 1  ... WAITS for T2", "COMMIT", "ABORT: concurrent update".
std::string event_text(const Event& e) {
    if (e.kind == "commit") return "COMMIT";
    if (e.kind == "aborted") return "ABORT: " + short_reason(e.reason);
    const std::string text = statement_text(e.op);
    if (e.kind == "blocked") return text + "  ... WAITS for " + join(e.waits, ",");
    if (!e.op.returns_data()) return text;
    return text + " -> " + (e.answer == Answer(Rows()) ? "{}" : repr(e.answer));
}

/// Every version of every row: "x=[0·init 1·T1*]". A star marks an uncommitted version.
std::string state_text(const MVCCStore& store, const std::set<std::string>& keys) {
    std::vector<std::string> rows;
    for (const std::string& key : keys) {
        if (!store.versions.contains(key)) continue;
        std::vector<std::string> chain;
        for (const Version& v : store.versions.at(key))
            chain.push_back(v.value.text() + "·" + (v.creator.empty() ? "init" : v.creator) + (v.commit_ts ? "" : "*"));
        rows.push_back(key + "=[" + join(chain, " ") + "]");
    }
    return join(rows, "  ");
}
/// Who holds which lock: "locks x:{'T1': 'S', 'T2': 'S'}".
std::string state_text(const TwoPLStore& store, const std::set<std::string>& keys) {
    std::vector<std::string> rows;
    for (const auto& [key, holders] : store.locks.held) {
        if (!keys.count(key)) continue;
        std::map<std::string, std::string> modes;
        for (const auto& [tx, mode] : holders) modes[tx] = mode == LockManager::S ? "S" : "X";
        rows.push_back(key + ":" + repr(modes));
    }
    return "locks " + (rows.empty() ? "none" : join(rows, ", "));
}

/// Run the interleaving and print one line per event.
template <Engine Store>
Outcome timeline(const Anomaly& a, Store& store) {
    std::set<std::string> keys;
    for (const auto& [key, value] : a.initial) keys.insert(key);
    if (keys.count("room1")) keys.insert({"r1:0900", "r1:0930"});  // the rows the bookings insert
    keys.erase("r1:1400");
    int step = 0;
    return run(store, a.programs, a.schedule, [&](const Event& e) {
        const std::string text = utf8_prefix(event_text(e), COLUMN);
        print("   {:4} {} {} {}", ++step, ljust(e.txn == "T1" ? text : "", COLUMN),
              ljust(e.txn == "T1" ? "" : text, COLUMN), state_text(store, keys));
    });
}

void show(const Anomaly& a, const EngineChoice& engine) {
    print("\n── {} under {} {}", a.title, full_name(engine), repeat("─", 10));
    print("   {}", a.story);
    print("   {:4} {} {} state after the step", "step", ljust("T1", COLUMN), ljust("T2", COLUMN));

    Outcome out;
    std::set<std::string> edges;
    if (!engine) {
        TwoPLStore store(a.initial);
        out = timeline(a, store);
    } else {
        MVCCStore store(a.initial, *engine);
        out = timeline(a, store);
        for (const auto& [writer, tx] : store.txns)
            for (const std::string& reader : tx.in_rw) edges.insert(reader + " -> " + writer);
    }
    print("   final committed state: {}", out.final_state);
    if (engine == Level::Serializable)
        print("   SSI rw-antidependency edges (reader -> writer whose write it did not see): {}",
              join({edges.begin(), edges.end()}, ", "));
    std::string verdict =
        "ANOMALY. No serial order of the committed transactions gives these reads and this final state.";
    if (const auto order = find_serial_order(a.programs, a.initial, out)) {
        verdict = "serializable, equivalent to running " + join(*order, " then ");
        if (!out.aborted.empty())
            verdict += " (aborted: " + join(out.aborted.keys(), ", ") + "; the application retries)";
    }
    print("   VERDICT: {}", verdict);
}

}  // namespace

int main(int argc, char** argv) {
    Args args(argc, argv, "Two transactions, one interleaving, five engines: what every statement sees.");
    if (args.flag("--no-pause", "do not wait for Enter between scenarios")) no_pause();
    args.done();

    print("Two transactions, one interleaving, five engines. '*' marks an uncommitted version;");
    print("'value·T1' is a version written by T1. Versions are never overwritten in place;");
    print("each engine decides which one a reader sees, and whether a writer must wait or abort.");
    const std::vector<std::pair<std::string, std::vector<EngineChoice>>> scenarios = {
        {"lost_update", {Level::ReadCommitted, Level::MySqlRepeatableRead, Level::Snapshot, TWO_PHASE_LOCKING}},
        {"write_skew", {Level::Snapshot, Level::Serializable, TWO_PHASE_LOCKING}},
        {"phantom_skew", {Level::Snapshot, Level::Serializable}},
    };
    for (const auto& [key, engines] : scenarios)
        for (const EngineChoice& engine : engines) {
            show(anomaly(key), engine);
            pause("  [Enter] ");
        }
    print("\nTakeaways: READ COMMITTED and InnoDB REPEATABLE READ lose the update; snapshot");
    print("isolation aborts the second writer but lets write skew and double booking through;");
    print("SSI aborts the pivot; 2PL serializes by waiting (and breaks deadlocks by aborting).");
}
