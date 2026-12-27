#pragma once
/// @file
/// Eviction policies, built from scratch: FIFO, LRU, CLOCK, LFU, ARC, W-TinyLFU, S3-FIFO and
/// Belady's offline optimum.
///
/// A cache of capacity C holds at most C keys. On every access it answers "hit or miss"; on a miss
/// it fetches the object and must decide (a) whether to keep it at all (admission) and (b) which
/// resident key to throw out to make room (eviction). Every policy here is a different answer to
/// "which key is least likely to be needed soon?":
///
///   FIFO       the oldest inserted key                 (ignores reuse entirely)
///   LRU        the least recently used key             (recency; hash map + doubly linked list)
///   CLOCK      LRU approximated with one bit per slot  (what OS page caches use)
///   LFU        the least frequently used key           (frequency; O(1) frequency buckets)
///   ARC        adapts the split between "seen once" and "seen twice" using ghost lists
///   W-TinyLFU  small LRU window + frequency-based admission (count-min sketch) + segmented LRU
///   S3-FIFO    three FIFO queues: most new keys are evicted quickly ("quick demotion")
///   Belady     evicts the key used farthest in the future (needs the future: an upper bound)
///
/// They share one interface: access(key) returns true on a hit, and contains(), size() and keys()
/// describe the resident keys. All operations are O(1) amortized (Belady is O(log n)).
///
///     ./run caching/policies          a tiny demo trace through every policy

#include <algorithm>
#include <array>
#include <bit>
#include <deque>
#include <memory>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/dict.hpp"

namespace caching {

using namespace lab;

/// The id of an object. A simulation only asks "is this the same key?", so a number is enough.
using Key = i64;

/// Keys in order, oldest first. Appending (queue[key] = true), removing any key and popping the
/// oldest are all O(1): it is the hash map + linked list that LRU below writes out by hand.
using KeyQueue = Dict<Key, bool>;

/// What every policy offers.
class Cache {
  public:
    explicit Cache(std::size_t capacity) : capacity(capacity) {
        if (capacity < 1) throw std::invalid_argument("capacity must be >= 1");
    }
    virtual ~Cache() = default;
    Cache(const Cache&) = delete;  // LRU's list nodes point at each other: a copy would point into the original
    Cache& operator=(const Cache&) = delete;

    /// Use `key` once. True on a hit; on a miss the object is fetched and the policy decides what stays.
    virtual bool access(Key key) = 0;
    virtual bool contains(Key key) const = 0;
    virtual std::size_t size() const = 0;
    /// The resident keys, sorted.
    virtual std::set<Key> keys() const = 0;

    const std::size_t capacity;
};

/// A cache whose resident keys live in `index`, next to what the policy remembers about each of
/// them (Info): a list node, a slot number, a counter, ... Subclasses only implement access().
template <class Info>
class IndexedCache : public Cache {
  public:
    using Cache::Cache;
    bool contains(Key key) const override { return index.contains(key); }
    std::size_t size() const override { return index.size(); }
    std::set<Key> keys() const override {
        std::set<Key> out;
        for (const auto& [key, info] : index) out.insert(key);
        return out;
    }

  protected:
    std::unordered_map<Key, Info> index;
};

// ---------------------------------------------------------------- FIFO

/// Evict in insertion order. A hit changes nothing.
class FIFO : public IndexedCache<bool> {
  public:
    using IndexedCache::IndexedCache;
    bool access(Key key) override {
        if (index.contains(key)) return true;
        if (index.size() >= capacity) {
            index.erase(queue_.front());
            queue_.pop_front();
        }
        queue_.push_back(key);
        index[key] = true;
        return false;
    }

  private:
    std::deque<Key> queue_;
};

// ---------------------------------------------------------------- LRU: hash map + doubly linked list

struct Node {
    Key key = 0;
    Node *prev = nullptr, *next = nullptr;
};

/// The classic O(1) LRU: a hash map finds a key's list node; the list is ordered by recency.
///
///     head <-> [most recent] <-> ... <-> [least recent] <-> tail     (head and tail are sentinels)
///
/// A hit unlinks the node and links it again after head (6 pointer writes). A miss evicts
/// tail.prev. No step depends on the cache size: that is the whole trick. The nodes are stored
/// inside the hash map, whose elements never move in memory, so pointers to them stay valid.
class LRU : public IndexedCache<Node> {
  public:
    explicit LRU(std::size_t capacity) : IndexedCache(capacity) {
        head_.next = &tail_;
        tail_.prev = &head_;
    }

    /// Access `key`; return true on a hit. Hit: unlink its node and link it again after head, O(1).
    /// Miss: if full, evict tail.prev (the least recent) from list and index; insert at the head.
    /// Keeps `index` exact (key -> node) and the list in recency order (see order()).
    /// README section 5; graded by cache_check: "LRU == naive reference", "LRU linked list order ==
    /// recency order", the LRU invariant line and the inclusion and Mattson lines of section 4.
    bool access(Key key) override {
        if (const auto it = index.find(key); it != index.end()) {
            unlink(it->second);  // a hit makes the key the most recent one
            push_front(it->second);
            return true;
        }
        if (index.size() >= capacity) {
            Node& victim = *tail_.prev;  // the least recently used key
            unlink(victim);
            index.erase(index.find(victim.key));
        }
        Node& node = index[key];
        node.key = key;
        push_front(node);
        return false;
    }

    /// Keys from most to least recently used.
    std::vector<Key> order() const {
        std::vector<Key> out;
        for (const Node* n = head_.next; n != &tail_; n = n->next) out.push_back(n->key);
        return out;
    }

  private:
    static void unlink(Node& n) {
        n.prev->next = n.next;
        n.next->prev = n.prev;
    }
    void push_front(Node& n) {
        n.prev = &head_;
        n.next = head_.next;
        head_.next->prev = &n;
        head_.next = &n;
    }

    Node head_, tail_;
};

// ---------------------------------------------------------------- CLOCK (second chance)

/// LRU approximated with one reference bit per slot and a rotating hand.
///
/// A hit only sets the slot's bit (no list surgery, no lock on the hot path). To evict, the hand
/// sweeps: a slot with bit 1 gets a second chance (bit -> 0), the first slot with bit 0 is the
/// victim. Operating-system page caches and many database buffer pools use variants.
class CLOCK : public IndexedCache<std::size_t> {  // key -> its slot
  public:
    explicit CLOCK(std::size_t capacity) : IndexedCache(capacity), slots_(capacity), used_(capacity, false) {}
    bool access(Key key) override {
        if (const auto it = index.find(key); it != index.end()) {
            used_[it->second] = true;
            return true;
        }
        std::size_t slot = index.size();  // the next empty slot, while there is one
        if (slot == capacity) {
            while (used_[hand_]) {
                used_[hand_] = false;
                advance();
            }
            slot = hand_;
            index.erase(slots_[slot]);
            advance();
        }
        slots_[slot] = key;
        used_[slot] = false;
        index[key] = slot;
        return false;
    }

  private:
    void advance() { hand_ = (hand_ + 1) % capacity; }

    std::vector<Key> slots_;
    std::vector<bool> used_;
    std::size_t hand_ = 0;
};

// ---------------------------------------------------------------- LFU in O(1) (Shah, Mitra & Matani 2010)

/// Evict the least frequently used key; ties are broken by least recently used.
///
/// buckets[f] holds the keys used exactly f times, in recency order, and min_freq is the smallest f
/// with a bucket. A hit moves a key from bucket f to f + 1; a miss evicts the oldest key of bucket
/// min_freq and sets min_freq to 1. All O(1). (Frequencies count accesses since the key was last
/// inserted: "in-cache LFU".)
class LFU : public IndexedCache<i64> {  // key -> how often it was used
  public:
    using IndexedCache::IndexedCache;

    /// Access `key`; return true on a hit. Hit: bump() it from bucket f to f + 1. Miss: if full,
    /// evict the OLDEST key of buckets[min_freq] (LRU tie-break) and drop the bucket if it is now
    /// empty; insert with count 1 and set min_freq = 1. Every step is O(1); `index` maps key -> count.
    /// README section 5; graded by cache_check: "LFU == naive reference" and the LFU
    /// "hit <=> resident, size <= capacity" invariant line.
    bool access(Key key) override {
        if (index.contains(key)) {
            bump(key);
            return true;
        }
        if (index.size() >= capacity) {
            KeyQueue& bucket = buckets.at(min_freq);
            index.erase(bucket.pop_front().first);
            if (bucket.empty()) buckets.erase(min_freq);
        }
        index[key] = 1;
        buckets[1][key] = true;
        min_freq = 1;
        return false;
    }

    std::unordered_map<i64, KeyQueue> buckets;  ///< only non-empty buckets are kept
    i64 min_freq = 0;

  private:
    void bump(Key key) {
        const i64 f = index[key]++;
        KeyQueue& bucket = buckets.at(f);
        bucket.erase(key);
        if (bucket.empty()) {
            buckets.erase(f);
            if (min_freq == f) min_freq = f + 1;  // the key moved up, so the minimum moved up with it
        }
        buckets[f + 1][key] = true;
    }
};

// ---------------------------------------------------------------- ARC (Megiddo & Modha, FAST 2003)

/// Adaptive Replacement Cache. Two LRU lists of resident keys and two "ghost" lists of recently evicted keys:
///
///   t1  seen once recently           b1  ghosts evicted from t1
///   t2  seen at least twice          b2  ghosts evicted from t2
///
/// The target size p of t1 adapts: a hit in ghost b1 means "t1 was too small" (p grows); a hit in b2
/// means "t2 was too small" (p shrinks). A one-time scan only ever touches t1, so it cannot flush the
/// frequently used keys in t2: scan resistance for free.
class ARC : public IndexedCache<int> {  // key -> 1 or 2: the list it is in
  public:
    using IndexedCache::IndexedCache;

    /// Access `key`; return true on a hit (key in t1 or t2). Megiddo & Modha FAST'03 Fig. 4: a t1 hit
    /// moves the key to the end of t2, a t2 hit to the end of t2 again; a ghost hit in b1 grows p by
    /// max(|b2|/|b1|, 1), one in b2 shrinks it by max(|b1|/|b2|, 1), then replace() makes room and the
    /// key enters t2 (it still counts as a miss); a brand-new key first trims t1 + b1 to < c and all
    /// four lists to < 2c, then enters t1. Keeps |t1| + |t2| <= c and `index` (resident keys) exact.
    /// README section 6; graded by cache_check: "ARC ... ARC list bounds", the scan-pollution line
    /// and "Belady hits >= every online policy".
    bool access(Key key) override {
        const std::size_t c = capacity;
        if (t1.erase(key)) {
            add_to_t2(key);
            return true;
        }
        if (t2.contains(key)) {
            t2.move_to_end(key);
            return true;
        }
        if (b1.contains(key)) {
            p = std::min(static_cast<double>(c), p + std::max(ratio(b2, b1), 1.0));
            replace(false);
            b1.erase(key);
            add_to_t2(key);
            return false;
        }
        if (b2.contains(key)) {
            p = std::max(0.0, p - std::max(ratio(b1, b2), 1.0));
            replace(true);
            b2.erase(key);
            add_to_t2(key);
            return false;
        }
        const std::size_t once = t1.size() + b1.size(), total = once + t2.size() + b2.size();
        if (once >= c) {
            if (t1.size() < c) {
                b1.pop_front();
                replace(false);
            } else {
                index.erase(t1.pop_front().first);
            }
        } else if (total >= c) {
            if (total >= 2 * c) b2.pop_front();
            if (t1.size() + t2.size() >= c) replace(false);
        }
        t1[key] = true;
        index[key] = 1;
        return false;
    }

    KeyQueue t1, t2, b1, b2;  ///< each from least to most recently used
    double p = 0;

  private:
    static double ratio(const KeyQueue& a, const KeyQueue& b) {
        return static_cast<double>(a.size()) / static_cast<double>(b.size());
    }
    /// Evict the oldest key of t1 or t2, whichever is above its target size, and remember it as a ghost.
    void replace(bool hit_in_b2) {
        const auto n1 = static_cast<double>(t1.size());
        const bool from_t1 = (!t1.empty() && (n1 > p || (hit_in_b2 && n1 == p))) || t2.empty();
        const Key old = (from_t1 ? t1 : t2).pop_front().first;
        (from_t1 ? b1 : b2)[old] = true;
        index.erase(old);
    }
    void add_to_t2(Key key) {
        t2[key] = true;
        index[key] = 2;
    }
};

// ---------------------------------------------------------------- W-TinyLFU (Einziger, Friedman & Manes, 2017)

/// Approximate frequency counts in a few KB: `depth` rows of `width` small counters.
///
/// add() increments one counter per row; estimate() is the minimum over the rows. Collisions can
/// only add, so estimate >= true count. After N additions the overestimate is at most (e / width) * N
/// (e = 2.718...); the chance that a key exceeds this is at most e^(-depth). Counters stop at `cap`
/// (15 = 4 bits, as in Caffeine). When `sample_size` additions have been counted, all counters and
/// that count are halved: old popularity fades ("aging"). 0 = never.
class CountMinSketch {
  public:
    explicit CountMinSketch(std::size_t width, std::size_t depth = 4, u32 cap = 15, i64 sample_size = 0)
        : width_(width), cap_(cap), sample_size_(sample_size), rows_(depth, std::vector<u32>(width, 0)) {
        if (depth > SEEDS.size()) throw std::invalid_argument("at most 6 rows");
    }

    void add(Key key) {
        for (std::size_t r = 0; r < rows_.size(); ++r)
            if (u32& counter = rows_[r][column(key, r)]; counter < cap_) ++counter;
        if (++additions_ == sample_size_) halve();
    }
    i64 estimate(Key key) const {
        u32 low = cap_;
        for (std::size_t r = 0; r < rows_.size(); ++r) low = std::min(low, rows_[r][column(key, r)]);
        return low;
    }

    i64 halvings = 0;  ///< how often the counters were halved

  private:
    static constexpr std::array<u32, 6> SEEDS = {0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D,
                                                 0x27D4EB2F, 0x165667B1, 0xD3A2646C};

    /// The counter of `key` in one row. Each row has its own hash function, so two keys that collide
    /// in one row rarely collide in all of them. The multiplications wrap around at 2^32 on purpose.
    std::size_t column(Key key, std::size_t row) const {
        const u32 h = static_cast<u32>(static_cast<u64>(key)) * 2654435761u;
        u32 x = (h ^ SEEDS[row]) * 0x01000193u;
        x ^= x >> 15;
        return x % width_;
    }
    void halve() {
        for (std::vector<u32>& row : rows_)
            for (u32& counter : row) counter /= 2;
        additions_ /= 2;
        ++halvings;
    }

    std::size_t width_;
    u32 cap_;
    i64 sample_size_, additions_ = 0;
    std::vector<std::vector<u32>> rows_;
};

enum class Region { Window, Probation, Protected };

/// The policy inside Caffeine: window LRU (1%) -> admission filter -> segmented LRU main cache
/// (probation 20% + protected 80%).
///
/// Every access is counted in a count-min sketch. A new key enters the small window. The key the
/// window pushes out is a *candidate*: it only enters the main cache if the sketch says it is more
/// popular than the main cache's own victim (the least recent key of probation). One-hit wonders and
/// scans therefore never displace popular keys. A hit in probation promotes the key to protected;
/// when protected is full its least recent key moves back to probation.
class WTinyLFU : public IndexedCache<Region> {
  public:
    explicit WTinyLFU(std::size_t capacity, double window_share = 0.01)
        : IndexedCache(capacity),
          window_cap_(std::max<std::size_t>(1, static_cast<std::size_t>(static_cast<double>(capacity) * window_share))),
          main_cap_(capacity - window_cap_),
          protected_cap_(static_cast<std::size_t>(static_cast<double>(main_cap_) * 0.8)),
          sketch_(std::bit_ceil(4 * std::max<std::size_t>(capacity, 16)), 4, 15,
                  10 * static_cast<i64>(std::max<std::size_t>(capacity, 16))) {}

    bool access(Key key) override {
        sketch_.add(key);
        if (const auto it = index.find(key); it != index.end()) {
            if (it->second == Region::Window) window_.move_to_end(key);
            else if (it->second == Region::Protected) protected_.move_to_end(key);
            else promote(key);
            return true;
        }
        window_[key] = true;
        index[key] = Region::Window;
        if (window_.size() > window_cap_) {
            const Key candidate = window_.pop_front().first;
            index.erase(candidate);
            admit(candidate);
        }
        return false;
    }

    i64 admitted = 0, rejected = 0;  ///< decisions of the filter once the main cache was full

  private:
    void add_to_probation(Key key) {
        probation_[key] = true;
        index[key] = Region::Probation;
    }
    void promote(Key key) {
        probation_.erase(key);
        protected_[key] = true;
        index[key] = Region::Protected;
        if (protected_.size() > protected_cap_) add_to_probation(protected_.pop_front().first);
    }
    void admit(Key candidate) {
        if (main_cap_ == 0) return;
        if (probation_.size() + protected_.size() < main_cap_) {
            add_to_probation(candidate);
            return;
        }
        KeyQueue& source = probation_.empty() ? protected_ : probation_;
        const Key victim = source.front().first;
        if (sketch_.estimate(candidate) > sketch_.estimate(victim)) {
            source.erase(victim);  // the newcomer has earned its place
            index.erase(victim);
            add_to_probation(candidate);
            ++admitted;
        } else {
            ++rejected;  // one-hit wonder: dropped, main untouched
        }
    }

    std::size_t window_cap_, main_cap_, protected_cap_;
    KeyQueue window_, probation_, protected_;
    CountMinSketch sketch_;
};

// ---------------------------------------------------------------- S3-FIFO (Yang et al., SOSP 2023)

/// Three FIFO queues: small S (10%), main M (90%) and ghost G (keys only, as many as M).
///
/// New keys go to S with a 2-bit counter at 0; every hit bumps it (up to 3), no list is reordered.
/// When S needs room its oldest key leaves: to M if it was hit at least `promote_hits` times while in
/// S (the paper's rule is 2, "hit twice while in S"), otherwise to G as a ghost (key without data). A
/// miss on a ghost goes straight to M. M is a FIFO with "lazy promotion": a key with a positive
/// counter at the front is put back at the end with counter - 1 instead of being evicted (as in
/// CLOCK). Most one-hit wonders leave S after a short stay ("quick demotion"). `promote_hits = 1` is
/// the more permissive variant some descriptions use.
class S3FIFO : public IndexedCache<int> {  // key -> its 2-bit counter
  public:
    explicit S3FIFO(std::size_t capacity, double small_share = 0.1, int promote_hits = 2)
        : IndexedCache(capacity),
          small_cap_(std::max<std::size_t>(1, static_cast<std::size_t>(static_cast<double>(capacity) * small_share))),
          main_cap_(capacity - small_cap_),
          promote_hits_(promote_hits) {
        if (promote_hits < 1 || promote_hits > 3) throw std::invalid_argument("the 2-bit counter stops at 3");
    }

    /// Access `key`; return true on a hit. Hit: raise its counter (at most to 3), nothing moves.
    /// Miss: evict() until there is room; a key found in the ghost queue goes straight to main, any
    /// other new key to small; its counter starts at 0. Keeps size() <= capacity and every resident
    /// key in exactly one of small and main.
    /// README section 6 (Yang et al., SOSP 2023); graded by cache_check: "S3-FIFO hit <=> resident,
    /// size <= capacity" and the scan-pollution line of section 6 (S3-FIFO > LRU + 3 points).
    bool access(Key key) override {
        if (const auto it = index.find(key); it != index.end()) {
            it->second = std::min(it->second + 1, 3);
            return true;
        }
        while (index.size() >= capacity) evict();
        if (ghost.erase(key)) main.push_back(key);
        else small.push_back(key);
        index[key] = 0;
        return false;
    }

    std::deque<Key> small, main;  ///< front = oldest
    KeyQueue ghost;

  private:
    void evict() {
        if (small.size() >= small_cap_ || main.empty()) evict_small();
        else evict_main();
    }
    void evict_small() {
        while (!small.empty()) {
            const Key key = small.front();
            small.pop_front();
            if (index.at(key) >= promote_hits_) {
                main.push_back(key);
                index[key] = 0;
                if (main.size() > main_cap_) return evict_main();
            } else {
                index.erase(key);
                ghost[key] = true;
                if (ghost.size() > std::max<std::size_t>(main_cap_, 1)) ghost.pop_front();
                return;
            }
        }
    }
    void evict_main() {
        while (!main.empty()) {
            const Key key = main.front();
            main.pop_front();
            int& counter = index.at(key);
            if (counter == 0) {
                index.erase(key);
                return;
            }
            --counter;
            main.push_back(key);
        }
    }

    std::size_t small_cap_, main_cap_;
    int promote_hits_;
};

// ---------------------------------------------------------------- Belady's MIN (1966), the offline optimum

/// Evict the resident key whose next use is farthest in the future (or never).
///
/// It needs the whole trace in advance, so no real cache can run it; it is the ceiling every online
/// policy is measured against. next_use_[i] is the position of the next access to trace[i] (n + i if
/// there is none: different for every i, and larger than any position). A max-heap of (next use, key)
/// finds the victim in O(log n); entries that are out of date are skipped when they reach the top
/// ("lazy deletion").
class Belady : public IndexedCache<i64> {  // key -> position of its next use
  public:
    Belady(std::size_t capacity, const std::vector<Key>& trace)
        : IndexedCache(capacity), trace_(trace), next_use_(trace.size()) {
        std::unordered_map<Key, i64> next;  // while walking backwards: where each key is used next
        const auto n = static_cast<i64>(trace.size());
        for (i64 i = n - 1; i >= 0; --i) {
            const auto [it, never] = next.try_emplace(trace[i], n + i);
            next_use_[i] = it->second;
            it->second = i;
        }
    }

    /// Access the next key of the trace (it must equal `key`, else this throws); return true on a hit.
    /// On a miss with a full cache, evict the resident key whose next use is farthest away: pop the
    /// max-heap of (next use, key), skipping entries that no longer match index[key] (the key was
    /// used again, or evicted). Then record this key's own next use in `index` and in the heap.
    /// README section 6; graded by cache_check section 3: "Belady misses == exhaustive-search
    /// optimum" and "Belady hits >= every online policy".
    bool access(Key key) override {
        if (time_ >= trace_.size() || trace_[time_] != key)
            throw std::invalid_argument("Belady must be fed exactly the trace it was built with");
        const i64 next = next_use_[time_++];
        const bool hit = index.contains(key);
        while (!hit && index.size() >= capacity) {
            const auto [use, victim] = heap_.top();
            heap_.pop();
            if (const auto it = index.find(victim); it != index.end() && it->second == use) index.erase(it);
        }
        index[key] = next;
        heap_.push({next, key});
        return hit;
    }

  private:
    std::vector<Key> trace_;
    std::vector<i64> next_use_;
    std::size_t time_ = 0;
    std::priority_queue<std::pair<i64, Key>> heap_;
};

// ---------------------------------------------------------------- by name

/// The policies a real cache can run (no knowledge of the future), in the order of every table.
inline const std::vector<std::string> ONLINE = {"FIFO", "LRU", "CLOCK", "LFU", "ARC", "W-TinyLFU", "S3-FIFO"};
/// The same, with the offline optimum last.
inline const std::vector<std::string> POLICY_NAMES = {"FIFO", "LRU",       "CLOCK",   "LFU",
                                                      "ARC",  "W-TinyLFU", "S3-FIFO", "Belady"};

/// A cache by name, e.g. make("LRU", 100). Belady also needs the trace it will be fed.
inline std::unique_ptr<Cache> make(const std::string& name, std::size_t capacity, const std::vector<Key>& trace = {}) {
    if (name == "FIFO") return std::make_unique<FIFO>(capacity);
    if (name == "LRU") return std::make_unique<LRU>(capacity);
    if (name == "CLOCK") return std::make_unique<CLOCK>(capacity);
    if (name == "LFU") return std::make_unique<LFU>(capacity);
    if (name == "ARC") return std::make_unique<ARC>(capacity);
    if (name == "W-TinyLFU") return std::make_unique<WTinyLFU>(capacity);
    if (name == "S3-FIFO") return std::make_unique<S3FIFO>(capacity);
    if (name == "Belady") return std::make_unique<Belady>(capacity, trace);
    throw std::invalid_argument("unknown policy " + name);
}

}  // namespace caching
