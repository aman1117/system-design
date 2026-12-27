#pragma once
/// @file
/// Contention simulator: throughput, abort rate, waiting and correctness of 2PL vs snapshot isolation
/// vs SSI vs READ COMMITTED as the number of hot rows shrinks.
///
/// What it builds: a closed-loop, tick-based simulation. `clients` sessions each run transactions
/// back to back on the same engine (the real MVCCStore / TwoPLStore of this folder). Every tick,
/// every session that is not backing off sends one statement; a statement that hits a lock waits (the
/// tick is lost); a deadlock is broken by aborting the youngest transaction in the cycle; an aborted
/// transaction is retried after a random backoff of 1-4 ticks.
///
/// Half of the transactions are read-only reports (read 6 random rows), half are updates that do a
/// read-modify-write of 2 distinct rows (`v = read(k); write(k, v + 1)`). Because each committed
/// update adds exactly 2 to the sum of all rows, the final sum tells you how many increments were
/// LOST: zero for every serializable engine, and positive for READ COMMITTED.
///
/// Key idea: pessimistic (2PL) and optimistic/multi-version (SI, SSI) concurrency fail differently
/// under contention. 2PL makes transactions wait (readers block writers, upgrades deadlock); SI and
/// SSI never block readers but abort writers that lose a race. Neither is free; READ COMMITTED is the
/// fastest because it silently gives wrong answers.
///
///     ./run databases/contention

#include "databases/mvcc.hpp"
#include "databases/twopl.hpp"

namespace databases {

struct Workload {
    int clients = 8;
    int ticks = 2000;
    i64 seed = 0;
    double read_only_share = 0.5;
    int reads_per_report = 6;
    int rows_per_update = 2;
    bool for_update = false;  ///< updates read with SELECT ... FOR UPDATE
    int vacuum_every = 25;    ///< ticks between two vacuums; 0 = never
    int long_txn_from = -1;   ///< if >= 0, one more transaction stays open from this tick ...
    int long_txn_to = -1;     ///< ... to this one, holding its snapshot
};

/// What one run measured.
struct Metrics {
    int ticks = 0;
    i64 commits = 0, aborts = 0, deadlocks = 0;
    i64 busy_ticks = 0;         ///< statements sent, also the ones that had to wait
    i64 blocked_ticks = 0;      ///< statements that had to wait
    i64 increments = 0;         ///< `+ 1` writes of committed transactions
    i64 final_sum = 0;          ///< the sum of all rows at the end: the increments that survived
    std::vector<i64> versions;  ///< row versions stored after every tick (MVCC engines only)

    i64 lost_increments() const { return increments - final_sum; }
    double throughput() const { return 1000.0 * static_cast<double>(commits) / ticks; }  ///< commits per 1,000 ticks
    double abort_rate() const { return share(aborts, aborts + commits); }
    double blocked_share() const { return share(blocked_ticks, busy_ticks); }
    double lost_share() const { return share(lost_increments(), increments); }
    i64 peak_versions() const { return versions.empty() ? 0 : *std::max_element(versions.begin(), versions.end()); }

  private:
    static double share(i64 part, i64 whole) {
        return static_cast<double>(part) / static_cast<double>(std::max<i64>(1, whole));
    }
};

inline Transaction report(std::vector<std::string> rows) {
    for (const std::string& row : rows) co_await read(row);
}
inline Transaction update(std::vector<std::string> rows, bool for_update) {
    const auto get = for_update ? read_for_update : read;
    for (const std::string& row : rows) {
        const Value v = co_await get(row);
        co_await write(row, v.number() + 1);
    }
}

struct Job {
    Program program;
    i64 increments = 0;  ///< how many rows it adds 1 to
};
/// Draw the next transaction of a client: a report or an update.
inline Job random_job(Random& rng, const std::vector<std::string>& rows, const Workload& w) {
    if (rng.random() < w.read_only_share) {
        const auto some = rng.sample(rows, std::min<i64>(w.reads_per_report, static_cast<i64>(rows.size())));
        return {[some] { return report(some); }, 0};
    }
    const auto some = rng.sample(rows, w.rows_per_update);
    return {[some, lock = w.for_update] { return update(some, lock); }, w.rows_per_update};
}

/// Run the closed loop on `store`, which must hold a number in every one of `rows`.
template <Engine Store>
Metrics simulate_on(Store& store, const std::vector<std::string>& rows, const Workload& w) {
    struct Client {
        std::string id;
        Job job{};                          // repeated until it commits
        typename Store::Txn* tx = nullptr;  // empty between a commit or an abort and the next attempt
        std::optional<Transaction> code{};
        std::optional<Op> op{};  // sent but not answered yet
        Answer answer{};
        std::set<std::string> waits_for{};
        int resume_at = 0;  // backing off before this tick
        int seq = 0;        // the largest is the youngest transaction
    };
    std::vector<Client> clients;
    for (int i = 0; i < w.clients; ++i) clients.push_back({.id = "c" + std::to_string(i)});
    Random rng(w.seed);
    int last_seq = 0;
    Metrics m;
    m.ticks = w.ticks;

    const auto start = [&](Client& c) {
        if (!c.job.program) {
            c.job = random_job(rng, rows, w);
            c.seq = ++last_seq;
        }
        c.tx = &store.begin(f("{}#{}", c.id, c.seq));
        c.code = c.job.program();
        c.op.reset();
        c.answer = {};
    };
    const auto end_attempt = [](Client& c) {
        c.tx = nullptr;
        c.waits_for.clear();
    };
    const auto back_off = [&](Client& c, int tick) {
        end_attempt(c);
        ++m.aborts;
        c.resume_at = tick + static_cast<int>(rng.randint(1, 4));
        c.seq = ++last_seq;
    };
    const auto send_statement = [&](Client& c, int tick) {
        if (!c.op) c.op = c.code->next(c.answer).value_or(Op{Op::Commit});
        try {
            if (c.op->kind == Op::Commit) {
                store.commit(*c.tx);
                ++m.commits;
                m.increments += c.job.increments;
                c.job = {};
                end_attempt(c);
                return;
            }
            c.answer = store.execute(*c.tx, *c.op);
            c.op.reset();
            c.waits_for.clear();
        } catch (const Blocked& b) {
            c.waits_for = b.holders;
            ++m.blocked_ticks;
        } catch (const Aborted&) {
            back_off(c, tick);
        }
    };
    const auto deadlock = [&] {
        WaitGraph waits;
        for (const Client& c : clients)
            if (c.tx && !c.waits_for.empty()) waits[c.tx->name] = c.waits_for;
        return find_cycle(waits);
    };

    typename Store::Txn* long_txn = nullptr;
    for (int tick = 0; tick < w.ticks; ++tick) {
        if (tick == w.long_txn_from) {
            long_txn = &store.begin("long-report");
            store.execute(*long_txn, read(rows[0]));
        }
        if (tick == w.long_txn_to && long_txn) {
            store.commit(*long_txn);
            long_txn = nullptr;
        }
        for (int i = 0; i < w.clients; ++i) {
            // Start with another client in every tick, so that nobody is always first.
            Client& c = clients[static_cast<std::size_t>((tick + i) % w.clients)];
            if (tick < c.resume_at) continue;
            if (!c.tx) start(c);
            ++m.busy_ticks;
            send_statement(c, tick);
        }
        for (auto cycle = deadlock(); !cycle.empty(); cycle = deadlock()) {
            Client* victim = nullptr;
            for (Client& c : clients)
                if (c.tx && std::count(cycle.begin(), cycle.end(), c.tx->name) && (!victim || c.seq > victim->seq))
                    victim = &c;
            store.abort(*victim->tx);
            ++m.deadlocks;
            back_off(*victim, tick);
        }
        if constexpr (requires { store.vacuum(); }) {  // a multi-version engine
            if (w.vacuum_every && tick % w.vacuum_every == 0) store.vacuum();
            m.versions.push_back(store.version_count());
        }
    }
    for (const auto& [row, value] : store.committed_state()) m.final_sum += value.number();
    return m;
}

/// The same on a fresh engine with n_rows rows: "2PL", "SI", "SSI" or "RC" (READ COMMITTED).
inline Metrics simulate(const std::string& engine, int n_rows, const Workload& w = {}) {
    std::vector<std::string> rows;
    State initial;
    for (int i = 0; i < n_rows; ++i) {
        rows.push_back(f("k{:04}", i));
        initial[rows.back()] = 0;
    }
    if (engine == "2PL") {
        TwoPLStore store(initial);
        return simulate_on(store, rows, w);
    }
    static const std::map<std::string, Level> levels = {
        {"SI", Level::Snapshot}, {"SSI", Level::Serializable}, {"RC", Level::ReadCommitted}};
    MVCCStore store(initial, levels.at(engine));
    return simulate_on(store, rows, w);
}

}  // namespace databases
