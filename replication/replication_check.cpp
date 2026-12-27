/// Correctness checks for everything in replication/: every clock, CRDT, Merkle diff, replication mode
/// and quorum rule is tested against its definition (brute-force happens-before, a sequential
/// specification, a closed-form probability, or an invariant such as "no acknowledged write is lost")
/// over many seeded random trials. Negative controls show that deliberately broken variants FAIL the
/// same tests, so the tests have teeth.
///
///   1. clocks: vector clocks == brute-force happens-before; Lamport and HLC respect it; HLC stays
///      within the clock skew of physical time
///   2. state-based CRDTs: merge is commutative, associative, idempotent; replicas converge under
///      random delivery with duplicates; a naive counter merge overcounts (negative control)
///   3. RGA and OT: RGA replicas converge under random order + duplicates; OT satisfies TP1 but not
///      TP2; index-based edits without transformation diverge (negative control)
///   4. Merkle anti-entropy finds exactly the differing keys with O(d log n) hashes
///   5. single leader: no acked write lost with semi-sync/sync failover; async loses them (negative
///      control); read-your-writes, monotonic reads and consistent prefix fixes; row-based vs
///      statement-based logs; follower bootstrap from snapshot + log
///   6. leaderless: R + W > N sees the latest write; PBS model == cluster == closed form; siblings;
///      sloppy quorum + hinted handoff; read repair; Merkle anti-entropy; availability
///   7. last-writer-wins with skewed clocks loses writes (negative control); vector clocks don't
///   8. failure detection: phi == its integral definition and is calibrated (10^-phi mistakes) when
///      arrivals are normal; one phi threshold adapts per link where a fixed timeout tuned on a quiet
///      link floods false positives under GC pauses (negative control); SWIM's preference rules are
///      order-independent (last-arrival-wins is not); first detection ~ e/(e-1) periods; round-robin
///      bounds probe gaps by 2m - 1 (random does not); per-probe false-suspicion probability ==
///      closed form; suspicion stops false removals (basic SWIM does not); dissemination grows like
///      ln n at a constant ~2 messages per member per period
///
///     ./run replication/replication_check
#include <cmath>
#include <functional>
#include <numbers>
#include <set>

#include "common/check.hpp"
#include "common/stats.hpp"
#include "replication/crdt.hpp"
#include "replication/leader_follower.hpp"
#include "replication/leaderless.hpp"
#include "replication/membership.hpp"

using namespace replication;

namespace {

using Strings = std::vector<std::string>;

/// Are all values the same?
template <class T>
bool all_equal(const std::vector<T>& v) {
    return std::adjacent_find(v.begin(), v.end(), std::not_equal_to<>()) == v.end();
}

// ---------------------------------------------------------------- 1. clocks

void check_clocks(Checks& checks) {
    checks.section("1. Clocks: Lamport, vector, hybrid logical");
    int pairs = 0, vc_ok = 0, lamport_ok = 0, hlc_ok = 0, concurrent = 0, lamport_orders = 0;
    bool monotone = true, bounded = true;
    i64 max_gap = 0, max_c = 0;
    for (int seed = 0; seed < 150; ++seed) {
        const std::vector<Event> events = random_history(4, 40, seed, {.max_skew_ms = 20, .step_ms = 0.5}).events;
        const auto before = happens_before_matrix(events);
        for (std::size_t i = 0; i < events.size(); ++i)
            for (std::size_t j = i + 1; j < events.size(); ++j) {
                const Event &a = events[i], &b = events[j];
                const Order truth = before[j][i] ? Order::Before : before[i][j] ? Order::After : Order::Concurrent;
                ++pairs;
                vc_ok += vc_compare(a.vc, b.vc) == truth;
                lamport_ok += truth != Order::Before || a.lamport < b.lamport;  // "a -> b implies ...": only then
                hlc_ok += truth != Order::Before || a.hlc < b.hlc;
                if (truth == Order::Concurrent) {
                    ++concurrent;
                    lamport_orders += a.lamport != b.lamport;
                }
            }
        std::map<i64, HLC::Time> last;
        for (const Event& e : events) {
            if (const auto it = last.find(e.proc); it != last.end() && !(e.hlc > it->second)) monotone = false;
            last[e.proc] = e.hlc;
            const i64 gap = e.hlc.l - e.pt;
            max_gap = std::max(max_gap, gap);
            max_c = std::max(max_c, e.hlc.c);
            if (gap > 21) bounded = false;  // 20 ms of skew, and 1 ms because the clocks cut to whole ms
        }
    }
    checks.report("vector-clock comparison == brute-force happens-before", vc_ok == pairs,
                  f("{:,} event pairs in 150 random executions", pairs));
    checks.report("Lamport and HLC: a -> b implies ts(a) < ts(b)", lamport_ok == pairs && hlc_ok == pairs,
                  f("Lamport also orders {:,} of {:,} concurrent pairs: it cannot detect concurrency", lamport_orders,
                    concurrent));
    checks.report("HLC is monotone per process and l - pt stays within the clock skew", monotone && bounded,
                  f("max l - pt = {} ms with skew up to 20 ms; max counter c = {}", max_gap, max_c));
}

// ---------------------------------------------------------------- 2. state-based CRDTs

/// One random operation at replica r. `expected` follows the true value of the counters.
GCounter random_op(const GCounter& s, const std::string& r, int, Random& rng, i64& expected) {
    const i64 n = rng.randint(1, 5);
    expected += n;
    return s.increment(r, n);
}
PNCounter random_op(const PNCounter& s, const std::string& r, int, Random& rng, i64& expected) {
    const i64 n = rng.randint(1, 5);
    const bool down = rng.random() < 0.4;
    expected += down ? -n : n;
    return down ? s.decrement(r, n) : s.increment(r, n);
}
LWWRegister random_op(const LWWRegister& s, const std::string& r, int step, Random&, i64&) {
    return s.assign("v" + std::to_string(step), step, r);
}
MVRegister random_op(const MVRegister& s, const std::string& r, int step, Random&, i64&) {
    return s.assign(r, "v" + std::to_string(step));
}
ORSet random_op(const ORSet& s, const std::string& r, int step, Random& rng, i64&) {
    const std::string element(1, rng.choice("abcd"));
    return rng.random() < 0.6 ? s.add(element, {r, step}) : s.remove(element);
}

template <class T>
struct Trial {
    std::vector<T> pool;      ///< states seen on the way
    std::vector<T> replicas;  ///< after everything has been delivered
    i64 expected = 0;         ///< what a counter should say
};
/// Replicas do random operations and receive random snapshots of each other's state: duplicated,
/// reordered and stale. At the end every replica receives every final state twice.
template <class T>
Trial<T> run_crdt(int seed) {
    constexpr int REPLICAS = 3, STEPS = 40;
    struct InFlight {
        i64 to;
        T state;
    };
    Random rng(seed);
    Trial<T> out;
    out.replicas.resize(REPLICAS);
    std::vector<InFlight> in_flight;
    for (int step = 1; step <= STEPS; ++step) {
        const i64 r = rng.randrange(REPLICAS);
        if (!in_flight.empty() && rng.random() < 0.4) {
            const auto next = in_flight.begin() + rng.randrange(static_cast<i64>(in_flight.size()));
            const InFlight m = *next;
            in_flight.erase(next);
            out.replicas[m.to] = out.replicas[m.to].merge(m.state);
            if (rng.random() < 0.3) in_flight.push_back(m);  // it will be delivered again
        } else {
            out.replicas[r] = random_op(out.replicas[r], "R" + std::to_string(r), step, rng, out.expected);
            in_flight.push_back({rng.randrange(REPLICAS), out.replicas[r]});
        }
        out.pool.push_back(out.replicas[r]);
    }
    std::vector<InFlight> finals;
    for (int twice = 0; twice < 2; ++twice)
        for (const T& state : out.replicas)
            for (i64 to = 0; to < REPLICAS; ++to) finals.push_back({to, state});
    rng.shuffle(finals);
    finals.insert(finals.end(), in_flight.begin(), in_flight.end());
    for (const InFlight& m : finals) out.replicas[m.to] = out.replicas[m.to].merge(m.state);
    return out;
}

template <class T>
void check_crdt(Checks& checks, const std::string& name) {
    int laws = 0, triples = 0;
    for (int seed = 0; seed < 60; ++seed) {
        const std::vector<T> pool = run_crdt<T>(seed).pool;
        Random rng(seed);
        for (int i = 0; i < 20; ++i) {
            const T &a = rng.choice(pool), &b = rng.choice(pool), &c = rng.choice(pool);
            const bool commutative = a.merge(b) == b.merge(a), idempotent = a.merge(a) == a;
            const bool associative = a.merge(b).merge(c) == a.merge(b.merge(c));
            ++triples;
            laws += commutative && associative && idempotent;
        }
    }
    constexpr bool counts = std::is_same_v<T, GCounter> || std::is_same_v<T, PNCounter>;
    int converged = 0, right_value = 0;
    for (int seed = 1000; seed < 1200; ++seed) {
        const Trial<T> t = run_crdt<T>(seed);
        converged += all_equal(t.replicas);
        if constexpr (counts) right_value += t.replicas[0].value() == t.expected;
    }
    checks.report(name + ": commutative, associative, idempotent; replicas converge",
                  laws == triples && converged == 200 && (!counts || right_value == 200),
                  f("{:,} law triples, {}/200 runs converged", triples, converged) +
                      (counts ? f(", value == true count in {}/200", right_value) : ""));
}

/// Broken on purpose: ADDS the other replica's counts, as if a state were a delta.
GCounter merge_by_adding(GCounter a, const GCounter& b) {
    for (const auto& [replica, n] : b.counts) a.counts[replica] += n;
    return a;
}

void check_crdts(Checks& checks) {
    checks.section("2. State-based CRDTs: semilattice laws and convergence");
    check_crdt<GCounter>(checks, "G-Counter");
    check_crdt<PNCounter>(checks, "PN-Counter");
    check_crdt<LWWRegister>(checks, "LWW-Register");
    check_crdt<MVRegister>(checks, "MV-Register");
    check_crdt<ORSet>(checks, "OR-Set");

    const ORSet both = ORSet().add("x", {"A", 1}), a = both.remove("x"), b = both.add("x", {"B", 2});
    const Strings ab = a.merge(b).values(), ba = b.merge(a).values();
    checks.report("OR-Set: an add concurrent with a remove wins", ab == Strings{"x"} && ba == Strings{"x"},
                  f("merged value {}", ab));

    int wrong = 0;
    double worst = 1;
    for (int seed = 0; seed < 200; ++seed) {
        Random rng(seed);
        std::vector<GCounter> replicas(3);
        const int total = 10;
        for (int i = 0; i < total; ++i) {
            const i64 r = rng.randrange(3);
            replicas[r] = replicas[r].increment("R" + std::to_string(r));
        }
        for (int i = 0; i < 6; ++i) {
            const i64 from = rng.randrange(3), to = rng.randrange(3);
            replicas[to] = merge_by_adding(replicas[to], replicas[from]);
        }
        const auto value = static_cast<double>(replicas[0].value());
        wrong += value != total;
        worst = std::max(worst, value / total);
    }
    checks.report("negative control: merge = sum (not idempotent) overcounts under re-delivery", wrong > 150,
                  f("{}/200 runs wrong, worst {:.1f}x the true count", wrong, worst));

    const int one = gossip_rounds(500, 1, 1), two = gossip_rounds(500, 2, 1), four = gossip_rounds(500, 4, 1);
    checks.report("gossip of a G-Set reaches all 500 replicas, faster with more fanout",
                  one > two && two > four && one < 40,
                  f("fanout 1: {} rounds, fanout 2: {} rounds, fanout 4: {} rounds", one, two, four));
}

// ---------------------------------------------------------------- 3. RGA and OT

/// Three replicas edit "hello" and exchange some of the edits; then each receives all of them in its
/// own random order, half of them twice.
std::vector<RGA> rga_trial(int seed) {
    Random rng(seed);
    std::vector<RGA> replicas = {RGA("R0"), RGA("R1"), RGA("R2")};
    const std::string hello = "hello";
    for (std::size_t i = 0; i < hello.size(); ++i) {
        const RGA::Op op = replicas[0].insert(static_cast<i64>(i), hello[i]);
        replicas[1].apply(op);
        replicas[2].apply(op);
    }
    std::vector<RGA::Op> log;
    for (int i = 0; i < 30; ++i) {
        RGA& r = replicas[rng.randrange(3)];
        if (!log.empty() && rng.random() < 0.3) {
            r.apply(rng.choice(log));
            continue;
        }
        const auto n = static_cast<i64>(r.text().size());
        if (n > 0 && rng.random() < 0.35) {
            log.push_back(r.remove(rng.randrange(n)));
        } else {
            const i64 pos = rng.randrange(n + 1);
            log.push_back(r.insert(pos, rng.choice("abcxyz")));
        }
    }
    for (RGA& r : replicas) {
        std::vector<RGA::Op> arriving = log;
        for (const RGA::Op& again : rng.sample(log, static_cast<i64>(log.size()) / 2)) arriving.push_back(again);
        rng.shuffle(arriving);
        for (const RGA::Op& op : arriving) r.apply(op);
    }
    return replicas;
}

TextOp random_edit(const std::string& s, int site, Random& rng) {
    const auto n = static_cast<i64>(s.size());
    if (n > 0 && rng.random() < 0.5) return {TextOp::Delete, rng.randrange(n)};
    return {TextOp::Insert, rng.randrange(n + 1), rng.choice("xyz"), site};
}

void check_rga_and_ot(Checks& checks) {
    checks.section("3. Collaborative text: RGA (CRDT) and OT");
    int converged = 0;
    std::size_t shortest = 1000, longest = 0;
    for (int seed = 0; seed < 300; ++seed) {
        Strings texts;
        bool nothing_waits = true;
        for (const RGA& r : rga_trial(seed)) {
            texts.push_back(r.text());
            nothing_waits &= r.pending.empty();
        }
        converged += all_equal(texts) && nothing_waits;
        shortest = std::min(shortest, texts[0].size()), longest = std::max(longest, texts[0].size());
    }
    checks.report(
        "RGA: replicas converge under random order and duplicate delivery", converged == 300,
        f("{}/300 runs, 3 replicas x 30 concurrent edits, final text {}-{} chars", converged, shortest, longest));

    Random rng(5);
    int same = 0;
    for (int script = 0; script < 200; ++script) {
        RGA r("solo");
        std::string s;
        for (int i = 0; i < 25; ++i) {
            if (!s.empty() && rng.random() < 0.3) {
                const i64 pos = rng.randrange(static_cast<i64>(s.size()));
                r.remove(pos);
                s.erase(s.begin() + pos);
            } else {
                const i64 pos = rng.randrange(static_cast<i64>(s.size()) + 1);
                const char ch = rng.choice("abc");
                r.insert(pos, ch);
                s.insert(s.begin() + pos, ch);
            }
        }
        same += r.text() == s;
    }
    checks.report("RGA with one writer == plain string editing (sequential spec)", same == 200,
                  f("{}/200 random edit scripts", same));

    const int n = 3000;
    int tp1 = 0, tp2_diverged = 0, naive_diverged = 0;
    for (int i = 0; i < n; ++i) {
        std::string s;
        for (i64 length = rng.randint(1, 5); length > 0; --length) s += rng.choice("abc");
        const TextOp a = random_edit(s, 1, rng), b = random_edit(s, 2, rng), c = random_edit(s, 3, rng);
        const TextOp a_after_b = ot_transform(a, b), b_after_a = ot_transform(b, a);
        const std::string ab = ot_apply(ot_apply(s, a), b_after_a), ba = ot_apply(ot_apply(s, b), a_after_b);
        tp1 += ab == ba;
        const TextOp c_after_ab = ot_transform(ot_transform(c, a), b_after_a);
        const TextOp c_after_ba = ot_transform(ot_transform(c, b), a_after_b);
        tp2_diverged += ot_apply(ab, c_after_ab) != ot_apply(ba, c_after_ba);
        naive_diverged +=
            naive_index_apply(naive_index_apply(s, a), b) != naive_index_apply(naive_index_apply(s, b), a);
    }
    checks.report("OT: TP1 holds (two sites, one concurrent op each, same document)", tp1 == n,
                  f("{}/{} random op pairs", tp1, n));
    checks.report(
        "OT: TP2 fails for 3 concurrent ops without a central order (why Jupiter/Docs serialize through a server)",
        tp2_diverged > 0, f("{}/{} triples diverge", tp2_diverged, n));
    checks.report("negative control: index-based edits applied without transformation diverge", naive_diverged > n / 4,
                  f("{}/{} pairs end with different documents", naive_diverged, n));
}

// ---------------------------------------------------------------- 4. Merkle trees

void check_merkle(Checks& checks) {
    checks.section("4. Merkle-tree anti-entropy");
    const int trials = 40;
    int exact = 0, within_bound = 0;
    double worst = 0;
    for (int seed = 0; seed < trials; ++seed) {
        const std::size_t d = std::vector<std::size_t>{0, 1, 3, 10, 30, 100}[seed % 6];
        const auto [a, b] = make_replicas(3000, static_cast<int>(d), seed);
        const Diff found = diff(MerkleTree(a, 10), MerkleTree(b, 10));
        std::set<std::string> truth;
        for (const auto& [key, value] : a)
            if (const auto it = b.find(key); it == b.end() || it->second != value) truth.insert(key);
        for (const auto& [key, value] : b)
            if (!a.count(key)) truth.insert(key);
        exact += found.keys == truth;
        const std::size_t bound = 1 + 2 * d * 10;
        within_bound += found.hashes <= bound && found.rounds <= 11;
        if (d > 0) worst = std::max(worst, static_cast<double>(found.hashes) / static_cast<double>(bound));
    }
    checks.report("diff() finds exactly the keys that differ (brute-force set comparison)", exact == trials,
                  f("{} replica pairs of ~3,000 keys, 0-100 differences", trials));
    checks.report("hashes exchanged <= 1 + 2 * d * depth, in depth + 1 round trips", within_bound == trials,
                  f("worst case used {:.0%} of the bound; naive exchange = 3,000 hashes", worst));

    Random rng(3);
    Table a = make_replicas(2000, 0, 3).first;
    MerkleTree t(a, 9);
    for (int i = 0; i < 200; ++i) {
        const std::string key = std::next(a.begin(), rng.randrange(static_cast<i64>(a.size())))->first;
        if (rng.random() < 0.2) {
            a.erase(key);
            t.update(key, std::nullopt);
        } else {
            a[key] = std::to_string(rng.randrange(1'000'000));
            t.update(key, a[key]);
        }
    }
    checks.report("incremental update (rehash one path) == rebuild from scratch", t.root() == MerkleTree(a, 9).root(),
                  "200 random updates and deletes, depth 9");
}

// ---------------------------------------------------------------- 5. single leader

void check_single_leader(Checks& checks) {
    checks.section("5. Single-leader replication");
    const Stall stall{2000, 2600};
    int safe = 0, trials = 0;
    for (int seed = 0; seed < 6; ++seed)
        for (const Mode mode : {Mode::SemiSync, Mode::Sync}) {
            const Run run =
                simulate({.n_writes = 4000, .mode = mode, .slow_follower = 2.0, .seed = seed, .stall = stall});
            for (const double crash : {1000.0, 2300.0, 2600.0, 3500.0}) {
                ++trials;
                safe += failover(run, crash).lost == 0;
            }
        }
    checks.report("semi-sync / sync + promote most up-to-date: no acknowledged write lost", safe == trials,
                  f("{} failovers, incl. during a 600 ms replication stall", trials));

    const Run async = simulate({.n_writes = 4000, .mode = Mode::Async, .seed = 1, .stall = stall});
    const Run impatient =
        simulate({.n_writes = 4000, .mode = Mode::SemiSync, .seed = 1, .stall = stall, .semisync_timeout_ms = 100});
    const auto [lost, acked] = failover(async, 2600);
    const i64 lost_t = failover(impatient, 2600).lost;
    checks.report("negative control: async (or semi-sync after its timeout) failover loses acked writes",
                  lost > 0 && lost_t > 0,
                  f("async lost {} of {:,}; semi-sync with 100 ms timeout lost {}", lost, acked, lost_t));

    const Run remote =
        simulate({.n_writes = 4000, .mode = Mode::SemiSync, .seed = 2, .stall = Stall{2000, 2600, {1, 2}}});
    i64 worst = 0;
    for (int seed = 0; seed < 10; ++seed) worst = std::max(worst, failover(remote, 2600, Promote::Random, seed).lost);
    checks.report("negative control: semi-sync but promoting a lagging follower loses acked writes",
                  worst > 0 && failover(remote, 2600).lost == 0,
                  f("up to {} lost vs 0 when promoting the most up-to-date one", worst));

    const Run run = simulate({.n_writes = 6000, .mode = Mode::Async, .slow_follower = 2.5, .seed = 3});
    const StaleReads plain = read_your_writes(run, 2.0), token = read_your_writes(run, 2.0, true);
    checks.report(
        "read-your-writes: LSN token removes stale reads", plain.stale > 0.1 && token.stale == 0,
        f("read 2 ms after ack: {:.1%} stale from a random follower, 0 with the token ({:.1%} routed to the leader)",
          plain.stale, token.to_leader));
    const double back_in_time = monotonic_reads(run, 0.5), pinned = monotonic_reads(run, 0.5, true);
    const double answer_first = consistent_prefix(1.0), one_log = consistent_prefix(1.0, true);
    checks.report("monotonic reads (sticky replica) and consistent prefix (same partition)",
                  back_in_time > 0 && pinned == 0 && answer_first > 0 && one_log == 0,
                  f("time-travel reads {:.1%} -> 0; answer-before-question {:.1%} -> 0", back_in_time, answer_first));

    Random rng(4);
    int diverged = 0, matching = 0;
    const auto key = [&] { return "k" + std::to_string(rng.randrange(20)); };
    for (int seed = 0; seed < 50; ++seed) {
        std::vector<Statement> statements;
        for (int i = 0; i < 40; ++i) {
            const Statement set{Statement::Set, key(), rng.randrange(100)};
            const Statement set_random{Statement::SetRandom, key()};
            const Statement set_now{Statement::SetNow, key()};
            statements.push_back(rng.choice(std::vector<Statement>{set, set_random, set_now}));
        }
        const auto [leader, log] = leader_execute(statements, seed);
        diverged += statement_replica(statements, seed + 1000) != leader;
        matching += row_replica(log) == leader && bootstrap_follower(log, rng.randrange(41)) == leader;
    }
    checks.report("row-based log replicas == leader; new follower from snapshot + log == leader", matching == 50,
                  "50 random workloads, snapshot at a random LSN");
    checks.report("negative control: statement-based replay of RAND()/NOW() diverges", diverged == 50,
                  f("{}/50 replicas differ from the leader", diverged));
}

// ---------------------------------------------------------------- 6. leaderless

/// 300 read-modify-write cycles; returns how many of the reads that follow a write miss it.
int stale_reads(int R, int W) {
    Cluster c({.n_nodes = 5, .N = 3, .R = R, .W = W, .seed = 7, .read_repair = false});
    Random rng(7);
    int stale = 0;
    for (int i = 0; i < 300; ++i) {
        const std::string key = "k" + std::to_string(rng.randrange(20));
        const Value value = {std::to_string(i)};
        c.put(key, value, {.context = context_of(c.get(key).versions)});
        stale += !holds(c.get(key).versions, value);
    }
    return stale;
}

void check_quorums_and_pbs(Checks& checks) {
    const int r2w2 = stale_reads(2, 2), r1w3 = stale_reads(1, 3), r1w1 = stale_reads(1, 1);
    checks.report("R + W > N: every read sees the latest acknowledged write (no failures)",
                  r2w2 == 0 && r1w3 == 0 && r1w1 > 0,
                  f("R2W2 {}, R1W3 {} stale of 300; R1W1 {} stale (R + W <= N)", r2w2, r1w3, r1w1));

    const double model = pbs_consistency(3, 1, 1, 0.5, 3000, 11), cluster = cluster_consistency(3, 1, 1, 0.5, 1500, 12);
    const double closed = pbs_no_propagation_closed_form(5, 2, 2);
    const double sampled = pbs_consistency(5, 2, 2, 0.0, 20000, 13, exp_latency(1.0), false);
    checks.report("PBS: Monte Carlo == the real cluster; no-propagation case == C(N-W,R)/C(N,R)",
                  std::fabs(model - cluster) < 0.04 && std::fabs(closed - sampled) < 0.01,
                  f("N3 R1 W1 t=0.5 ms: model {:.3f} vs cluster {:.3f}; N5 R2 W2: closed form {:.3f} vs {:.3f}", model,
                    cluster, closed, sampled));
}

void check_siblings(Checks& checks) {
    Cluster c({.seed = 3});
    const std::string key = "cart:bob";
    const VectorClock seen = c.put(key, {"base"}).version.vc;
    Node &first = *c.home(key)[0], &second = *c.home(key)[1];
    first.up = false;
    c.put(key, {"from-B-side"}, {.context = seen});
    first.up = true, second.up = false;
    c.put(key, {"from-A-side"}, {.context = seen});
    second.up = true;
    c.sim.run_for(300.0);
    const Versions siblings = c.get(key, {.R = 3}).versions;
    c.put(key, {"merged"}, {.context = context_of(siblings)});
    c.sim.run_for(300.0);
    const Versions after = c.get(key, {.R = 3}).versions;
    checks.report("concurrent writes become siblings; a write with their merged context resolves them",
                  siblings.size() == 2 && after.size() == 1 && holds(after, {"merged"}),
                  f("{} -> {}", union_of(siblings), union_of(after)));
}

void check_repair(Checks& checks) {
    {
        Cluster c({.seed = 4});
        const std::string key = "user:42";
        const std::vector<Node*> home = c.home(key);
        home[2]->up = false;
        const bool strict = c.put(key, {"v1"}, {.W = 3, .sloppy = false, .timeout_ms = 50}).ok;
        const bool sloppy = c.put(key, {"v1"}, {.W = 3, .sloppy = true}).ok;
        const auto stand_ins = [&] {  // nodes outside the home set that hold the key
            std::vector<Node*> out;
            for (Node& n : c.nodes)
                if (!c.is_home(n, key) && !n.read(key).empty()) out.push_back(&n);
            return out;
        };
        const auto hints = [&] {
            std::size_t sum = 0;
            for (const Node& n : c.nodes) sum += n.hints.size();
            return sum;
        };
        const std::vector<Node*> holders = stand_ins();
        const std::size_t hinted = hints();
        home[2]->up = true;
        c.sim.run_for(500.0);
        const bool all_home =
            std::all_of(home.begin(), home.end(), [&](const Node* n) { return holds(n->read(key), {"v1"}); });
        checks.report(
            "sloppy quorum + hinted handoff: write succeeds with a home node down, then converges",
            !strict && sloppy && hinted == 1 && all_home && hints() == 0 && stand_ins().empty(),
            f("strict W=3 failed, sloppy W=3 ok via {}; after recovery all 3 home nodes hold v1, hints cleared",
              holders));
    }
    {
        Cluster c({.seed = 5, .sloppy = false});
        const std::string key = "page:7";
        Node& behind = *c.home(key)[1];
        c.put(key, {"old"});
        c.sim.run_for(100.0);
        behind.up = false;
        c.put(key, {"new"}, {.context = context_of(c.get(key).versions)});
        behind.up = true;
        const Value stale = union_of(behind.read(key));
        c.get(key, {.R = 3});
        c.sim.run_for(100.0);
        const Value repaired = union_of(behind.read(key));
        checks.report("read repair: a read pushes the newest version to the stale replica",
                      stale == Value{"old"} && repaired == Value{"new"},
                      f("{} had {}, now {}", behind.name, stale, repaired));
    }
    Cluster c({.n_nodes = 6, .seed = 6, .sloppy = false, .read_repair = false});
    Random rng(6);
    const int n_keys = 150;
    const auto name = [](int i) { return "k" + std::to_string(i); };
    for (int i = 0; i < 400; ++i) {
        for (Node& n : c.nodes) n.up = rng.random() > 0.15;
        c.put(name(i % n_keys), {std::to_string(i)}, {.W = 1, .timeout_ms = 20});
    }
    for (Node& n : c.nodes) n.up = true;
    c.sim.run_for(200.0);
    const auto disagreements = [&] {
        int bad = 0;
        for (int i = 0; i < n_keys; ++i) {
            std::vector<Versions> copies;
            for (const Node* n : c.home(name(i))) copies.push_back(n->read(name(i)));
            bad += !all_equal(copies);
        }
        return bad;
    };
    const int before = disagreements();
    std::size_t repaired = 0, hashes = 0;
    for (std::size_t a = 0; a < c.nodes.size(); ++a)
        for (std::size_t b = a + 1; b < c.nodes.size(); ++b) {
            const Diff d = c.anti_entropy(c.nodes[a], c.nodes[b]);
            repaired += d.keys.size();
            hashes += d.hashes;
        }
    checks.report("Merkle anti-entropy over every replica pair makes all home replicas agree",
                  before > 0 && disagreements() == 0,
                  f("{} of {} keys disagreed; {} key repairs, {:,} hashes compared", before, n_keys, repaired, hashes));
}

void check_leaderless(Checks& checks) {
    checks.section("6. Leaderless (Dynamo-style) replication");
    check_quorums_and_pbs(checks);
    check_siblings(checks);
    check_repair(checks);
    const double strict = write_availability(8, 3, 2, 0.2, 4000, 8, false);
    const double sloppy = write_availability(8, 3, 2, 0.2, 4000, 8, true);
    const double closed = strict_availability_closed_form(3, 2, 0.2);
    checks.report("write availability: strict quorum == binomial formula; sloppy is higher",
                  std::fabs(strict - closed) < 0.02 && sloppy > strict,
                  f("p_down 0.2, N3 W2: strict {:.3f} (formula {:.3f}), sloppy {:.3f}", strict, closed, sloppy));
}

// ---------------------------------------------------------------- 7. last-writer-wins

void check_lww(Checks& checks) {
    checks.section("7. Last-writer-wins and clock skew");
    const double no_skew = lww_lost_writes(0.0, 10.0, 20000, 2), skewed = lww_lost_writes(20.0, 10.0, 20000, 2);
    checks.report("negative control: LWW silently drops causally later writes once skew ~ gap",
                  no_skew == 0 && skewed > 0.05,
                  f("10 ms between writes: skew 0 -> {:.1%} lost, skew 20 ms -> {:.1%} lost", no_skew, skewed));

    const MVRegister both = MVRegister().assign("A", "x").merge(MVRegister().assign("B", "y"));
    const MVRegister later = both.assign("A", "z");
    const LWWRegister lww = LWWRegister().assign("x", 105, "A").merge(LWWRegister().assign("y", 100, "B"));
    checks.report(
        "version vectors keep concurrent writes (siblings) and order causal ones",
        both.values() == Strings{"x", "y"} && later.values() == Strings{"z"} && lww.value == "x",
        f("MV-register: {} then {}; LWW keeps only '{}' and drops 'y'", both.values(), later.values(), lww.value));
}

// ---------------------------------------------------------------- 8. failure detection

/// P(X > x) for X ~ N(mu, sigma), by integrating the density with Simpson's rule (brute force).
double integrated_tail(double x, double mu, double sigma) {
    const int steps = 4000;
    const double hi = mu + 40 * sigma, h = (hi - x) / steps;
    const auto density = [&](double u) {
        const double z = (u - mu) / sigma;
        return std::exp(-0.5 * z * z) / (sigma * std::sqrt(2 * std::numbers::pi));
    };
    double sum = density(x) + density(hi);
    for (int i = 1; i < steps; ++i) sum += (i % 2 ? 4 : 2) * density(x + i * h);
    return sum * h / 3;
}

void check_phi(Checks& checks, Random& rng) {
    PhiAccrual det(200);
    double t = 0;
    for (int i = 0; i < 300; ++i) det.heartbeat(t += rng.gauss(1000, 40));
    const auto [mu, sigma] = det.fit();
    double worst = 0;
    for (const double silence : {900.0, 1000.0, 1080.0, 1150.0, 1200.0}) {
        const double exact = -std::log10(integrated_tail(silence, mu, sigma));
        worst = std::max(worst, std::fabs(det.phi(t + silence) - exact));
    }
    const double at_timeout = det.phi(t + det.timeout(8));
    checks.report("phi == -log10 of the numerically integrated normal tail; timeout inverts it",
                  worst < 1e-6 && std::fabs(at_timeout - 8) < 1e-6,
                  f("max |diff| {:.1e} over 5 points; phi(timeout(8)) = {:.6f}", worst, at_timeout));

    Heartbeats normal;
    normal.arrivals.push_back(0);
    for (int i = 0; i < 100000; ++i) normal.arrivals.push_back(normal.arrivals.back() + rng.gauss(1000, 50));
    normal.sends = normal.arrivals;
    Strings rows;
    bool calibrated = true;
    int gaps = 0;
    for (const int threshold : {1, 2, 3}) {
        const DetectorScore s = detector_run(normal, PhiAccrual(), threshold);
        const double p = std::pow(10, -threshold);
        gaps = s.gaps;
        calibrated &= std::fabs(s.fraction - p) <= 4 * std::sqrt(p / gaps) + 0.05 * p;
        rows.push_back(f("phi {}: {:.4%} vs {:.1%}", threshold, s.fraction, p));
    }
    checks.report("normal arrivals: a phi threshold of k is wrong 10^-k of the time, as promised", calibrated,
                  f("{}, {:,} gaps each", join(rows, ", "), gaps));

    const Heartbeats quiet = heartbeat_link(30000, 7, QUIET), busy = heartbeat_link(30000, 7, BUSY);
    const DetectorScore on_quiet = detector_run(quiet, PhiAccrual(), 8), on_busy = detector_run(busy, PhiAccrual(), 8);
    const DetectorScore fixed = detector_run(busy, FixedTimeout(1100));
    checks.report("negative control: a fixed timeout tuned on a quiet link floods false positives under GC pauses",
                  fixed.per_hour > 10 * on_busy.per_hour && on_quiet.mistakes == 0,
                  f("busy link, fixed 1,100 ms: {:.0f} mistakes/h; phi 8 (same setting everywhere): ", fixed.per_hour) +
                      f("quiet {:.0f}/h at {:,.0f} ms, busy {:.1f}/h at {:,.0f} ms", on_quiet.per_hour,
                        on_quiet.detect_ms, on_busy.per_hour, on_busy.detect_ms));

    const double busy_share = 0.2, phi_mistakes = busy_share * on_busy.per_hour;
    const double phi_detect = (1 - busy_share) * on_quiet.detect_ms + busy_share * on_busy.detect_ms;
    const auto fixed_mistakes = [&](int timeout) {
        return busy_share * detector_run(busy, FixedTimeout(timeout)).per_hour;
    };
    int timeout = 1100;  // the shortest one that makes no more mistakes than phi
    while (timeout < 4000 && fixed_mistakes(timeout) > phi_mistakes) timeout += 100;
    checks.report(
        "fleet of 80% quiet + 20% busy links: at equal mistakes phi detects crashes sooner", phi_detect < timeout - 200,
        f("<= {:.1f} mistakes/h per link: phi 8 detects in {:,.0f} ms on average, ", phi_mistakes, phi_detect) +
            f("the best single fixed timeout needs {:,} ms", timeout));
    checks.report("phi's normal model underestimates GC tails: busy-link mistakes >> 10^-8", on_busy.fraction > 1e-4,
                  f("{:.2%} of heartbeat gaps at phi 8; Akka-style margins exist for this", on_busy.fraction));
}

void check_preference_rules(Checks& checks, Random& rng) {
    std::vector<Update> all;
    for (const Status status : {Status::Alive, Status::Suspect, Status::Dead})
        for (int incarnation = 0; incarnation < 4; ++incarnation) all.push_back({status, incarnation});
    // The rules claim to be a total order: by incarnation, then Suspect above Alive, Confirm on top.
    const auto rank = [](const Update& u) {
        return u.status == Status::Dead ? std::pair(1000, 0)
                                        : std::pair(u.incarnation, u.status == Status::Suspect ? 1 : 0);
    };
    int rule_pairs = 0;
    bool same = true;
    for (const Update& fresh : all)
        for (const Update& known : all) {
            if (known.status == Status::Dead) continue;  // final: nothing is compared with it
            ++rule_pairs;
            same &= overrides(fresh, known) == (rank(fresh) > rank(known));
        }

    // Members that get the same updates in different orders must end with the same opinion. (The
    // incarnation of a dead member does not matter.)
    const auto settled = [](Update u) { return u.status == Status::Dead ? Update{Status::Dead, 0} : u; };
    int diverged = 0, last_wins_diverged = 0;
    for (int trial = 0; trial < 300; ++trial) {
        std::vector<Update> updates;
        for (i64 n = rng.randint(2, 6); n > 0; --n) updates.push_back(rng.choice(all));
        std::vector<Update> by_rules, by_arrival;
        for (int order = 0; order < 6; ++order) {
            rng.shuffle(updates);
            Update state;
            for (const Update& u : updates)
                if (overrides(u, state)) state = u;
            by_rules.push_back(settled(state));
            by_arrival.push_back(settled(updates.back()));
        }
        diverged += !all_equal(by_rules);
        last_wins_diverged += !all_equal(by_arrival);
    }
    checks.report(
        "SWIM preference rules == a total order on (incarnation, Suspect > Alive), Confirm on top; delivery order "
        "never matters",
        same && diverged == 0,
        f("all {} rule pairs match; {}/300 random update sets diverge over 6 delivery orders", rule_pairs, diverged));
    checks.report("negative control: without incarnation rules (last arrival wins) members disagree",
                  last_wins_diverged > 200, f("{}/300 update sets end in different states", last_wins_diverged));
}

void check_swim(Checks& checks) {
    const int n = 16;
    std::vector<double> first;
    for (int seed = 0; seed < 300; ++seed) first.push_back(*detection_run(n, seed, WaitFor::First).first);
    const double measured = average(first), expected = first_detection_formula(n);
    const double standard_error = std_dev(first) / std::sqrt(static_cast<double>(first.size()));
    checks.report(
        "first detection of a crash ~ 1 / (1 - (1 - 1/(n-1))^(n-1)) periods, any n",
        std::fabs(measured - expected) < 4 * standard_error,
        f("n = {}: {:.2f} measured vs {:.2f} (e/(e-1) = 1.58 as n grows), 300 crashes", n, measured, expected));

    const int round_robin = probe_gaps(32, 300, 1, true), random = probe_gaps(32, 300, 1, false), bound = 2 * 31 - 1;
    checks.report(
        "round-robin probing: <= 2m - 1 periods between probes of a target; random has no bound (negative control)",
        round_robin <= bound && random > bound,
        f("32 members, m = 31 targets each: round-robin max gap {}, random max gap {}", round_robin, random));

    const FalsePositives fp = false_positive_run(32, 3, 300, {.loss = 0.1});
    const double want = false_probe_formula(0.1, 3);
    const double tolerance = 4 * std::sqrt(want * (1 - want) / static_cast<double>(fp.probes));
    checks.report("P(probe of a live member fails) == (1 - q^2)(1 - q^4)^k at 10% loss, k = 3",
                  std::fabs(fp.fail_rate - want) <= tolerance,
                  f("{}/{:,} = {:.2%} vs {:.2%} (k = 1: {:.1%}, k = 0: {:.0%})", fp.failed, fp.probes, fp.fail_rate,
                    want, false_probe_formula(0.1, 1), false_probe_formula(0.1, 0)));

    const FalsePositives basic = false_positive_run(32, 3, 150, {.loss = 0.1, .suspicion = false});
    const FalsePositives full = false_positive_run(32, 3, 150, {.loss = 0.1});
    checks.report(
        "negative control: basic SWIM (no suspicion) removes live members under loss; suspicion + incarnations removes "
        "none",
        basic.removed >= 5 && full.removed == 0,
        f("32 live members, 10% loss, 150 periods: basic leaves {}, with suspicion {}", basic.live, full.live));

    std::vector<double> spread;
    Strings rows;
    bool removed_everywhere = true;
    for (const int size : {16, 32, 64, 128}) {
        double sum = 0;
        for (int seed = 0; seed < 6; ++seed) {
            const Detection d = detection_run(size, seed);
            removed_everywhere &= d.removed.has_value();
            sum += *d.spread;
        }
        spread.push_back(sum / 6);
        rows.push_back(f("n={}: {:.2f}", size, spread.back()));
    }
    bool steady = spread.back() < 2.5 * spread.front();
    for (std::size_t i = 0; i + 1 < spread.size(); ++i) {
        const double per_doubling = spread[i + 1] - spread[i];  // ln(2n) - ln(n) = ln 2 = 0.69
        steady &= 0.3 < per_doubling && per_doubling < 1.2;
    }
    checks.report("infection-style dissemination: time to reach every member grows like ln n",
                  steady && removed_everywhere,
                  join(rows, ", ") + " periods (ln n: 2.77 ... 4.85); every crash removed everywhere");

    const double small = false_positive_run(16, 1, 20, {}).msgs_per_member_period;
    const double large = false_positive_run(128, 1, 20, {}).msgs_per_member_period;
    checks.report(
        "message load per member is constant (~2 per period), not n - 1 like all-to-all heartbeats",
        std::fabs(small - 2) < 0.05 && std::fabs(large - 2) < 0.05,
        f("n=16: {:.2f}, n=128: {:.2f} messages per member per period (all-to-all: 15 and 127)", small, large));
}

void check_failure_detection(Checks& checks) {
    checks.section("8. Failure detection: phi accrual and SWIM");
    Random rng(5);
    check_phi(checks, rng);
    check_preference_rules(checks, rng);
    check_swim(checks);
}

}  // namespace

int main() {
    Checks checks("Replication");
    check_clocks(checks);
    check_crdts(checks);
    check_rga_and_ot(checks);
    check_merkle(checks);
    check_single_leader(checks);
    check_leaderless(checks);
    check_lww(checks);
    check_failure_detection(checks);
    return checks.finish();
}
