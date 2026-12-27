/// A step-by-step terminal walkthrough of caching mechanisms as they happen:
///
///   1. LRU: the linked list after every access (hits move to the front, misses evict the tail)
///   2. LFU: the frequency buckets after every access (and why a once-hot key overstays)
///   3. S3-FIFO: a scan flows through the small queue and dies there, the hot keys stay in main
///   4. the stale-set race: a reader and a writer interleave, the cache ends up wrong; the same schedule
///      with a lease is rejected
///   5. a stampede: backend calls per 50 ms around one expiry, no protection vs singleflight
///
///     ./run caching/cache_visual              (press Enter between steps)
///     ./run caching/cache_visual --no-pause
#include <map>

#include "caching/policies.hpp"
#include "caching/races.hpp"
#include "caching/stampede.hpp"
#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"

using namespace caching;

void wait_for_enter() { pause("  [Enter] "); }

/// The keys of parts 1 and 2 are letters, stored as their character codes.
std::string letter(Key key) { return std::string(1, static_cast<char>(key)); }
/// The keys of part 3 are numbers; the keys of a scan are negative, as in workloads.hpp, and shown as s1, s2, ...
std::string number(Key key) { return key < 0 ? f("s{}", -key) : f("{}", key); }

template <class Keys>
std::string boxes(const Keys& keys, std::string (*show)(Key), int width = 3) {
    if (keys.empty()) return "(empty)";
    std::vector<std::string> cells;
    for (const Key key : keys) cells.push_back(f("[{:^{}}]", show(key), width));
    return join(cells, " <-> ");
}

struct Outcome {
    bool hit;
    std::string evicted;  ///< empty if nothing had to go
};
Outcome access(Cache& cache, Key key) {
    const std::set<Key> before = cache.keys();
    Outcome out{cache.access(key), ""};
    for (const Key k : before)
        if (!cache.contains(k)) out.evicted = letter(k);
    return out;
}

void lru_demo() {
    print("\n1. LRU, capacity 3: hash map for lookup + doubly linked list for order");
    print("   head = most recently used, tail = next victim\n");
    LRU cache(3);
    for (const char key : std::string("ABCADBEA")) {
        const Outcome o = access(cache, key);
        std::string note = o.hit ? "HIT  -> move to front" : "MISS -> insert at front";
        if (!o.evicted.empty()) note = "MISS -> evict tail " + o.evicted;
        print("   access {}: {:24} head {} tail", key, note, boxes(cache.order(), letter));
    }
    wait_for_enter();
}

void lfu_demo() {
    print("\n2. LFU, capacity 3: buckets by frequency, LRU order inside a bucket");
    print("   A is hot early, then never used again: watch it survive while new keys churn\n");
    LFU cache(3);
    for (const char key : std::string("AAAABCDBEF")) {
        const Outcome o = access(cache, key);
        std::vector<std::string> buckets;
        for (const auto& [frequency, bucket] : std::map<i64, KeyQueue>(cache.buckets.begin(), cache.buckets.end())) {
            std::vector<std::string> keys;
            for (const Key k : bucket.keys()) keys.push_back(letter(k));
            buckets.push_back(f("f={}: {}", frequency, keys));
        }
        std::string note = o.hit ? "HIT" : "MISS";
        if (!o.evicted.empty()) note += ", evict " + o.evicted;
        print("   access {}: {:14} {}", key, note, join(buckets, "  "));
    }
    print("\n   A (frequency 4) is never touched again but can't be evicted: LFU needs aging");
    print("   (W-TinyLFU halves its counters periodically; see section 6 of the README).");
    wait_for_enter();
}

void s3fifo_demo() {
    const std::string plan = "hot keys 1-3 (each used 3 times), then a one-time scan s1..s8, then 1-3 again";
    print("\n3. S3-FIFO vs LRU, capacity 6: {}\n", plan);
    S3FIFO cache(6);
    LRU lru(6);
    for (const Key key : {1, 2, 3, 1, 2, 3, 1, 2, 3, -1, -2, -3, -4, -5, -6, -7, -8, 1, 2, 3}) {
        const bool hit = cache.access(key), lru_hit = lru.access(key);
        print("   access {:3} S3-FIFO {}  small {:48} main {:22} | LRU {}", number(key), hit ? "HIT " : "miss",
              boxes(cache.small, number, 2), boxes(cache.main, number, 2), lru_hit ? "HIT" : "miss");
    }
    print("\n   Scan keys enter 'small', are never hit again and leave as ghosts (keys only);");
    print("   1-3 were hit twice while in 'small' (the paper's promotion rule), so they moved");
    print("   to 'main' when the scan needed room, and survived it.");
    print("   LRU of the same size let the 8-key scan flush them: 3 misses at the end.");
    wait_for_enter();
}

void race_demo() {
    print("\n4. The stale-set race (cache-aside: read = get / db.read / set; write = db.write / delete)\n");
    const Schedule schedule = {0, 0, 1, 1, 0};  // R1 get, R1 read, W1 write, W1 delete, R1 set
    const std::vector<std::pair<Protocol, std::string>> cases = {{Protocol::Aside, "plain cache-aside"},
                                                                 {Protocol::Lease, "with a lease token"}};
    for (const auto& [protocol, title] : cases) {
        const World w = run_schedule(protocol, 1, 1, schedule);
        print("   {}:", title);
        for (std::size_t i = 0; i < w.log.size(); ++i) print("     t{}  {}", i + 1, w.log[i]);
        const auto entry = w.cache_get();
        print("     end: cache = {}, db = {}  -> {}\n", entry ? entry->value : "empty", w.db_value,
              w.stale() ? "STALE until the TTL expires" : "consistent");
        wait_for_enter();
    }
}

void stampede_demo() {
    const std::string shown = "backend calls per 50 ms around the expiry at t = 5 s";
    print("5. A stampede: one key, 2,000 req/s, recompute 200 ms; {}\n", shown);
    const double width = 0.05;
    const Scenario s{.duration = 5.6, .seed = 3};
    for (const Strategy strategy : {Strategy::None, Strategy::Singleflight}) {
        const StampedeResult r = simulate(strategy, s);
        const std::vector<i64> calls = r.calls_per_bucket(width, s.duration);
        print("   {}:", to_string(strategy));
        for (int i = 98; i < 106; ++i)
            print("     t={:4.2f}s {:4d} {}", i * width, calls[i], repeat("#", std::min<i64>(60, (calls[i] + 1) / 2)));
        print("     total backend calls: {}\n", r.calls.size());
    }
    print("   Without protection every request that arrives during the 200 ms recompute");
    print("   queries the database too (~1 + 2000 * 0.2 = 401 identical queries).");
}

int main(int argc, char** argv) {
    Args args(argc, argv, "Watch LRU, LFU, S3-FIFO, a consistency race and a stampede step by step.");
    if (args.flag("--no-pause", "do not wait for Enter between the parts")) no_pause();
    args.done();
    lru_demo();
    lfu_demo();
    s3fifo_demo();
    race_demo();
    stampede_demo();
}
