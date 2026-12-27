#pragma once
/// @file
/// Unique ID generation without a central bottleneck: Snowflake, Instagram-style shard IDs, ULID /
/// UUIDv7, UUIDv4, a Flickr-style ticket server, and why ID choice matters to your B-tree.
///
/// Requirements an ID scheme trades off: unique (never collide, even across machines and clock
/// glitches), roughly time-ordered ("k-sorted": sortable by creation time, friendly to B-tree inserts
/// and range scans), compact (64 bits fits a BIGINT; 128 bits does not), coordination-free (no
/// network call per ID), and not leaking information you care about (count, rate).
///
///   - Snowflake (Twitter, 2010): 1 unused sign bit | 41 bits ms since a custom epoch (~69.7 years) |
///     10 bits worker id (1,024 workers) | 12 bits sequence (4,096 IDs per ms per worker). The hard
///     parts are the sequence overflow (wait for the next ms) and the CLOCK GOING BACKWARDS (NTP
///     step, VM migration): wait if it is a small step, refuse if large.
///   - Instagram (2012): 41 bits ms | 13 bits logical shard id | 10 bits per-shard sequence,
///     generated inside PostgreSQL so the ID embeds the shard that owns the row.
///   - ULID / UUIDv7 (RFC 9562, 2024): 48 bits Unix ms + 74-80 random bits: 128-bit, sortable, no
///     worker id to assign. Monotonic within a millisecond via a counter.
///   - UUIDv4: 122 random bits. Unique by the birthday bound, but RANDOM inserts into a B-tree: pages
///     ~69% full (ln 2) and every insert touches a random page (cache misses).
///   - Ticket server (Flickr, 2010): a database AUTO_INCREMENT behind REPLACE INTO; two servers with
///     increment 2 and offsets 1 and 2 for availability (odd and even IDs).
///
///     ./run partitioning/ids

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"

namespace partitioning {

using namespace lab;

// ---------------------------------------------------------------- a clock we control

/// Simulated millisecond clock. Real time advances 1 ms every `calls_per_ms` reads (a generator
/// producing that many IDs per ms); `sleep` advances it; `jumps` maps a read number to a sudden step
/// (negative = the clock goes backwards, like an NTP correction).
class SimClock {
  public:
    explicit SimClock(i64 start_ms, i64 calls_per_ms = 1000, std::map<i64, i64> jumps = {})
        : ms(start_ms), calls_per_ms(calls_per_ms), jumps(std::move(jumps)) {}

    i64 now() {
        ++reads;
        if (reads % calls_per_ms == 0) ++ms;
        if (const auto it = jumps.find(reads); it != jumps.end()) ms += it->second;
        return ms;
    }
    void sleep(i64 duration) {
        ms += duration;
        slept_ms += duration;
    }

    i64 ms, calls_per_ms;
    std::map<i64, i64> jumps;
    i64 reads = 0, slept_ms = 0;
};

// ---------------------------------------------------------------- Snowflake: 41 bits ms | 10 worker | 12 sequence

inline constexpr i64 TWITTER_EPOCH_MS = 1288834974657;  ///< 2010-11-04, the epoch in Twitter's open-source Snowflake
inline constexpr int TIMESTAMP_BITS = 41, WORKER_BITS = 10, SEQUENCE_BITS = 12;
inline constexpr i64 MAX_WORKER = (1 << WORKER_BITS) - 1, MAX_SEQUENCE = (1 << SEQUENCE_BITS) - 1;

struct ClockMovedBackwards : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct SnowflakeOptions {
    i64 epoch_ms = TWITTER_EPOCH_MS;
    i64 max_backward_ms = 10;      ///< a larger step back is an error, a smaller one is waited out
    bool handle_backwards = true;  ///< false: the naive generator, which repeats IDs
};

/// 64-bit k-sorted IDs: (ms - epoch) << 22 | worker << 12 | sequence.
class Snowflake {
  public:
    /// Several workers may read the same clock, so it is not copied.
    Snowflake(i64 worker_id, SimClock& clock, const SnowflakeOptions& o = {})
        : worker(worker_id), options(o), clock_(clock) {
        if (worker_id < 0 || worker_id > MAX_WORKER) throw std::invalid_argument("worker id needs 10 bits");
    }

    /// The next 64-bit ID: ms since the epoch << 22 | worker << 12 | sequence.
    /// Same ms as the last ID: sequence + 1; after 4,096 in one ms, wait for the next ms. Clock moved
    /// back (and handle_backwards is on): wait if it is at most max_backward_ms, else throw
    /// ClockMovedBackwards. Keeps IDs strictly increasing per worker (so unique), and last_ms,
    /// sequence and waits up to date.
    /// README section 12; graded by check section 5 (the Snowflake lines).
    i64 next_id() {
        i64 now = clock_.now();
        if (now < last_ms && options.handle_backwards) {
            if (last_ms - now > options.max_backward_ms)
                throw ClockMovedBackwards(f("clock moved back {} ms", last_ms - now));
            now = wait_until(last_ms);  // small step: wait it out
        }
        if (now == last_ms) {
            sequence = (sequence + 1) & MAX_SEQUENCE;
            if (sequence == 0) now = wait_until(last_ms + 1);  // 4,096 IDs in this ms: go on in the next one
        } else {
            sequence = 0;
        }
        last_ms = now;
        return ((now - options.epoch_ms) << (WORKER_BITS + SEQUENCE_BITS)) | (worker << SEQUENCE_BITS) | sequence;
    }

    i64 worker;
    SnowflakeOptions options;
    i64 last_ms = -1, sequence = 0;
    int waits = 0;

  private:
    i64 wait_until(i64 target_ms) {
        i64 now = clock_.now();
        while (now < target_ms) {
            ++waits;
            clock_.sleep(target_ms - now);
            now = clock_.now();
        }
        return now;
    }
    SimClock& clock_;
};

struct SnowflakeParts {
    i64 ms, worker, sequence;
};
inline SnowflakeParts decode_snowflake(i64 id, i64 epoch_ms = TWITTER_EPOCH_MS) {
    return {(id >> (WORKER_BITS + SEQUENCE_BITS)) + epoch_ms, (id >> SEQUENCE_BITS) & MAX_WORKER, id & MAX_SEQUENCE};
}

/// The tempting 'just use the current time in ms' ID. Collides whenever two IDs are made in the same
/// millisecond (and on every backwards clock step).
inline i64 naive_timestamp_id(SimClock& clock) { return clock.now(); }

// ---------------------------------------------------------------- Instagram: 41 bits ms | 13 shard | 10 sequence

inline constexpr i64 INSTAGRAM_EPOCH_MS = 1314220021721;  ///< the custom epoch in Instagram's 2012 blog example

inline i64 instagram_id(i64 now_ms, i64 shard, i64 sequence, i64 epoch_ms = INSTAGRAM_EPOCH_MS) {
    return ((now_ms - epoch_ms) << 23) | ((shard & 0x1FFF) << 10) | (sequence % 1024);
}
struct InstagramParts {
    i64 ms, shard, sequence;
};
inline InstagramParts decode_instagram(i64 id, i64 epoch_ms = INSTAGRAM_EPOCH_MS) {
    return {(id >> 23) + epoch_ms, (id >> 10) & 0x1FFF, id & 0x3FF};
}

// ---------------------------------------------------------------- 128-bit IDs: UUIDv4, UUIDv7 and ULID

/// A 128-bit number as two halves; it sorts like the number.
struct U128 {
    u64 hi = 0, lo = 0;
    auto operator<=>(const U128&) const = default;
};

/// The 128 bits of a UUID, with the fields that RFC 9562 fixes for every version.
struct Uuid {
    U128 value;
    auto operator<=>(const Uuid&) const = default;

    int version() const { return static_cast<int>((value.hi >> 12) & 0xF); }
    bool rfc_variant() const { return value.lo >> 62 == 0b10; }
    /// 8-4-4-4-12 hexadecimal digits: 018bcfe5-6800-7000-...
    std::string str() const {
        return f("{:08x}-{:04x}-{:04x}-{:04x}-{:012x}", value.hi >> 32, (value.hi >> 16) & 0xFFFF, value.hi & 0xFFFF,
                 value.lo >> 48, value.lo & 0xFFFFFFFFFFFF);
    }
};
/// Overwrite the version (4 bits) and variant (2 bits) fields.
inline Uuid stamp(U128 v, u64 version) {
    v.hi = (v.hi & ~u64{0xF000}) | (version << 12);
    v.lo = (v.lo & ~(u64{0b11} << 62)) | (u64{0b10} << 62);
    return {v};
}

/// UUIDv4: 128 random bits minus the 6 that version and variant take = 122.
inline Uuid uuid4(Random& rng) {
    const u64 lo = rng.getrandbits(64), hi = rng.getrandbits(64);
    return stamp({hi, lo}, 4);
}

/// RFC 9562 UUIDv7: unix_ts_ms (48) | ver = 7 (4) | rand_a (12) | var = 10 (2) | rand_b (62).
/// rand_a is used as a per-ms counter (RFC 9562 section 6.2, method 1), so IDs from one generator are
/// strictly increasing even within a millisecond.
class UUIDv7 {
  public:
    UUIDv7(SimClock clock, Random rng) : clock_(std::move(clock)), rng_(rng) {}

    Uuid next() {
        i64 ms = std::max(clock_.now(), last_ms_);  // never go backwards: reuse the last timestamp
        if (ms != last_ms_) {
            counter_ = 0;
        } else if (++counter_ > 0xFFF) {  // counter exhausted: move to the next ms
            ++ms;
            counter_ = 0;
        }
        last_ms_ = ms;
        return stamp({(static_cast<u64>(ms) << 16) | counter_, rng_.getrandbits(62)}, 7);
    }

  private:
    SimClock clock_;
    Random rng_;
    i64 last_ms_ = -1;
    u64 counter_ = 0;
};

/// 32 characters without I, L, O and U, which are easy to misread. They are in ASCII order, so the
/// text sorts like the number.
inline const std::string CROCKFORD = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

/// 128 bits -> 26 characters of 5 bits each.
inline std::string ulid_encode(U128 v) {
    std::string out(26, '0');
    for (auto c = out.rbegin(); c != out.rend(); ++c) {
        *c = CROCKFORD[v.lo & 31];
        v = {v.hi >> 5, (v.hi << 59) | (v.lo >> 5)};  // the next 5 bits
    }
    return out;
}
inline U128 ulid_decode(const std::string& text) {
    U128 v;
    for (const char c : text) {
        const std::size_t digit = CROCKFORD.find(c);
        if (digit == std::string::npos) throw std::invalid_argument("not a ULID: " + text);
        v = {(v.hi << 5) | (v.lo >> 59), (v.lo << 5) | digit};
    }
    return v;
}

/// 48 bits ms | 80 random bits; monotonic: within the same ms, increment the random part.
class ULID {
  public:
    ULID(SimClock clock, Random rng) : clock_(std::move(clock)), rng_(rng) {}

    std::string next() {
        const i64 ms = std::max(clock_.now(), last_ms_);
        if (ms == last_ms_) {
            if (++random_.lo == 0) ++random_.hi;  // carry
        } else {
            last_ms_ = ms;
            random_.lo = rng_.getrandbits(64);
            random_.hi = rng_.getrandbits(15);  // 79 random bits; the 80th stays 0, to leave room to increment
        }
        return ulid_encode({(static_cast<u64>(ms) << 16) | random_.hi, random_.lo});
    }

  private:
    SimClock clock_;
    Random rng_;
    i64 last_ms_ = -1;
    U128 random_;
};

/// P(at least one collision among n random IDs of `bits` bits) ~ 1 - exp(-n^2 / 2^(bits+1)): n IDs
/// make n(n-1)/2 pairs, and each pair is equal with probability 1/2^bits.
inline double birthday_collision_probability(double n, int bits) {
    return -std::expm1(-n * (n - 1) / 2.0 / std::pow(2.0, bits));  // expm1(x) = e^x - 1, accurate for tiny x
}

// ---------------------------------------------------------------- ticket servers (Flickr)

struct ServerDown : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Centralized but simple: a database counter with auto_increment_offset = offset and
/// auto_increment_increment = step.
class TicketServer {
  public:
    TicketServer(i64 offset, i64 step) : next_value_(offset), step_(step) {}

    i64 ticket() {
        if (!up) throw ServerDown("ticket server down");
        const i64 value = next_value_;
        next_value_ += step_;
        return value;
    }
    bool up = true;

  private:
    i64 next_value_, step_;
};

/// Round-robin over the ticket servers, skipping the ones that are down.
class TicketClient {
  public:
    explicit TicketClient(std::vector<TicketServer>& servers) : servers_(servers) {}

    i64 next_id() {
        for (std::size_t tries = 0; tries < servers_.size(); ++tries) {
            TicketServer& server = servers_[turn_++ % servers_.size()];
            try {
                return server.ticket();
            } catch (const ServerDown&) {  // ask the next one
            }
        }
        throw ServerDown("all ticket servers down");
    }

  private:
    std::vector<TicketServer>& servers_;
    std::size_t turn_ = 0;
};

// ---------------------------------------------------------------- what the ID does to a B+-tree primary key

enum class Split {
    half,    ///< always 50/50: what you get for random keys
    append,  ///< an insert at the very right end starts a fresh page and leaves the old one full
};

/// The leaf level of a B+-tree: sorted pages of `capacity` keys. A full page splits; InnoDB and
/// PostgreSQL both special-case the rightmost split like Split::append. An LRU buffer pool of
/// `pool_pages` pages counts misses.
class LeafLevel {
  public:
    explicit LeafLevel(std::size_t capacity = 64, Split policy = Split::append, std::size_t pool_pages = 64)
        : capacity(capacity), policy(policy), pool_pages(pool_pages) {}

    /// Insert a key; return the id of the page that received it.
    int insert(U128 key) {
        ++inserts;
        const auto page = std::ranges::upper_bound(pages, key, {}, &Page::low) - 1;  // the last page with low <= key
        const auto at = page->keys.insert(std::ranges::upper_bound(page->keys, key), key);
        touch(page->id);
        if (page->keys.size() <= capacity) return page->id;

        const bool appended = policy == Split::append && page == pages.end() - 1 && at == page->keys.end() - 1;
        const auto middle = appended ? at : page->keys.begin() + std::ssize(page->keys) / 2;
        Page right{*middle, {middle, page->keys.end()}, next_page_id_++};
        page->keys.erase(middle, page->keys.end());
        touch(right.id);
        const int target = key < right.low ? page->id : right.id;
        pages.insert(page + 1, std::move(right));
        return target;
    }

    double fill_factor() const {
        std::size_t used = 0;
        for (const Page& p : pages) used += p.keys.size();
        return static_cast<double>(used) / static_cast<double>(pages.size() * capacity);
    }
    double miss_rate() const { return misses / std::max(1.0, static_cast<double>(inserts)); }

    struct Page {
        U128 low;  ///< smallest key that belongs here
        std::vector<U128> keys;
        int id;
    };
    std::size_t capacity;
    Split policy;
    std::size_t pool_pages;
    std::vector<Page> pages = {{{}, {}, 0}};  ///< in key order; at first one empty page
    int misses = 0, inserts = 0;

  private:
    /// Use a page: a hit makes it the most recent one, a miss loads it and evicts the least recent.
    void touch(int page_id) {
        if (pool_.contains(page_id)) {
            pool_.move_to_end(page_id);
            return;
        }
        ++misses;
        pool_[page_id] = true;
        if (pool_.size() > pool_pages) pool_.pop_front();
    }
    int next_page_id_ = 1;
    Dict<int, bool> pool_;  // the pages in memory, least recently used first
};

struct ProfileOptions {
    std::size_t capacity = 64;
    Split policy = Split::append;
    std::size_t pool_pages = 64;
    int window = 1000;  ///< the last inserts, over which touched pages and misses are counted
};
struct InsertProfile {
    double fill = 0;
    std::size_t pages = 0;
    std::size_t touched_per_window = 0;  ///< distinct pages that received a key during the window
    double miss_rate = 0;                ///< buffer-pool misses per insert during the window
};
/// Insert all keys in the given order and measure the index at the end.
inline InsertProfile insert_profile(const std::vector<U128>& keys, const ProfileOptions& o = {}) {
    LeafLevel tree(o.capacity, o.policy, o.pool_pages);
    for (const U128& k : std::span(keys).first(keys.size() - o.window)) tree.insert(k);
    tree.misses = tree.inserts = 0;
    std::set<int> touched;
    for (const U128& k : std::span(keys).last(o.window)) touched.insert(tree.insert(k));
    return {tree.fill_factor(), tree.pages.size(), touched.size(), tree.miss_rate()};
}

}  // namespace partitioning
