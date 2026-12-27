/// Partitioning check: every placement function, rebalancer, index, ID generator and migration
/// strategy in this folder against a brute-force reference, a closed-form formula or an invariant,
/// over seeded random trials. Negative controls prove the tests have teeth: mod-N, a hash salted per
/// process, naive timestamp IDs, Snowflake without clock-regression handling, copy-then-switch and
/// blind backfill must all FAIL the property their correct counterpart passes.
///
///   1. Placement: keys moved on resize (mod-N ~ N/(N+1), others ~ 1/(N+1) and only to the new node),
///      ring lookup == linear scan, ring balance ~ sqrt((N-1)/(Nv+1)), jump hash's defining property +
///      chi-square, weighted rendezvous, Maglev slot balance + disruption, stable vs salted hash
///      across processes
///   2. Rebalancing: minimal moves == brute force over every balanced target, range splits
///      (invariants, scans == brute force), monotonic-key hot spot, MOVED routing
///   3. Hot keys: Zipf sampler, the "one key exceeds a shard" bound, salting, Space-Saving bounds
///   4. Secondary indexes: local == global == brute force under updates, async index staleness,
///      scatter-gather slow probability == 1 - (1 - q)^n
///   5. IDs: 1M Snowflake IDs with overflow and clock regressions, worker ids, k-sortedness,
///      UUIDv7/ULID ordering and bit layout, Instagram IDs, ticket servers, birthday bound, B+-tree
///      fill factor ln 2 for random keys
///   6. Resharding: which live-migration strategies lose or corrupt writes
///
///     ./run partitioning/partition_check
#include <bit>
#include <numbers>
#include <unordered_set>

#include "common/args.hpp"
#include "common/check.hpp"
#include "common/process.hpp"
#include "common/text.hpp"
#include "partitioning/hashing.hpp"
#include "partitioning/hotkeys.hpp"
#include "partitioning/ids.hpp"
#include "partitioning/rebalance.hpp"
#include "partitioning/resharding.hpp"
#include "partitioning/secondary_index.hpp"

using namespace partitioning;

namespace {

/// {value(0), value(1), ..., value(n-1)}, computed in this order.
template <class F>
auto generate(int n, F value) {
    std::vector<decltype(value(0))> out;
    for (int i = 0; i < n; ++i) out.push_back(value(i));
    return out;
}
/// value(x) for every x.
template <class T, class F>
auto collect(const std::vector<T>& items, F value) {
    std::vector<decltype(value(items[0]))> out;
    for (const T& x : items) out.push_back(value(x));
    return out;
}
template <class T>
std::size_t distinct(const std::vector<T>& v) {
    return std::set<T>(v.begin(), v.end()).size();
}
template <class T>
bool strictly_increasing(const std::vector<T>& v) {
    return std::ranges::adjacent_find(v, std::greater_equal<>()) == v.end();
}
Names without(Names names, const std::string& gone) {
    std::erase(names, gone);
    return names;
}
/// How far observed counts are from the expected ones: the sum of (observed - expected)^2 / expected.
/// By chance alone it is close to the number of groups minus 1 (the "degrees of freedom", df). A fair
/// hash exceeds 21.67 with 9 df, or 11.34 with 3 df, only 1% of the time.
double chi_square(const std::vector<int>& observed, const std::vector<double>& expected) {
    double sum = 0;
    for (std::size_t i = 0; i < observed.size(); ++i)
        sum += (observed[i] - expected[i]) * (observed[i] - expected[i]) / expected[i];
    return sum;
}

// ---------------------------------------------------------------- 1. placement functions

const int N = 10;
const Names NODES = numbered("node", N);

void check_resize(Checks& checks) {
    const Names keys = numbered("user:", 12000);
    const double m = fraction_moved("modn", N, keys), theory = N / (N + 1.0), ideal = 1.0 / (N + 1);
    checks.report("mod-N moves ~N/(N+1) of keys on 10 -> 11 nodes (negative control)", std::abs(m - theory) < 0.02,
                  f("moved {:.3f}, theory {:.3f}", m, theory));

    for (const std::string kind : {"ring", "rendezvous", "jump"}) {
        const auto before = make_scheme(kind, NODES), after = make_scheme(kind, numbered("node", N + 1));
        int moved = 0;
        bool only_new = true;
        for (const std::string& k : keys)
            if (before->lookup(k) != after->lookup(k)) ++moved, only_new &= after->lookup(k) == "node10";
        const double share = moved / static_cast<double>(keys.size());
        checks.report(kind + ": moves ~1/(N+1), and only to the new node", only_new && std::abs(share - ideal) < 0.025,
                      f("moved {:.3f}, ideal {:.3f}", share, ideal));
    }

    const Rendezvous full(NODES), less(without(NODES, "node3"));
    int owned = 0, moved = 0;
    bool only_owned = true, second_choice = true;
    for (const std::string& k : keys) {
        const bool was_owner = full.lookup(k) == "node3";
        owned += was_owner;
        if (full.lookup(k) == less.lookup(k)) continue;
        ++moved;
        only_owned &= was_owner;
        second_choice &= less.lookup(k) == full.top(k, 2)[1];  // the next in line takes over
    }
    checks.report("rendezvous: removing a node moves exactly the keys it owned",
                  only_owned && second_choice && moved == owned, f("{} keys", moved));
}

void check_ring(Checks& checks) {
    const HashRing ring(NODES, 50);
    // No sorting and no wrap-around case: the owner is the token at the smallest clockwise distance.
    // Unsigned arithmetic makes a token exactly on the key the farthest one, a full turn away.
    const auto linear_scan = [&](u64 key) {
        const auto distance = [&](const HashRing::Token& t) { return t.at - key - 1; };
        return std::ranges::min_element(ring.tokens, {}, distance)->owner;
    };
    Random rng(1);
    std::vector<u64> probes = {0, ~u64{0}};  // the two sides of the wrap-around, which random probes rarely hit
    for (int i = 0; i < 398; ++i) probes.push_back(rng.getrandbits(64));
    for (int i = 0; i < 20; ++i) probes.push_back(ring.tokens[i].at);
    const bool same = std::ranges::all_of(probes, [&](u64 key) { return ring.lookup_hash(key) == linear_scan(key); });
    checks.report("ring: bisect lookup == brute-force linear scan (incl. wrap-around, exact tokens)", same,
                  f("{} probes", probes.size()));

    std::vector<double> spread;
    Names shown;
    bool close = true;
    for (const int v : {4, 16, 64, 256}) {
        const int rings = 40;
        double squares = 0;
        for (int s = 0; s < rings; ++s)
            for (const double x : HashRing(numbered(f("s{}n", s), N), v).ownership().values())
                squares += (x - 1.0 / N) * (x - 1.0 / N);
        const double measured = std::sqrt(squares / (rings * N)) * N, expected = ring_share_cv_theory(N, v);
        close &= std::abs(measured / expected - 1) < 0.12;
        spread.push_back(measured);
        shown.push_back(f("v={}: {:.3f} vs {:.3f}", v, measured, expected));
    }
    const double slope = (std::log(spread.back()) - std::log(spread.front())) / (std::log(256) - std::log(4));
    checks.report("ring: node share std/mean == sqrt((N-1)/(Nv+1)), slope ~ -1/2 in v",
                  close && std::abs(slope + 0.5) < 0.06, join(shown, ", ") + f(", slope {:.2f}", slope));
}

void check_jump(Checks& checks) {
    int violations = 0, pairs = 0;
    for (int i = 0; i < 3000; ++i) {
        const u64 key = h64(f("k{}", i));
        for (int n = 1; n < 64; ++n, ++pairs) {
            const int grown = jump_hash(key, n + 1);
            violations += grown != jump_hash(key, n) && grown != n;
        }
    }
    std::vector<int> bucket(10);
    for (int i = 0; i < 20000; ++i) ++bucket[jump_hash(h64(f("j{}", i)), 10)];
    const double chi2 = chi_square(bucket, std::vector<double>(10, 2000));
    checks.report("jump: jump(k, n+1) in {jump(k, n), n} for n < 64; uniform (chi-square, 9 df)",
                  violations == 0 && chi2 < 21.67,
                  f("{} violations in {:,}; chi2 = {:.1f} < 21.67", violations, pairs, chi2));
}

void check_weights(Checks& checks) {
    const Names nodes = {"a", "b", "c", "d"};
    const Rendezvous weighted(nodes, {1, 2, 3, 4});
    Dict<std::string, int> got;
    for (int i = 0; i < 20000; ++i) ++got[weighted.lookup(f("w{}", i))];
    const std::vector<int> counts = collect(nodes, [&](const std::string& node) { return got[node]; });
    const double chi2 = chi_square(counts, {2000, 4000, 6000, 8000});
    checks.report("weighted rendezvous: share proportional to weight (chi-square, 3 df)", chi2 < 11.34,
                  f("shares {}, chi2 = {:.1f}", collect(counts, [](int c) { return round_to(c / 20000.0, 3); }), chi2));
}

void check_maglev(Checks& checks) {
    const Maglev full(NODES), less(without(NODES, "node5"));
    const auto slots = generate(N, [&](int i) { return std::ranges::count(full.table, i); });
    const auto [fewest, most] = std::ranges::minmax(slots);
    int extra = 0;  // slots that changed owner although their owner stayed
    for (int s = 0; s < full.m; ++s) {
        const std::string& owner = full.nodes[full.table[s]];
        extra += owner != "node5" && owner != less.nodes[less.table[s]];
    }
    const double disruption = extra / static_cast<double>(full.m);
    checks.report("Maglev: every backend gets floor/ceil(M/N) slots; removal disrupts < 1% extra",
                  most - fewest <= 1 && disruption < 0.01,
                  f("slots {}-{} of M = {:,}; extra disruption {:.2%}", fewest, most, full.m, disruption));
}

/// What many languages do to their built-in string hash: mix in a salt that each process draws when
/// it starts, so that nobody can prepare keys that all collide. Good for a hash table in memory,
/// useless for placement.
u64 salted_hash(std::string_view key, i64 process_salt) { return h64(f("{}:{}", process_salt, key)); }

/// What a process started with --place prints: the node of a key under the salted hash and under h64.
void place(const std::string& key, i64 process_salt) {
    print("{} {}", salted_hash(key, process_salt) % 10, h64(key) % 10);
}

void check_stable_hash(Checks& checks) {
    std::vector<int> salted, stable;
    for (const char* salt : {"1", "2", "3"}) {  // three more processes of this program
        const Names nodes = split(run_program({self_path(), "--place", "user:42", "--salt", salt}).output);
        salted.push_back(std::stoi(nodes.at(0)));
        stable.push_back(std::stoi(nodes.at(1)));
    }
    checks.report("negative control: a hash salted per process places a key differently in each; h64 doesn't",
                  distinct(salted) > 1 && distinct(stable) == 1,
                  f("'user:42' -> node {} with a salted hash, node {} with h64, in 3 processes", salted, stable));
}

// ---------------------------------------------------------------- 2. rebalancing

/// The fewest moves any balanced assignment needs: try every choice of the P mod N nodes that hold
/// one partition more, and count how many partitions the nodes are short of their targets.
i64 min_moves_brute_force(const Assignment& a, const Names& nodes) {
    const std::vector<i64> held = partition_counts(a, nodes);
    const int n = static_cast<int>(nodes.size()), p = static_cast<int>(a.size());
    i64 best = p;
    for (unsigned chosen = 0; chosen < 1u << n; ++chosen) {
        if (std::popcount(chosen) != p % n) continue;
        i64 missing = 0;
        for (int i = 0; i < n; ++i) missing += std::max<i64>(0, p / n + ((chosen >> i) & 1) - held[i]);
        best = std::min(best, missing);
    }
    return best;
}

void check_fixed_partitions(Checks& checks) {
    Random rng(7);
    bool ok = true;
    int total_moves = 0, changes = 0;
    for (int trial = 0; trial < 40; ++trial) {
        const int p = rng.choice(std::vector<int>{64, 100, 256, 500});
        int next_id = static_cast<int>(rng.randint(2, 6));
        Names nodes = numbered("n", next_id);
        Assignment a = initial_assignment(p, nodes);
        for (int change = 0; change < 6; ++change, ++changes) {
            if (nodes.size() > 2 && rng.random() < 0.4) {
                Names left;  // each node leaves with probability 1/N: sometimes several at once, sometimes none
                for (const std::string& node : nodes)
                    if (node != rng.choice(nodes)) left.push_back(node);
                nodes = left;
            } else {
                nodes.push_back(f("n{}", next_id++));
            }
            if (nodes.size() > 9) nodes.erase(nodes.begin());
            const auto [b, moves] = rebalance(a, nodes);
            const std::vector<i64> counts = partition_counts(b, nodes);
            const auto [fewest, most] = std::ranges::minmax(counts);
            int moved = 0;
            for (int part = 0; part < p; ++part) moved += a[part] != b[part];
            ok &= moves == min_moves_brute_force(a, nodes) && moves == moved;
            ok &= most - fewest <= 1 && total(counts) == p;  // balanced, and every partition has a node
            total_moves += moves;
            a = b;
        }
    }
    checks.report("fixed partitions: balanced and moves == brute-force minimum", ok,
                  f("{} membership changes, {} partition moves, {}", changes, total_moves,
                    ok ? "all minimal" : "NOT all minimal"));
}

void check_ranges(Checks& checks) {
    Random rng(8);
    const auto random_key = [&] { return f("{:09d}", rng.randrange(1'000'000'000)); };
    RangePartitioner ranges(200);
    std::set<std::string> reference;
    for (int i = 0; i < 20000; ++i) {
        const std::string k = random_key();
        reference.insert(k);
        ranges.insert(k);
    }
    bool invariants = std::ranges::is_sorted(ranges.lows);
    Names stored;
    for (int i = 0; i < std::ssize(ranges.data); ++i) {
        const std::size_t size = ranges.data[i].size();
        invariants &= size <= ranges.max_keys && size >= ranges.max_keys / 2;  // median splits: at least half full
        for (const std::string& k : ranges.data[i]) invariants &= ranges.range_index(k) == i, stored.push_back(k);
    }
    invariants &= stored == Names(reference.begin(), reference.end());
    bool scans_ok = true;
    std::vector<int> touched;
    for (int i = 0; i < 200; ++i) {
        std::string lo = random_key(), hi = random_key();
        if (hi < lo) std::swap(lo, hi);
        const RangePartitioner::Scan scan = ranges.scan(lo, hi);
        scans_ok &= scan.keys == Names(reference.lower_bound(lo), reference.lower_bound(hi));
        touched.push_back(scan.partitions);
    }
    const auto [fewest, most] = std::ranges::minmax(touched);
    checks.report("range partitioner: ranges <= max, sorted, disjoint; scans == brute force", invariants && scans_ok,
                  f("{} ranges after {} splits, 200 scans touched {}-{} ranges", ranges.data.size(), ranges.splits,
                    fewest, most));

    const Names events = generate(20000, [](int t) { return f("event:{:012d}", t); });
    const double by_range = hot_spot_share(events, 16, By::range, 1000);
    const double by_hash = hot_spot_share(events, 16, By::hash, 1000);
    checks.report("monotonic keys: range partitioning puts ALL new writes on one range, hash ~1/P",
                  by_range == 1.0 && by_hash < 0.12, f("range {:.0%}, hash {:.1%}", by_range, by_hash));
}

void check_routing(Checks& checks) {
    const int p = 128, n_keys = 3000;
    const Assignment before = initial_assignment(p, numbered("n", 3));
    Cluster cluster(before);
    Client client(cluster, p);
    for (int i = 0; i < n_keys; ++i) client.call(Op::put, f("k{}", i), std::to_string(i));
    const auto [after, moves] = rebalance(before, numbered("n", 5));
    cluster.apply(after);  // nobody tells the client
    int wrong = 0;
    for (int i = 0; i < n_keys; ++i) wrong += client.call(Op::get, f("k{}", i)) != std::to_string(i);
    checks.report("routing: stale client map -> 0 wrong answers, one MOVED per moved partition",
                  wrong == 0 && client.redirects == moves,
                  f("{} partitions moved, {} redirects, {} wrong", moves, client.redirects, wrong));
}

// ---------------------------------------------------------------- 3. hot keys

void check_salting(Checks& checks) {
    const int n_keys = 100000, n_requests = 60000, shards = 16;
    const double p1 = Zipf(n_keys, 1.0).probs[0];
    Names requests = zipf_requests(n_keys, 1.0, n_requests, 11);
    const double top = static_cast<double>(std::ranges::count(requests, std::string("key0"))) / n_requests;
    checks.report("Zipf sampler: top key frequency == 1/H(n, alpha)", std::abs(top / p1 - 1) < 0.05,
                  f("measured {:.4f}, theory {:.4f}", top, p1));

    const double bound = shards * p1, measured = imbalance(shard_loads(requests, shards));
    checks.report("one hot key alone exceeds a shard's fair share: max/mean >= S * p(top key)",
                  bound > 1 && measured >= bound * 0.97,
                  f("S * p1 = {:.2f}, measured max/mean = {:.2f}", bound, measured));

    requests = zipf_requests(n_keys, 1.1, n_requests, 12);
    const Names hot = numbered("key", 8);
    const double before = imbalance(shard_loads(requests, shards));
    const double after = imbalance(shard_loads(salted_requests(requests, hot, shards, 13), shards));
    checks.report("salting the top-8 keys over 16 sub-keys flattens shard load", after < 1.35 && 1.35 < before,
                  f("max/mean {:.2f} -> {:.2f}; read cost {:.2f} shard requests per read", before, after,
                    read_cost(requests, hot, shards)));
}

void check_space_saving(Checks& checks) {
    const int k = 50;
    const Names stream = zipf_requests(5000, 1.0, 20000, 14);
    SpaceSaving sketch(k);
    for (const std::string& key : stream) sketch.add(key);
    const Dict<std::string, i64> exact = tally(stream);
    const double max_error = static_cast<double>(stream.size()) / k;
    int heavy = 0;
    bool ok = sketch.counters.size() <= k;
    for (const auto& [key, count] : exact)
        if (count > max_error) ++heavy, ok &= sketch.counters.contains(key);
    for (const auto& [key, c] : sketch.counters) {
        const i64 count = exact.get(key);
        ok &= count <= c.count && c.count <= count + max_error && c.count - c.error <= count;
    }
    checks.report("Space-Saving: every key with count > n/k is kept; true <= estimate <= true + n/k", ok,
                  f("k = {}, n/k = {:.0f}, {} heavy keys all found", k, max_error, heavy));
}

// ---------------------------------------------------------------- 4. secondary indexes

void check_indexes(Checks& checks) {
    Random rng(21);
    std::vector<Record> rows = make_rows(3000, 21);
    LocalIndexTable local(8);
    GlobalIndexTable sync(8), lagged(8, 40);
    for (int id = 0; id < 3000; ++id) local.put(id, rows[id]), sync.put(id, rows[id]), lagged.put(id, rows[id]);
    std::map<std::string, Names> values_of(FIELDS.begin(), FIELDS.end());
    Names terms;
    for (const auto& [field, values] : FIELDS)
        for (const std::string& v : values) terms.push_back(field + "=" + v);

    const int updates = 600;
    bool exact = true;
    int stale = 0, local_writes = 0, global_writes = 0;
    for (int i = 0; i < updates; ++i) {
        const int id = static_cast<int>(rng.randrange(3000));
        const std::string field = rng.choice(Names{"city", "color", "make"});
        rows[id][field] = rng.choice(values_of[field]);
        local_writes += local.put(id, rows[id]);
        global_writes += sync.put(id, rows[id]);
        lagged.put(id, rows[id]);
        const std::string term = rng.choice(terms);
        const std::set<int> truth = brute_force(rows, term);
        exact &= local.query(term).ids == truth && sync.query(term).ids == truth;
        stale += lagged.query(term).ids != truth;
    }
    lagged.flush();
    bool healed = true;
    for (const std::string& term : terms) healed &= lagged.query(term).ids == brute_force(rows, term);
    checks.report("local (scatter-gather) == global index == brute force under 600 updates", exact,
                  f("query fan-out {} vs 1; partitions per write {:.2f} vs {:.2f}", local.p,
                    local_writes / static_cast<double>(updates), global_writes / static_cast<double>(updates)));
    checks.report("async global index: stale reads before the queue drains, exact after", stale > 0 && healed,
                  f("{}/{} queries missed a recent write with 40 pending index updates", stale, updates));
}

void check_scatter_gather(Checks& checks) {
    bool ok = true;
    Names shown;
    for (const int n : {1, 10, 100}) {
        const double simulated = slow_share(scatter_gather(n, 6000, n)), theory = 1 - std::pow(0.99, n);
        ok &= std::abs(simulated - theory) < 0.02;
        shown.push_back(f("n={}: {:.3f} vs {:.3f}", n, simulated, theory));
    }
    checks.report("scatter-gather: P(query slow) == 1 - (1 - q)^n  (q = 1%)", ok, join(shown, ", "));
}

// ---------------------------------------------------------------- 5. IDs

const i64 START_MS = 1'700'000'000'000;  // where the simulated clocks start

void check_snowflake(Checks& checks) {
    {
        SimClock clock(START_MS, 6000, {{200000, -4}, {700000, -9}});
        Snowflake generator(513, clock);
        i64 previous = -1, current_ms = -1;
        int duplicates = 0;
        bool increasing = true;
        std::unordered_set<i64> seen;  // IDs can only repeat within one ms: count per ms
        for (int i = 0; i < 1'000'000; ++i) {
            const i64 id = generator.next_id(), ms = decode_snowflake(id).ms;
            increasing &= id > previous;
            previous = id;
            if (ms != current_ms) current_ms = ms, seen.clear();
            duplicates += !seen.insert(id).second;
        }
        checks.report("Snowflake: 1M IDs strictly increasing (so unique) through overflow + 2 clock steps",
                      increasing && duplicates == 0 && decode_snowflake(previous).worker == 513 && generator.waits > 0,
                      f("6,000 calls/ms > 4,096 capacity: {} waits, {:,} duplicate IDs, clock stepped back 4 and 9 ms",
                        generator.waits, duplicates));
    }
    {
        SimClock clock(START_MS, 100, {{500, -50}});
        Snowflake generator(1, clock, {.max_backward_ms = 10});
        bool refused = false;
        try {
            for (int i = 0; i < 1000; ++i) generator.next_id();
        } catch (const ClockMovedBackwards&) {
            refused = true;
        }
        checks.report("Snowflake: a large backwards step (50 ms > 10 ms tolerance) refuses to issue IDs", refused);
    }
    {
        SimClock clock(START_MS, 30, {{3000, -5}}), plain(0, 4);
        Snowflake naive(1, clock, {.handle_backwards = false});
        const std::vector<i64> ids = generate(6000, [&](int) { return naive.next_id(); });
        const std::vector<i64> stamps = generate(4000, [&](int) { return naive_timestamp_id(plain); });
        const std::size_t repeated = ids.size() - distinct(ids), collisions = stamps.size() - distinct(stamps);
        checks.report("negative control: no clock-regression handling / plain timestamps -> duplicates",
                      repeated > 0 && collisions > 0,
                      f("{} duplicate Snowflakes after a 5 ms step back; {} timestamp collisions at 4 IDs/ms", repeated,
                        collisions));
    }
    SimClock clock(START_MS, 50);
    std::vector<Snowflake> workers;
    for (int w = 0; w < 8; ++w) workers.emplace_back(w, clock);
    Random rng(31);
    auto made = generate(40000, [&](int) {  // pairs: an ID and the ms it was made in
        Snowflake& worker = workers[rng.randrange(8)];
        const i64 id = worker.next_id();
        return std::pair(id, worker.last_ms);
    });
    std::ranges::sort(made);
    const std::vector<i64> ids = collect(made, [](const auto& x) { return x.first; });
    const std::vector<i64> ms = collect(made, [](const auto& x) { return x.second; });
    checks.report("Snowflake, 8 workers sharing time: unique, and sorting by ID sorts by ms (k-sorted)",
                  strictly_increasing(ids) && std::ranges::is_sorted(ms) &&
                      ms == collect(ids, [](i64 id) { return decode_snowflake(id).ms; }),
                  f("{:,} IDs; within one ms the order between workers is arbitrary", ids.size()));
}

void check_128_bit_ids(Checks& checks) {
    UUIDv7 v7(SimClock(START_MS, 20, {{777, -3}}), Random(1));
    ULID ulid(SimClock(START_MS, 20), Random(2));
    const std::vector<Uuid> uuids = generate(20000, [&](int) { return v7.next(); });
    const Names ulids = generate(20000, [&](int) { return ulid.next(); });
    const bool layout = std::ranges::all_of(uuids, [](const Uuid& u) { return u.version() == 7 && u.rfc_variant(); });
    const bool embedded = uuids[0].value.hi >> 16 == static_cast<u64>(START_MS);
    const bool ordered = strictly_increasing(uuids) && strictly_increasing(ulids) &&
                         strictly_increasing(collect(uuids, [](const Uuid& u) { return u.str(); }));
    const bool round_trip = ulids == collect(ulids, [](const std::string& s) { return ulid_encode(ulid_decode(s)); });
    checks.report("UUIDv7 / ULID: version+variant bits, embedded ms, strictly increasing (also as text)",
                  layout && embedded && ordered && round_trip, "20,000 each, with a clock step");

    Random rng(41);
    const std::vector<Uuid> v4 = generate(2000, [&](int) { return uuid4(rng); });
    checks.report("UUIDv4: version 4 + RFC variant bits set, the other 122 bits random",
                  distinct(v4) == v4.size() &&
                      std::ranges::all_of(v4, [](const Uuid& u) { return u.version() == 4 && u.rfc_variant(); }));
}

void check_shard_ids_and_tickets(Checks& checks) {
    bool ok = true;
    const i64 start = 1'400'000'000'000;
    for (const i64 shard : {0, 1, 4095, 8191}) {
        const std::vector<i64> ids = generate(5000, [&](int i) { return instagram_id(start + i / 7, shard, i); });
        for (std::size_t i = 1; i < ids.size(); ++i)
            ok &= ids[i - 1] < ids[i] || decode_instagram(ids[i]).sequence == 0;  // the sequence starts over at 1,024
        const InstagramParts d = decode_instagram(ids[1234]);
        ok &= d.shard == shard && d.sequence == 1234 % 1024 && d.ms == start + 1234 / 7;
    }
    checks.report("Instagram IDs: 41 ms | 13 shard | 10 seq round-trips; shard id readable from the ID", ok,
                  "shards 0, 1, 4095, 8191");

    std::vector<TicketServer> servers = {{1, 2}, {2, 2}};
    TicketClient client(servers);
    const std::vector<i64> tickets = generate(10000, [&](int i) {
        servers[1].up = i < 3000 || i >= 6000;
        return client.next_id();
    });
    const bool odd_in_outage =
        std::all_of(tickets.begin() + 4000, tickets.begin() + 5000, [](i64 t) { return t % 2 == 1; });
    checks.report("ticket servers (offset 1/2, step 2): unique through an outage of one server",
                  distinct(tickets) == tickets.size() && odd_in_outage,
                  "10,000 tickets, server 2 down for 3,000 of them; not globally monotonic");
}

void check_birthday(Checks& checks) {
    Random rng(51);
    const int trials = 1500, n = 400, bits = 17;
    int hits = 0;
    for (int t = 0; t < trials; ++t) {
        std::unordered_set<u64> seen;
        bool collision = false;
        for (int i = 0; i < n && !collision; ++i) collision = !seen.insert(rng.getrandbits(bits)).second;
        hits += collision;
    }
    const double simulated = hits / static_cast<double>(trials), formula = birthday_collision_probability(n, bits);
    checks.report("birthday bound: P(collision) == 1 - exp(-n^2 / 2^(b+1)) (Monte Carlo)",
                  std::abs(simulated - formula) < 0.04,
                  f("n = {}, {}-bit IDs: simulated {:.3f}, formula {:.3f}", n, bits, simulated, formula));
}

void check_btree(Checks& checks) {
    Random rng(61);
    const auto random = generate(40000, [&](int) { return U128{0, rng.getrandbits(64)}; });
    const auto sequential = generate(40000, [](int i) { return U128{0, static_cast<u64>(i)}; });
    const InsertProfile r = insert_profile(random), append = insert_profile(sequential),
                        half = insert_profile(sequential, {.policy = Split::half});
    checks.report("B+-tree: random keys fill ~ln 2 = 0.69; sequential keys 1.0 (0.5 without the rightmost-split rule)",
                  std::abs(r.fill - std::numbers::ln2) < 0.03 && append.fill > 0.98 && std::abs(half.fill - 0.5) < 0.02,
                  f("fill {:.3f} / {:.3f} / {:.3f}; buffer-pool miss rate random {:.2f} vs sequential {:.2f}", r.fill,
                    append.fill, half.fill, r.miss_rate, append.miss_rate));
}

// ---------------------------------------------------------------- 6. resharding

void check_resharding(Checks& checks) {
    const auto runs = [](Strategy s) { return generate(5, [&](int i) { return migrate(s, {.seed = i + 1u}); }); };
    const auto wrong = [](const std::vector<Migration>& r) {
        return collect(r, [](const Migration& m) { return m.wrong; });
    };
    const std::vector<int> lost = wrong(runs(Strategy::copy_then_switch)),
                           blind = wrong(runs(Strategy::double_write_blind)),
                           versioned = wrong(runs(Strategy::double_write_versioned)), none(5, 0);
    checks.report("negative control: copy-then-switch loses writes made during the copy", std::ranges::min(lost) > 0,
                  f("wrong rows per run {} of 5,000", lost));
    checks.report("negative control: double write + BLIND backfill overwrites newer rows", std::ranges::min(blind) > 0,
                  f("wrong rows per run {}", blind));
    checks.report("double write + versioned backfill (put-if-newer): target == source", versioned == none,
                  f("wrong rows per run {}", versioned));
    const std::vector<Migration> replayed = runs(Strategy::snapshot_plus_log);
    checks.report(
        "snapshot + change-log replay: target == source with a 1-tick write pause",
        wrong(replayed) == none &&
            std::ranges::all_of(replayed, [](const Migration& m) { return m.paused_ticks <= 1; }),
        f("wrong {}, ticks {}", wrong(replayed), collect(replayed, [](const Migration& m) { return m.ticks; })));
}

}  // namespace

int main(int argc, char** argv) {
    Args args(argc, argv, "Check everything in partitioning/ against brute force, formulas and invariants.");
    const std::string key =
        args.str("--place", "", "only print the node of this key, under a salted hash and under h64");
    const i64 salt = args.integer("--salt", 1, "the salt that this process would have drawn at its start");
    args.done();
    if (!key.empty()) {
        place(key, salt);
        return 0;
    }

    Checks checks("Partitioning");
    checks.section("1. Placement: mod-N, ring, rendezvous, jump, Maglev");
    check_resize(checks);
    check_ring(checks);
    check_jump(checks);
    check_weights(checks);
    check_maglev(checks);
    check_stable_hash(checks);
    checks.section("2. Rebalancing: fixed partitions, range splits, routing");
    check_fixed_partitions(checks);
    check_ranges(checks);
    check_routing(checks);
    checks.section("3. Hot keys");
    check_salting(checks);
    check_space_saving(checks);
    checks.section("4. Secondary indexes");
    check_indexes(checks);
    check_scatter_gather(checks);
    checks.section("5. Unique IDs");
    check_snowflake(checks);
    check_128_bit_ids(checks);
    check_shard_ids_and_tickets(checks);
    check_birthday(checks);
    check_btree(checks);
    checks.section("6. Online resharding");
    check_resharding(checks);
    return checks.finish();
}
