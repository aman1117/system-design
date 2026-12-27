/// Two short demonstrations of the MVCC store in mvcc.hpp: write skew under each isolation level,
/// and a long transaction that stops vacuum from removing old versions.
///
///     ./run databases/mvcc
#include "databases/mvcc.hpp"

using namespace databases;

namespace {

/// A doctor on call (1) goes off call (0) if the other one is still on.
Transaction doctor(std::string me, std::string other) {
    const Value a = co_await read(me);
    const Value b = co_await read(other);
    if (a.number() + b.number() >= 2) co_await write(me, 0);
}

void write_skew() {
    const Programs programs = {{"T1", [] { return doctor("alice", "bob"); }},
                               {"T2", [] { return doctor("bob", "alice"); }}};
    const Schedule schedule = {"T1", "T1", "T2", "T2", "T1", "T2", "T1", "T2"};
    const State initial = {{"alice", 1}, {"bob", 1}};
    print("Write skew: two doctors on call, each goes off call if the other is still on.");
    for (const Level level : LEVELS) {
        MVCCStore store(initial, level);
        const Outcome out = run(store, programs, schedule);
        const auto order = find_serial_order(programs, initial, out);
        print("  {:22} committed={:12} aborted={:8} final={}  -> {}", level_name(level), out.committed,
              out.aborted.keys(), out.final_state, order ? "serializable as " + repr(*order) : "ANOMALY");
    }
}

void vacuum() {
    MVCCStore store({{"x", 0}}, Level::Snapshot);
    MVCCStore::Txn& reader = store.begin("long");
    store.execute(reader, read("x"));
    for (int i = 0; i < 5; ++i) {
        MVCCStore::Txn& writer = store.begin("w" + std::to_string(i));
        store.execute(writer, write("x", i + 1));
        store.commit(writer);
    }
    const i64 before = store.version_count();
    print("\nVacuum: 5 updates of x while a long transaction holds an old snapshot -> {} versions; vacuum removes {}",
          before, store.vacuum());
    store.commit(reader);
    const i64 removed = store.vacuum();
    print("long transaction commits -> vacuum removes {}, {} version left: {}", removed, store.version_count(),
          store.versions.at("x"));
}

}  // namespace

int main() {
    write_skew();
    vacuum();
}
