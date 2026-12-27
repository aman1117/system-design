/// Correctness checks for everything in caching/: each fast or clever implementation is compared with a
/// brute-force reference, a closed-form formula or an invariant, over seeded random trials.
///
///   1. FIFO, LRU, CLOCK and LFU (O(1) versions) == naive O(n) references, access by access
///   2. invariants for every policy (size <= capacity, hit <=> resident, ARC list bounds)
///   3. Belady == exhaustive search for the optimum; Belady >= every online policy
///   4. LRU inclusion property and Mattson's one-pass curve; FIFO's Belady anomaly (negative control)
///   5. Che's approximation, bucketed Zipf and the Euler-Maclaurin harmonic numbers
///   6. scan and loop resistance: ARC, W-TinyLFU, S3-FIFO vs LRU; count-min sketch never undercounts
///   7. stampedes: 1 + lambda*delta calls with no protection, exactly 1 with singleflight, XFetch's lead
///      time and e^(1/beta) calls per refresh, zero blocked clients with stale-while-revalidate, TTL
///      jitter flattens an avalanche
///   8. races: exhaustive interleavings. Cache-aside goes stale (negative control), leases and versioned
///      deletes never do
///   9. hot keys and the latency formula
///  10. Redis-style expiry: lazy expiry never serves an expired key; the stale fraction matches
///      E / (hz * k); expiry CPU matches E * cost / stale; lazy-only keeps expired keys (negative
///      control); an expiry storm hits the 25 ms budget, TTL jitter avoids it
///
///     ./run caching/cache_check
#include <bit>
#include <cmath>
#include <deque>
#include <limits>
#include <map>
#include <numbers>
#include <set>

#include "caching/cache_sim.hpp"
#include "caching/expiry.hpp"
#include "caching/hot_keys.hpp"
#include "caching/policies.hpp"
#include "caching/races.hpp"
#include "caching/stampede.hpp"
#include "caching/workloads.hpp"
#include "common/check.hpp"
#include "common/text.hpp"

using namespace caching;

double largest(const std::vector<double>& v) { return *std::max_element(v.begin(), v.end()); }
i64 largest(const std::vector<i64>& v) { return *std::max_element(v.begin(), v.end()); }

// ---------------------------------------------------------------- naive references: obviously correct, O(n) per access

/// A list in insertion order.
class NaiveFIFO {
  public:
    explicit NaiveFIFO(std::size_t capacity) : capacity_(capacity) {}
    bool access(Key key) {
        if (std::find(items_.begin(), items_.end(), key) != items_.end()) return true;
        if (items_.size() >= capacity_) items_.erase(items_.begin());
        items_.push_back(key);
        return false;
    }
    std::set<Key> keys() const { return {items_.begin(), items_.end()}; }

  private:
    std::size_t capacity_;
    std::vector<Key> items_;
};

/// The keys of a map, and the key with the smallest value.
template <class V>
std::set<Key> keys_of(const std::map<Key, V>& m) {
    std::set<Key> out;
    for (const auto& [key, value] : m) out.insert(key);
    return out;
}
template <class V>
Key key_of_smallest(const std::map<Key, V>& m) {
    return std::min_element(m.begin(), m.end(), [](const auto& a, const auto& b) { return a.second < b.second; })
        ->first;
}

/// The time of each key's last use.
class NaiveLRU {
  public:
    explicit NaiveLRU(std::size_t capacity) : capacity_(capacity) {}
    bool access(Key key) {
        const bool hit = last_use_.contains(key);
        if (!hit && last_use_.size() >= capacity_) last_use_.erase(key_of_smallest(last_use_));
        last_use_[key] = ++time_;
        return hit;
    }
    std::set<Key> keys() const { return keys_of(last_use_); }
    std::vector<Key> newest_first() const {
        const std::set<Key> all = keys();
        std::vector<Key> out(all.begin(), all.end());
        std::sort(out.begin(), out.end(), [&](Key a, Key b) { return last_use_.at(a) > last_use_.at(b); });
        return out;
    }

  private:
    std::size_t capacity_;
    std::map<Key, i64> last_use_;
    i64 time_ = 0;
};

/// CLOCK restated as "second-chance FIFO": a queue of keys with a "used since" bit.
class NaiveSecondChance {
  public:
    explicit NaiveSecondChance(std::size_t capacity) : capacity_(capacity) {}
    bool access(Key key) {
        for (auto& [k, used] : queue_)
            if (k == key) {
                used = true;
                return true;
            }
        if (queue_.size() >= capacity_) {
            while (queue_.front().second) {  // used: clear the bit and send it to the back
                queue_.push_back({queue_.front().first, false});
                queue_.pop_front();
            }
            queue_.pop_front();
        }
        queue_.push_back({key, false});
        return false;
    }
    std::set<Key> keys() const {
        std::set<Key> out;
        for (const auto& [key, used] : queue_) out.insert(key);
        return out;
    }

  private:
    std::size_t capacity_;
    std::deque<std::pair<Key, bool>> queue_;
};

/// (how often, when last) for each key; the smallest pair is the victim.
class NaiveLFU {
  public:
    explicit NaiveLFU(std::size_t capacity) : capacity_(capacity) {}
    bool access(Key key) {
        const bool hit = uses_.contains(key);
        if (!hit && uses_.size() >= capacity_) uses_.erase(key_of_smallest(uses_));
        auto& [count, last] = uses_[key];
        ++count;
        last = ++time_;
        return hit;
    }
    std::set<Key> keys() const { return keys_of(uses_); }

  private:
    std::size_t capacity_;
    std::map<Key, std::pair<i64, i64>> uses_;
    i64 time_ = 0;
};

/// Half of the time uniform, half of the time Zipf with a random skew.
Trace random_trace(Random& rng, std::size_t length, i64 n_keys) {
    if (rng.random() < 0.5) {
        Trace trace(length);
        for (Key& key : trace) key = rng.randrange(n_keys);
        return trace;
    }
    const double alpha = rng.choice(std::vector<double>{0.6, 1.0, 1.4});
    return zipf_trace(n_keys, alpha, length, rng.randrange(1'000'000));
}

// ---------------------------------------------------------------- 1

template <class Naive>
void compare_with(Checks& checks, Random& rng, const std::string& policy) {
    const int trials = 150;
    int mismatches = 0;
    for (int t = 0; t < trials; ++t) {
        const i64 capacity = rng.randint(1, 12), n_keys = rng.randint(2, 30), length = rng.randint(1, 300);
        const auto fast = make(policy, capacity);
        Naive naive(capacity);
        for (const Key key : random_trace(rng, length, n_keys))
            if (fast->access(key) != naive.access(key) || fast->keys() != naive.keys()) {
                ++mismatches;
                break;
            }
    }
    checks.report(f("{:5} == naive reference", policy), mismatches == 0,
                  f("{} random traces, capacities 1-12, {} mismatches", trials, mismatches));
}

void check_references(Checks& checks) {
    checks.section("1. O(1) policies == naive references (every access, every resident set)");
    Random rng(1);
    compare_with<NaiveFIFO>(checks, rng, "FIFO");
    compare_with<NaiveLRU>(checks, rng, "LRU");
    compare_with<NaiveSecondChance>(checks, rng, "CLOCK");
    compare_with<NaiveLFU>(checks, rng, "LFU");

    LRU lru(5);
    NaiveLRU naive(5);
    bool ok = true;
    for (const Key key : random_trace(rng, 500, 12)) {
        lru.access(key);
        naive.access(key);
        ok &= lru.order() == naive.newest_first();
    }
    checks.report("LRU linked list order == recency order", ok, "500 accesses");
}

// ---------------------------------------------------------------- 2

bool arc_bounds_hold(const ARC& a) {
    std::set<Key> resident;
    for (const KeyQueue* list : {&a.t1, &a.t2})
        for (const Key key : list->keys()) resident.insert(key);
    const std::size_t c = a.capacity, once = a.t1.size() + a.b1.size(), twice = a.t2.size() + a.b2.size();
    return a.t1.size() + a.t2.size() <= c && once <= c && once + twice <= 2 * c && 0 <= a.p &&
           a.p <= static_cast<double>(c) && resident == a.keys();
}

void check_invariants(Checks& checks) {
    checks.section("2. Invariants for every policy (random traces)");
    Random rng(2);
    for (const std::string& policy : ONLINE) {
        bool ok = true;
        int steps = 0;
        for (int t = 0; t < 60 && ok; ++t) {
            const i64 capacity = rng.randint(1, 40), n_keys = rng.randint(2, 120);
            const auto cache = make(policy, capacity);
            const ARC* arc = dynamic_cast<const ARC*>(cache.get());
            for (const Key key : random_trace(rng, 400, n_keys)) {
                const bool was_resident = cache->contains(key), hit = cache->access(key);
                ++steps;
                ok &= hit == was_resident && cache->contains(key) && cache->size() <= cache->capacity &&
                      (!arc || arc_bounds_hold(*arc));
            }
        }
        checks.report(
            f("{:9} hit <=> resident, size <= capacity{}", policy, policy == "ARC" ? ", ARC list bounds" : ""), ok,
            f("{:,} accesses", steps));
    }
}

// ---------------------------------------------------------------- 3

/// The fewest misses any eviction choices can reach, by trying them all. The keys are 0 to 6, so a set of
/// resident keys is a number below 2^7 (one bit per key). Working from the end of the trace backwards,
/// fewest[set] is the answer for the rest of the trace when these keys are resident.
int optimal_misses(const Trace& trace, int capacity) {
    const unsigned sets = 1u << 7;
    std::vector<int> fewest(sets, 0);
    for (auto it = trace.rbegin(); it != trace.rend(); ++it) {
        const unsigned key = 1u << *it;
        std::vector<int> before(sets);
        for (unsigned resident = 0; resident < sets; ++resident) {
            if (resident & key) {
                before[resident] = fewest[resident];
            } else if (std::popcount(resident) < capacity) {
                before[resident] = 1 + fewest[resident | key];
            } else {
                int best = std::numeric_limits<int>::max();
                for (unsigned victim = 1; victim < sets; victim <<= 1)
                    if (resident & victim) best = std::min(best, fewest[(resident ^ victim) | key]);
                before[resident] = 1 + best;
            }
        }
        fewest = before;
    }
    return fewest[0];
}

i64 count_hits(const std::string& policy, std::size_t capacity, const Trace& trace) {
    const auto cache = make(policy, capacity, trace);
    return std::count_if(trace.begin(), trace.end(), [&](Key key) { return cache->access(key); });
}
i64 count_misses(const std::string& policy, std::size_t capacity, const Trace& trace) {
    return static_cast<i64>(trace.size()) - count_hits(policy, capacity, trace);
}

void check_belady(Checks& checks) {
    checks.section("3. Belady's MIN");
    Random rng(3);
    bool ok = true;
    const int small_traces = 200;
    for (int t = 0; t < small_traces; ++t) {
        const i64 capacity = rng.randint(1, 4);
        Trace trace(rng.randint(1, 16));
        for (Key& key : trace) key = rng.randrange(rng.randint(2, 7));
        ok &= count_misses("Belady", capacity, trace) == optimal_misses(trace, static_cast<int>(capacity));
    }
    checks.report("Belady misses == exhaustive-search optimum", ok, f("{} traces up to 16 accesses", small_traces));

    ok = true;
    double smallest_margin = 1.0;
    for (int t = 0; t < 40; ++t) {
        const i64 capacity = rng.randint(2, 30), n_keys = rng.randint(10, 300);
        const Trace trace = random_trace(rng, 2000, n_keys);
        const i64 best = count_hits("Belady", capacity, trace);
        for (const std::string& policy : ONLINE) {
            const i64 hits = count_hits(policy, capacity, trace);
            ok &= hits <= best;
            smallest_margin = std::min(smallest_margin,
                                       static_cast<double>(best - hits) / static_cast<double>(std::max<i64>(1, best)));
        }
    }
    checks.report("Belady hits >= every online policy", ok,
                  f("40 traces x {} policies, smallest margin {:.1%}", ONLINE.size(), smallest_margin));
}

// ---------------------------------------------------------------- 4

void check_inclusion(Checks& checks) {
    checks.section("4. LRU is a stack algorithm; FIFO is not");
    Random rng(4);
    bool ok = true;
    for (int t = 0; t < 40; ++t) {
        const i64 n_keys = rng.randint(5, 60);
        std::deque<LRU> caches;
        for (std::size_t c = 1; c <= 15; ++c) caches.emplace_back(c);
        for (const Key key : random_trace(rng, 400, n_keys)) {
            std::set<Key> smaller;
            for (LRU& cache : caches) {
                cache.access(key);
                const std::set<Key> larger = cache.keys();
                ok &= std::includes(larger.begin(), larger.end(), smaller.begin(), smaller.end());
                smaller = larger;
            }
        }
    }
    checks.report("LRU(C) contents subset of LRU(C+1) at every step", ok, "40 traces, C = 1..15");

    const Trace trace = zipf_trace(2000, 0.9, 20'000, 5);
    const std::vector<i64> sizes = {1, 10, 50, 100, 400, 1000};
    const std::vector<double> one_pass = lru_curve(trace, sizes, 0.0);
    std::vector<double> direct;
    std::vector<std::string> shown;
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        direct.push_back(hit_ratio("LRU", sizes[i], trace, 0.0));
        shown.push_back(f("C={}: {:.1%}", sizes[i], one_pass[i]));
    }
    checks.report("Mattson one-pass curve == LRU simulated at each size", one_pass == direct, join(shown, ", "));

    const auto distances = stack_distances({'a', 'b', 'c', 'a', 'b'});
    checks.report("stack distances of a b c a b",
                  distances == std::vector<std::optional<i64>>{std::nullopt, std::nullopt, std::nullopt, 3, 3},
                  f("{}", distances));

    const Trace anomaly = {1, 2, 3, 4, 1, 2, 5, 1, 2, 3, 4, 5};
    const i64 fifo3 = count_misses("FIFO", 3, anomaly), fifo4 = count_misses("FIFO", 4, anomaly);
    const i64 lru3 = count_misses("LRU", 3, anomaly), lru4 = count_misses("LRU", 4, anomaly);
    checks.report("negative control: FIFO has Belady's anomaly (more memory, MORE misses)",
                  fifo4 > fifo3 && lru4 <= lru3,
                  f("FIFO 3 frames {} misses, 4 frames {}; LRU {} -> {}", fifo3, fifo4, lru3, lru4));
}

// ---------------------------------------------------------------- 5

void check_formulas(Checks& checks) {
    checks.section("5. Closed forms: Che's approximation, Zipf sums");
    const i64 n = 3000;
    const double alpha = 0.8;
    const std::vector<double> probs = zipf_probs(n, alpha);
    const std::vector<i64> sizes = {25, 250, 1000};
    const std::vector<double> simulated = lru_curve(zipf_trace(n, alpha, 100'000, 6), sizes, 0.2);
    std::vector<double> errors;
    for (std::size_t i = 0; i < sizes.size(); ++i)
        errors.push_back(std::fabs(simulated[i] - che_lru_hit_ratio(probs, sizes[i])));
    checks.report("Che's approximation == simulated LRU (Zipf 0.8)", largest(errors) < 0.01,
                  f("max |error| {:.2f} percentage points at C = {}", 100 * largest(errors), sizes));

    const i64 big = 200'000;
    std::vector<double> terms;
    for (i64 r = 1; r <= big; ++r) terms.push_back(std::pow(r, -0.9));
    const double relative = std::fabs(harmonic(big, 0.9) / fsum(terms) - 1);
    checks.report("Euler-Maclaurin H(n, 0.9) == exact sum", relative < 1e-9,
                  f("n = {:,}: rel. error {:.1e}", big, relative));

    const std::vector<Bucket> buckets = zipf_buckets(n, alpha, 300);
    double mass = 0, count = 0;
    for (const Bucket& b : buckets) mass += b.count * b.p, count += b.count;
    std::vector<double> diffs;
    for (const i64 c : sizes) diffs.push_back(std::fabs(che_lru_hit_ratio(buckets, c) - che_lru_hit_ratio(probs, c)));
    checks.report("bucketed Zipf (300 buckets) reproduces Che on all keys",
                  largest(diffs) < 0.002 && std::fabs(mass - 1) < 1e-9 && count == static_cast<double>(n),
                  f("max diff {:.3f} percentage points, total mass {:.12f}", 100 * largest(diffs), mass));
    checks.report("partial sums add up", std::fabs(partial_sum(1, 30'000, 1.0) - partial_sum(1, 9'999, 1.0) -
                                                   partial_sum(10'000, 30'000, 1.0)) < 1e-12);
}

// ---------------------------------------------------------------- 6

void check_scan_resistance(Checks& checks) {
    checks.section("6. Scan/loop resistance and the count-min sketch");
    const Trace scans = scan_polluted(5000, 1.0, 40'000, 2000, 1000, 7);
    const double lru = hit_ratio("LRU", 300, scans);
    bool ok = true;
    std::string shown = f("LRU {:.1%}", lru);
    for (const char* policy : {"ARC", "W-TinyLFU", "S3-FIFO"}) {
        const double h = hit_ratio(policy, 300, scans);
        shown += f(", {} {:.1%}", policy, h);
        ok &= h > lru + 0.03;
    }
    checks.report("ARC, W-TinyLFU, S3-FIFO beat LRU by > 3 points on a scan-polluted trace", ok, shown);

    const Trace loop = loop_trace(550, 11'000);
    const double lru_loop = hit_ratio("LRU", 500, loop), tiny_loop = hit_ratio("W-TinyLFU", 500, loop);
    checks.report("loop over 550 keys, cache 500: LRU gets 0%, W-TinyLFU keeps most",
                  lru_loop == 0.0 && tiny_loop > 0.8, f("LRU {:.1%}, W-TinyLFU {:.1%}", lru_loop, tiny_loop));

    const std::size_t width = 256;
    CountMinSketch sketch(width, 4, 1'000'000'000);  // counters that never fill up
    const Trace stream = zipf_trace(3000, 1.0, 20'000, 8);
    for (const Key key : stream) sketch.add(key);
    const double bound = std::numbers::e / static_cast<double>(width) * static_cast<double>(stream.size());
    int undercounts = 0, within = 0;
    const auto true_counts = tally(stream);
    for (const auto& [key, count] : true_counts) {
        const i64 excess = sketch.estimate(key) - count;
        undercounts += excess < 0;
        within += static_cast<double>(excess) <= bound;
    }
    const double share = static_cast<double>(within) / static_cast<double>(true_counts.size());
    checks.report("count-min never undercounts; 99% of keys within (e/w) * N", undercounts == 0 && share >= 0.99,
                  f("{:,} keys, bound {:.0f}, within {:.1%}", true_counts.size(), bound, share));
}

// ---------------------------------------------------------------- 7

void check_stampede(Checks& checks) {
    checks.section("7. Stampedes, coalescing, XFetch, stale-while-revalidate, jitter");
    const Scenario s{.duration = 60, .seed = 21};  // 2,000 req/s, TTL 5 s, recompute 200 ms
    double calls = 0;
    i64 episodes = 0;
    for (const i64 seed : {21, 22, 23}) {
        const StampedeResult r = simulate(Strategy::None, {.duration = 40, .seed = seed});
        calls += static_cast<double>(r.calls.size());
        episodes += r.episodes;
    }
    const double per_expiry = calls / static_cast<double>(episodes),
                 expected = expected_none_calls_per_expiry(s.rate, s.compute);
    checks.report("no protection: calls per expiry == 1 + lambda * delta", std::fabs(per_expiry / expected - 1) < 0.05,
                  f("{:.0f} measured vs {:.0f}, {} expiries over 3 seeds", per_expiry, expected, episodes));

    const StampedeResult sf = simulate(Strategy::Singleflight, s);
    checks.report(
        "singleflight: exactly 1 backend call per key per expiry",
        static_cast<i64>(sf.calls.size()) == sf.episodes && sf.max_in_flight_per_key == 1 &&
            largest(sf.waits) <= s.compute + 1e-12,
        f("{} calls / {} expiries, max wait {:.0f} ms", sf.calls.size(), sf.episodes, largest(sf.waits) * 1000));

    const StampedeResult xf = simulate(Strategy::XFetch, {.rate = 500, .ttl = 2, .duration = 300, .seed = 22});
    const XFetchTheory theory = expected_xfetch(500, s.compute, 1);
    const double lead = average(xf.early_leads);
    const auto misses =
        std::count_if(xf.calls.begin(), xf.calls.end(), [](const auto& c) { return c.reason == Reason::Miss; });
    checks.report("XFetch: first early recompute lead == delta*beta*(ln(lambda*delta*beta) + gamma)",
                  std::fabs(lead / theory.lead - 1) < 0.08,
                  f("{:.2f} s vs {:.2f} s, {} refreshes at 500 req/s", lead, theory.lead, xf.early_leads.size()));
    checks.report("XFetch: calls per refresh == e^(1/beta); the key never actually expires",
                  std::fabs(xf.calls_per_episode() / theory.calls - 1) < 0.2 && misses == 0,
                  f("{:.2f} vs {:.2f}; {} blocking misses", xf.calls_per_episode(), theory.calls, misses));

    const StampedeResult swr = simulate(Strategy::StaleWhileRevalidate, s);
    checks.report("stale-while-revalidate: no client ever waits, 1 call per refresh",
                  swr.clients_blocked() == 0 && static_cast<i64>(swr.calls.size()) == swr.episodes,
                  f("{:,} stale responses, {} calls", swr.stale_served, swr.calls.size()));

    Scenario many{.rate = 10'000, .ttl = 20, .compute = 0.05, .duration = 25, .n_keys = 1000, .alpha = 0.8, .seed = 11};
    const i64 flat = largest(simulate(Strategy::Singleflight, many).calls_per_bucket(0.1, many.duration));
    many.jitter = 0.2;
    const i64 jittered = largest(simulate(Strategy::Singleflight, many).calls_per_bucket(0.1, many.duration));
    checks.report("TTL jitter +-20% cuts the avalanche peak by > 10x", flat > 10 * jittered,
                  f("peak {:,} QPS -> {:,} QPS", flat * 10, jittered * 10));
}

// ---------------------------------------------------------------- 8

void check_races(Checks& checks) {
    checks.section("8. Cache-consistency races (exhaustive interleavings)");
    const Exploration aside = explore(Protocol::Aside, 1, 1);
    checks.report("negative control: cache-aside has a stale-set interleaving", aside.stale > 0,
                  f("{} of {} interleavings end stale", aside.stale, aside.interleavings));
    const Exploration set = explore(Protocol::SetOnWrite, 1, 2);
    checks.report("negative control: set-on-write races between two writers", set.stale > 0,
                  f("{} of {}", set.stale, set.interleavings));
    for (const Protocol protocol : {Protocol::Lease, Protocol::Versioned}) {
        bool ok = true;
        std::vector<std::string> shown;
        for (const auto& [readers, writers] : CONFIGS) {
            const Exploration e = explore(protocol, readers, writers);
            ok &= e.stale == 0;
            shown.push_back(f("{}R+{}W: {:,} stale of {:,}", readers, writers, e.stale, e.interleavings));
        }
        checks.report(to_string(protocol) + ": zero stale outcomes in every interleaving", ok, join(shown, ", "));
    }
}

// ---------------------------------------------------------------- 9

void check_hot_and_latency(Checks& checks) {
    checks.section("9. Hot keys and the latency formula");
    const Fleet fleet{.n_keys = 20'000, .requests = 60'000, .seed = 3};
    const ShardLoads base = shard_loads(Scheme::Baseline, fleet), l1 = shard_loads(Scheme::L1Local, fleet),
                     copies = shard_loads(Scheme::ReplicateHot, fleet);
    checks.report("hot key: L1 and hot-key replication cut the hottest shard's load",
                  l1.max_qps < base.max_qps / 2 && copies.max_qps < base.max_qps * 0.7,
                  f("max/mean {:.2f} -> L1 {:.2f}, replicated {:.2f}", base.max_over_mean, l1.max_over_mean,
                    copies.max_over_mean));
    const double h = 0.95;
    const double simulated = average(sample_latencies(h, 40'000, 9)), formula = mean_latency(h, 0.5, 10.5);
    checks.report("mean latency == h * t_hit + (1 - h) * t_miss", std::fabs(simulated / formula - 1) < 0.03,
                  f("simulated {:.3f} ms vs formula {:.3f} ms at h = 95%", simulated, formula));
}

// ---------------------------------------------------------------- 10

/// Random set/get/cycle operations against a plain map of expiry times. Counts wrong answers of get() and
/// cycles that deleted a live key.
void check_store(Checks& checks) {
    Random rng(31);
    ExpiringStore store({}, 31);
    std::map<Key, double> expires;
    int wrong = 0;
    double now = 0;
    for (int i = 0; i < 20'000; ++i) {
        now += rng.expovariate(50.0);
        const Key key = rng.randrange(300);
        const double action = rng.random();
        if (action < 0.4) {
            const double ttl = rng.uniform(0.5, 20);
            store.set(key, now, ttl);
            expires[key] = now + ttl;
        } else if (action < 0.9) {
            const auto it = expires.find(key);
            wrong += store.get(key, now) != (it != expires.end() && now < it->second);
        } else {
            store.active_cycle(now, rng.random() < 0.5);
            wrong += std::any_of(expires.begin(), expires.end(),
                                 [&](const auto& e) { return e.second > now && !store.contains(e.first); });
        }
    }
    checks.report("GET never serves an expired key, active cycles never delete a live one", wrong == 0,
                  f("20,000 random set/get/cycle ops, {} wrong; {} lazy and {:,} active deletions", wrong,
                    store.deleted_lazy, store.deleted_active));
}

void check_expiry(Checks& checks) {
    checks.section("10. Redis-style expiry: lazy + active sampling (expiry.hpp)");
    check_store(checks);

    const ExpiryStats low = simulate_expiry(
        {.duration = 1500, .write_rate = 5, .ttl = {200, 600}, .measure_from = 700, .measure_every = 5});
    const double got = average(low.stale_share), want = expected_stale_fraction(5);
    checks.report("low expiry rate: stale fraction == E / (hz * k)", std::fabs(got / want - 1) < 0.15,
                  f("{:.2%} measured vs {:.2%}, ~{:,.0f} keys, 5 expiries/s", got, want, average(low.keys)));

    ExpiryScenario busy{.duration = 120, .write_rate = 500, .ttl = {20, 60}, .measure_from = 70};
    std::vector<double> stale, errors;
    for (const bool fast : {false, true}) {
        busy.config.fast_cycles = fast;
        const ExpiryStats r = simulate_expiry(busy);
        const double cpu = average(std::vector<double>(r.all_ms.begin() + 700, r.all_ms.end())) / 100;  // from t = 70 s
        stale.push_back(average(r.stale_share));
        errors.push_back(std::fabs(cpu / (500e-6 / stale.back()) - 1));
    }
    checks.report("high rate: expiry CPU == E * cost / stale; fast cycles cut the stale share",
                  largest(errors) < 0.1 && stale[1] < stale[0],
                  f("stale {:.1%} slow-only -> {:.1%} with fast cycles; CPU vs formula within {:.1%}", stale[0],
                    stale[1], largest(errors)));

    busy.config.active = false;
    const double lazy = simulate_expiry(busy).stale_share.back();
    checks.report("negative control: lazy expiry alone keeps expired, never-read keys in memory", lazy > 0.5,
                  f("{:.0%} of resident keys are expired after 120 s vs {:.0%} with active expiry", lazy, stale[1]));

    const Storm same = storm(50'000, 60.0), jittered = storm(50'000, {48, 72});
    checks.report(
        "expiry storm: one TTL hits the 25 ms budget; TTL jitter keeps cycles short",
        same.worst_block_ms >= same.budget_ms - 1e-9 && jittered.worst_block_ms < same.budget_ms / 5,
        f("50,000 keys: longest block {:.1f} ms, peak expiry share {:.0%} -> with +-20% jitter {:.2f} ms, {:.0%}",
          same.worst_block_ms, same.peak_cpu, jittered.worst_block_ms, jittered.peak_cpu));
}

int main() {
    Checks checks("Caching");
    check_references(checks);
    check_invariants(checks);
    check_belady(checks);
    check_inclusion(checks);
    check_formulas(checks);
    check_scan_resistance(checks);
    check_stampede(checks);
    check_races(checks);
    check_hot_and_latency(checks);
    check_expiry(checks);
    return checks.finish();
}
