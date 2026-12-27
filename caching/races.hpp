#pragma once
/// @file
/// Cache-consistency races, found by brute force: enumerate EVERY interleaving of a few readers and
/// writers and count the ones that leave the cache permanently stale.
///
/// Cache-aside looks innocent:
///
///     read:   v = cache.get(k); if miss: v = db.read(k); cache.set(k, v)
///     write:  db.write(k, new); cache.delete(k)
///
/// but a reader that read the OLD value from the database can be paused (garbage collection, network)
/// while a writer updates the database and deletes the key, then wake up and set the old value. The
/// cache now serves stale data until the TTL expires (forever if there is no TTL). That is the "stale
/// set" race of the Memcache@Facebook paper (NSDI 2013). Protocols compared here:
///
///   aside            cache-aside, delete on write                       -> stale interleavings
///   delete_first     delete the cache key BEFORE writing the database   -> stale interleavings
///   set_on_write     writers SET the new value instead of deleting      -> stale, worst with 2 writers
///   lease            a miss returns a lease token; delete invalidates it; set needs a valid token
///                    (Facebook's fix; also limits herds: one lease per key at a time)
///   versioned        values carry the DB row version; delete leaves a versioned tombstone; set is
///                    accepted only if its version is newer than what the cache holds
///
/// The explorer is exhaustive, so "0 stale interleavings" is a proof for that configuration, not a
/// sampling result.
///
///     ./run caching/races             counts for every protocol, plus one bad schedule

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"

namespace caching {

using namespace lab;

enum class Protocol { Aside, DeleteFirst, SetOnWrite, Lease, Versioned };
inline const std::vector<Protocol> PROTOCOLS = {Protocol::Aside, Protocol::DeleteFirst, Protocol::SetOnWrite,
                                                Protocol::Lease, Protocol::Versioned};
inline std::string to_string(Protocol p) {
    static const std::vector<std::string> names = {"aside", "delete_first", "set_on_write", "lease", "versioned"};
    return names[static_cast<std::size_t>(p)];
}

/// Everything the processes share: one database row, the cache entry of its key, and a log.
struct World {
    struct Entry {
        std::string value;
        int version = 0;         ///< of the database row it came from
        bool tombstone = false;  ///< versioned deletes: "deleted when the database was at this version"
    };

    std::string db_value = "v0";
    int db_version = 0;
    std::optional<Entry> cached;
    std::optional<int> lease;  ///< the outstanding lease token
    int next_token = 1;
    std::vector<std::string> log;

    int db_write(const std::string& value) {
        db_value = value;
        return ++db_version;
    }
    /// A tombstone counts as a miss.
    std::optional<Entry> cache_get() const { return cached && !cached->tombstone ? cached : std::nullopt; }
    /// The newest version the cache has heard of (-1: none).
    int cached_version() const { return cached ? cached->version : -1; }
    bool stale() const {
        const auto e = cache_get();
        return e && e->value != db_value;
    }
};

/// The private variables of one process: what it has read so far. Nobody else can see them.
struct Local {
    std::string name;
    bool hit = false;
    std::string value = "";
    int version = 0;
    std::optional<int> token = {};
};
/// One atomic action. Between two steps of a process, any other process may run.
using Step = std::function<void(World&, Local&)>;

/// A read: get; on a miss read the database and fill the cache.
inline std::vector<Step> reader_steps(Protocol protocol) {
    const auto get = [protocol](World& w, Local& me) {
        me.hit = w.cache_get().has_value();
        std::string note;
        if (protocol == Protocol::Lease && !me.hit) {
            if (!w.lease) me.token = w.lease = w.next_token++;
            // else somebody else holds the lease: this reader may use the database but not fill the cache
            note = me.token ? f(" (lease {})", *me.token) : " (no lease)";
        }
        w.log.push_back(f("{}: cache.get -> {}{}", me.name, me.hit ? "hit" : "miss", note));
    };
    const auto read_db = [](World& w, Local& me) {
        if (me.hit) return;
        me.value = w.db_value;
        me.version = w.db_version;
        w.log.push_back(f("{}: db.read -> {}", me.name, me.value));
    };
    const auto fill = [protocol](World& w, Local& me) {
        if (me.hit) return;
        if (protocol == Protocol::Lease) {
            const bool valid = me.token && w.lease == me.token;
            if (valid) {
                w.cached = {me.value, me.version};
                w.lease.reset();
            }  // else a delete intervened: the value may be old, so the cache refuses it
            const std::string token = me.token ? f("lease {}", *me.token) : "no lease";
            w.log.push_back(f("{}: cache.set({}, {}) {}", me.name, me.value, token, valid ? "accepted" : "REJECTED"));
            return;
        }
        if (protocol == Protocol::Versioned && me.version <= w.cached_version()) {
            w.log.push_back(f("{}: cache.set({}, v{}) REJECTED (cache has v{})", me.name, me.value, me.version,
                              w.cached_version()));
            return;
        }
        w.cached = {me.value, me.version};
        w.log.push_back(f("{}: cache.set({})", me.name, me.value));
    };
    return {get, read_db, fill};
}

/// A write of `value`: change the database, then tell the cache (or the other way round).
inline std::vector<Step> writer_steps(Protocol protocol, const std::string& value) {
    const auto write_db = [value](World& w, Local& me) {
        me.version = w.db_write(value);
        w.log.push_back(f("{}: db.write({})", me.name, value));
    };
    const auto remove = [protocol](World& w, Local& me) {
        if (protocol == Protocol::Versioned) {
            w.cached = {"", std::max(w.cached_version(), me.version), true};
            w.log.push_back(f("{}: cache.delete -> tombstone(v{})", me.name, w.cached->version));
            return;
        }
        w.cached.reset();
        if (protocol == Protocol::Lease) w.lease.reset();  // invalidates any outstanding lease
        w.log.push_back(f("{}: cache.delete", me.name));
    };
    const auto set_new = [value](World& w, Local& me) {
        w.cached = {value, me.version};
        w.log.push_back(f("{}: cache.set({})", me.name, value));
    };
    if (protocol == Protocol::DeleteFirst) return {remove, write_db};
    if (protocol == Protocol::SetOnWrite) return {write_db, set_new};
    return {write_db, remove};
}

/// Which process takes the next step, step by step. Processes 0, 1, ... are first the readers, then
/// the writers.
using Schedule = std::vector<std::size_t>;

/// Every interleaving of processes with these step counts. For a reader of 3 steps and a writer of 2
/// they are the distinct orderings of 0 0 0 1 1: 5! / (3! 2!) = 10 of them.
inline std::vector<Schedule> interleavings(const std::vector<std::size_t>& steps) {
    Schedule s;
    for (std::size_t p = 0; p < steps.size(); ++p) s.insert(s.end(), steps[p], p);
    std::vector<Schedule> out;
    do out.push_back(s);
    while (std::next_permutation(s.begin(), s.end()));
    return out;
}

struct Process {
    Local local;
    std::vector<Step> steps;
};
inline std::vector<Process> processes(Protocol protocol, int readers, int writers) {
    std::vector<Process> out;
    for (int i = 1; i <= readers; ++i) out.push_back({{.name = f("R{}", i)}, reader_steps(protocol)});
    for (int i = 1; i <= writers; ++i) out.push_back({{.name = f("W{}", i)}, writer_steps(protocol, f("w{}", i))});
    return out;
}

/// Run one interleaving from the start; returns the world it leaves behind.
inline World run_schedule(Protocol protocol, int readers, int writers, const Schedule& schedule) {
    World w;
    std::vector<Process> procs = processes(protocol, readers, writers);
    std::vector<std::size_t> next_step(procs.size(), 0);
    for (const std::size_t p : schedule) procs[p].steps[next_step[p]++](w, procs[p].local);
    return w;
}

struct Exploration {
    int readers, writers;
    i64 interleavings = 0, stale = 0;
    std::vector<std::string> example = {};  ///< the log of the first schedule that ends stale
};
inline Exploration explore(Protocol protocol, int readers = 1, int writers = 1) {
    Exploration e{readers, writers};
    std::vector<std::size_t> steps;
    for (const Process& p : processes(protocol, readers, writers)) steps.push_back(p.steps.size());
    for (const Schedule& schedule : interleavings(steps)) {
        const World w = run_schedule(protocol, readers, writers, schedule);
        ++e.interleavings;
        if (!w.stale()) continue;
        if (e.stale++ == 0) {
            e.example = w.log;
            e.example.push_back(f("=> cache {}, db {}: STALE", w.cached->value, w.db_value));
        }
    }
    return e;
}

/// The numbers of readers and writers that are explored.
inline const std::vector<std::pair<int, int>> CONFIGS = {{1, 1}, {2, 1}, {1, 2}, {2, 2}};

}  // namespace caching
