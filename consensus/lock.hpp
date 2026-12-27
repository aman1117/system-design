#pragma once
/// @file
/// Leases, locks and fencing tokens: why a lock with a timeout is not enough.
///
/// A lock service (in real life etcd, ZooKeeper or Chubby, backed by consensus) grants a *lease*:
/// the lock is yours until it expires, so a crashed holder cannot block everyone forever. But a
/// holder can be paused (GC, VM migration, page faults, a slow disk) for longer than its lease
/// without knowing it. It wakes up, still believes it holds the lock, and writes, while someone
/// else holds the lock too. Checking "is my lease still valid?" right before the write does not
/// help: the pause can hit between the check and the write.
///
/// The fix (Chubby's sequencers, Kleppmann's fencing tokens): every grant carries a number that
/// increases with every grant, and the *storage* remembers the highest token it has seen and
/// rejects anything older. The resource protects itself; the lock is only an optimization.
///
/// Fencing must cover the whole critical section: if only writes are fenced, a stale holder can
/// still read, sleep, and then write *before* the new holder's first write raises the bar.
///
/// lock.cpp tells the story step by step and measures lost updates.

#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "consensus/raft.hpp"  // Sim

namespace consensus {

/// One lock with a lease and a fencing token (think: a key in etcd with a lease and its revision
/// number, or a ZooKeeper ephemeral node and its zxid).
class LockService {
  public:
    explicit LockService(double lease_ms, i64 last_token = 0) : lease_ms(lease_ms), token_(last_token) {}
    const double lease_ms;

    /// The fencing token of the new holder, or nothing while somebody else holds the lock.
    std::optional<i64> acquire(const std::string& client, double now) {
        if (holder_ && now < expires_) return {};
        holder_ = client;
        expires_ = now + lease_ms;
        return ++token_;  // every grant gets a higher number
    }
    void release(const std::string& client, i64 token) {
        if (holder_ == client && token_ == token) holder_.reset();
    }

  private:
    std::optional<std::string> holder_;
    double expires_ = 0;
    i64 token_;
};

enum class Fencing { None, Writes, All };
inline std::string name(Fencing x) { return x == Fencing::None ? "none" : x == Fencing::Writes ? "writes" : "all"; }

/// A shared counter that checks fencing tokens on nothing, on writes only, or on every access (then
/// reads register their token too).
class Storage {
  public:
    explicit Storage(Fencing fencing) : fencing_(fencing) {}
    i64 value = 0;
    i64 max_token = 0;  ///< the highest token seen

    /// Nothing if the token is too old.
    std::optional<i64> read(i64 token) {
        if (fencing_ == Fencing::All && !admit(token)) return {};
        return value;
    }
    bool write(i64 token, i64 new_value) {
        if (fencing_ != Fencing::None && !admit(token)) return false;
        value = new_value;
        return true;
    }

  private:
    bool admit(i64 token) {
        if (token < max_token) return false;  // a newer holder has been here: this one is stale
        max_token = token;
        return true;
    }
    Fencing fencing_;
};

struct LockStats {
    i64 acked = 0;   ///< increments the storage accepted
    i64 fenced = 0;  ///< operations it rejected
    i64 pauses = 0, expired_before_write = 0;
    i64 final_value = 0;
    i64 lost = 0;  ///< acknowledged increments that are missing from the final counter
};

/// acquire -> read counter -> check lease -> write counter + 1 -> release, again and again. Any step
/// may be followed by a stop-the-world pause.
class Worker {
  public:
    Worker(std::string name, Sim& sim, LockService& lock, Storage& store, Random rng, double pause_prob,
           double max_pause, LockStats& stats)
        : name_(std::move(name)), sim_(sim), lock_(lock), store_(store), rng_(std::move(rng)), pause_prob_(pause_prob),
          max_pause_(max_pause), stats_(stats) {}
    Worker(const Worker&) = delete;  // the simulation's queue holds its address

    void start() {
        sim_.after(rng_.uniform(0, 10), [this] { acquire(); });
    }

  private:
    /// The next step, one network round trip later (and sometimes a long pause later).
    void then(std::function<void()> step) {
        double delay = rng_.uniform(1.0, 5.0);
        if (rng_.random() < pause_prob_) {
            delay += rng_.uniform(0, max_pause_);
            ++stats_.pauses;
        }
        sim_.after(delay, std::move(step));
    }
    void acquire() {
        const std::optional<i64> token = lock_.acquire(name_, sim_.now);
        if (!token) return sim_.after(rng_.uniform(5, 20), [this] { acquire(); });
        token_ = *token;
        lease_end_ = sim_.now + lock_.lease_ms;
        then([this] { read(); });
    }
    void read() {
        const std::optional<i64> value = store_.read(token_);
        if (!value) return finish(true);
        seen_ = *value;
        then([this] { check_lease(); });
    }
    void check_lease() {
        if (sim_.now >= lease_end_) {
            ++stats_.expired_before_write;
            return finish();
        }
        then([this] { write(); });  // the pause can land right here, after the check
    }
    void write() {
        const bool accepted = store_.write(token_, seen_ + 1);
        stats_.acked += accepted;
        finish(!accepted);
    }
    void finish(bool fenced = false) {
        stats_.fenced += fenced;
        lock_.release(name_, token_);
        sim_.after(rng_.uniform(1, 10), [this] { acquire(); });
    }

    std::string name_;
    Sim& sim_;
    LockService& lock_;
    Storage& store_;
    Random rng_;
    double pause_prob_, max_pause_;
    LockStats& stats_;
    i64 token_ = 0, seen_ = 0;
    double lease_end_ = 0;
};

struct LockOptions {
    i64 seed = 0;
    int workers = 4;
    double lease_ms = 1000.0;
    double pause_prob = 0.05;  ///< per step; the pause lasts U(0, max_pause) ms
    double duration = 60'000.0;
};
/// Run workers that increment a shared counter under a lease lock, and count lost updates.
inline LockStats simulate(Fencing fencing, double max_pause, const LockOptions& o = {}) {
    Random rng(o.seed);
    Sim sim;
    LockService lock(o.lease_ms);
    Storage store(fencing);
    LockStats stats;
    std::deque<Worker> workers;
    for (int i = 1; i <= o.workers; ++i) {
        const std::string name = "w" + std::to_string(i);
        workers.emplace_back(name, sim, lock, store, Random(rng.random()), o.pause_prob, max_pause, stats).start();
    }
    sim.run_until(o.duration);
    stats.final_value = store.value;
    stats.lost = stats.acked - store.value;
    return stats;
}

/// Kleppmann's scenario, scripted: client1 gets the lock (token 33), reads, and pauses past its
/// lease; client2 gets the lock (token 34). In the basic story client2 writes first; with
/// new_holder_pauses client2 is itself paused between its read and its write, so the stale client1
/// writes first (the case that fencing only writes misses). The last line is the verdict.
inline std::vector<std::string> gc_pause_story(Fencing fencing, bool new_holder_pauses = false) {
    LockService lock(1000.0, 32);
    Storage store(fencing);
    std::vector<std::string> out;
    const i64 t1 = lock.acquire("client1", 0).value();
    out.push_back(f("t=   0 ms  client1 acquires the lock: token {}, lease until t=1000", t1));
    const i64 v1 = store.read(t1).value();
    out.push_back(f("t=  10 ms  client1 reads counter = {}, then a 1,500 ms GC pause starts", v1));
    const i64 t2 = lock.acquire("client2", 1000).value();
    out.push_back(f("t=1000 ms  lease expired; client2 acquires the lock: token {}", t2));
    const i64 v2 = store.read(t2).value();

    const auto client1_writes = [&] {
        const bool ok = store.write(t1, v1 + 1);
        out.push_back(f("t=1510 ms  client1 wakes up, still 'holds' the lock, writes {} with token {}: {}", v1 + 1, t1,
                        ok ? "ACCEPTED" : f("rejected (token {} < {})", t1, store.max_token)));
        return ok;
    };
    bool ok1, ok2;
    if (new_holder_pauses) {
        out.push_back(f("t=1010 ms  client2 reads {}, then pauses for 600 ms before writing", v2));
        ok1 = client1_writes();
        ok2 = store.write(t2, v2 + 1);
        out.push_back(f("t=1610 ms  client2 writes {} with token {}: {}", v2 + 1, t2, ok2 ? "accepted" : "rejected"));
    } else {
        ok2 = store.write(t2, v2 + 1);
        out.push_back(f("t=1010 ms  client2 reads {}, writes {} with token {}: {}", v2, v2 + 1, t2,
                        ok2 ? "accepted" : "rejected"));
        ok1 = client1_writes();
    }
    const int acked = ok1 + ok2;
    out.push_back(f("           final counter = {}, acknowledged increments = {} -> {}", store.value, acked,
                    store.value != acked ? "one acknowledged update LOST"
                                         : "correct: client1 learns it lost the lock and retries"));
    return out;
}

}  // namespace consensus
