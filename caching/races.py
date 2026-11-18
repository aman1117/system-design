"""
Cache-consistency races, found by brute force: enumerate EVERY interleaving of a few readers
and writers and count the ones that leave the cache permanently stale.

Cache-aside looks innocent:

    read:   v = cache.get(k); if miss: v = db.read(k); cache.set(k, v)
    write:  db.write(k, new); cache.delete(k)

but a reader that read the OLD value from the database can be paused (GC, network) while a
writer updates the database and deletes the key, then wake up and set the old value. The cache
now serves stale data until the TTL expires (forever if there is no TTL). That is the
"stale set" race of the Memcache@Facebook paper (NSDI 2013). Protocols compared here:

  aside            cache-aside, delete on write                       -> stale interleavings
  delete_first     delete the cache key BEFORE writing the database    -> stale interleavings
  set_on_write     writers SET the new value instead of deleting       -> stale with 2 writers
  lease            a miss returns a lease token; delete invalidates it; set needs a valid
                   token (Facebook's fix; also limits herds: one lease per key at a time)
  versioned        values carry the DB row version; delete leaves a versioned tombstone;
                   set is accepted only if its version is newer than what the cache holds

The explorer is exhaustive, so "0 stale interleavings" is a proof for that configuration, not
a sampling result.

Run:
    python caching/races.py               counts for every protocol, plus one bad schedule
"""
from __future__ import annotations

import itertools

PROTOCOLS = ["aside", "delete_first", "set_on_write", "lease", "versioned"]


class Tomb:
    """A versioned delete marker: 'the key was deleted when the DB was at this version'."""

    __slots__ = ("version",)

    def __init__(self, version):
        self.version = version

    def __repr__(self):
        return f"tombstone(v{self.version})"


class World:
    def __init__(self):
        self.db_value, self.db_version = "v0", 0
        self.cache = {}              # "k" -> (value, version) or Tomb
        self.lease = None            # outstanding lease token for "k"
        self.next_token = 1
        self.log = []

    # --- database -----------------------------------------------------------------------
    def db_read(self):
        return self.db_value, self.db_version

    def db_write(self, value):
        self.db_version += 1
        self.db_value = value
        return self.db_version

    # --- cache ----------------------------------------------------------------------------
    def cache_get(self):
        e = self.cache.get("k")
        return None if e is None or isinstance(e, Tomb) else e

    def stale(self) -> bool:
        e = self.cache_get()
        return e is not None and e[0] != self.db_value


# Each protocol returns step lists. A step is f(world, local) -> None; `local` is the
# process's private variables (what it has read so far).

def reader_steps(protocol):
    def get(w, me):
        hit = w.cache_get()
        me["hit"] = hit is not None
        if protocol == "lease" and not me["hit"]:
            if w.lease is None:
                me["token"], w.lease = w.next_token, w.next_token
                w.next_token += 1
            else:
                me["token"] = None          # someone else holds the lease: don't fill
        w.log.append(f"{me['name']}: cache.get -> {'hit' if me['hit'] else 'miss'}"
                     + (f" (lease {me.get('token')})" if protocol == "lease" and not me["hit"]
                        else ""))

    def read_db(w, me):
        if not me["hit"]:
            me["value"], me["version"] = w.db_read()
            w.log.append(f"{me['name']}: db.read -> {me['value']}")

    def fill(w, me):
        if me["hit"]:
            return
        v, ver = me["value"], me["version"]
        if protocol == "lease":
            if me["token"] is not None and w.lease == me["token"]:
                w.cache["k"], w.lease = (v, ver), None          # fill accepted
                w.log.append(f"{me['name']}: cache.set({v}, lease {me['token']}) accepted")
            else:
                w.log.append(f"{me['name']}: cache.set({v}, lease {me['token']}) REJECTED")
            return
        if protocol == "versioned":
            cur = w.cache.get("k")
            cur_ver = cur.version if isinstance(cur, Tomb) else (cur[1] if cur else -1)
            if ver <= cur_ver:
                w.log.append(f"{me['name']}: cache.set({v}, v{ver}) REJECTED (cache has v{cur_ver})")
                return
        w.cache["k"] = (v, ver)
        w.log.append(f"{me['name']}: cache.set({v})")

    return [get, read_db, fill]


def writer_steps(protocol, value):
    def write_db(w, me):
        me["version"] = w.db_write(value)
        w.log.append(f"{me['name']}: db.write({value})")

    def delete(w, me):
        if protocol == "versioned":
            cur = w.cache.get("k")
            cur_ver = cur.version if isinstance(cur, Tomb) else (cur[1] if cur else -1)
            w.cache["k"] = Tomb(max(cur_ver, me.get("version", w.db_version)))
            w.log.append(f"{me['name']}: cache.delete -> {w.cache['k']}")
            return
        w.cache.pop("k", None)
        if protocol == "lease":
            w.lease = None                  # invalidates any outstanding lease
        w.log.append(f"{me['name']}: cache.delete")

    def set_new(w, me):
        w.cache["k"] = (value, me["version"])
        w.log.append(f"{me['name']}: cache.set({value})")

    if protocol == "delete_first":
        return [delete, write_db]
    if protocol == "set_on_write":
        return [write_db, set_new]
    return [write_db, delete]


def processes(protocol, readers, writers):
    procs = [(f"R{i + 1}", reader_steps(protocol)) for i in range(readers)]
    procs += [(f"W{i + 1}", writer_steps(protocol, f"w{i + 1}")) for i in range(writers)]
    return procs


def interleavings(lengths) -> list:
    """Every interleaving of processes with these step counts, as tuples of process indices
    (multiset permutations: (a+b)! / (a! b!) of them for two processes)."""
    remaining = list(lengths)
    total = sum(lengths)
    out = []

    def rec(prefix):
        if len(prefix) == total:
            out.append(tuple(prefix))
            return
        for i, r in enumerate(remaining):
            if r:
                remaining[i] -= 1
                prefix.append(i)
                rec(prefix)
                prefix.pop()
                remaining[i] += 1

    rec([])
    return out


def run(protocol, readers, writers, schedule):
    w = World()
    procs = processes(protocol, readers, writers)
    locals_ = [{"name": name} for name, _ in procs]
    pcs = [0] * len(procs)
    for p in schedule:
        procs[p][1][pcs[p]](w, locals_[p])
        pcs[p] += 1
    return w


def explore(protocol, readers=1, writers=1) -> dict:
    """Run every interleaving; return counts and the first schedule that ends stale."""
    procs = processes(protocol, readers, writers)
    total = stale = 0
    example = None
    for sched in interleavings([len(steps) for _, steps in procs]):
        w = run(protocol, readers, writers, sched)
        total += 1
        if w.stale():
            stale += 1
            if example is None:
                example = w.log + [f"=> cache {w.cache_get()[0]}, db {w.db_value}: STALE"]
    return {"protocol": protocol, "readers": readers, "writers": writers,
            "interleavings": total, "stale": stale, "example": example}


CONFIGS = [(1, 1), (2, 1), (1, 2), (2, 2)]


def main():
    print("Exhaustive interleavings: how many leave the cache permanently stale?\n")
    print(f"  {'protocol':14s}" + "".join(f"{f'{r}R+{w}W':>16s}" for r, w in CONFIGS))
    for proto in PROTOCOLS:
        cells = []
        for r, wr in CONFIGS:
            res = explore(proto, r, wr)
            cells.append(f"{res['stale']:>6,d} / {res['interleavings']:<7,d}")
        print(f"  {proto:14s}" + "".join(f"{c:>16s}" for c in cells))
    print("\nA bad schedule for plain cache-aside (1 reader, 1 writer):")
    for line in explore("aside", 1, 1)["example"]:
        print("   ", line)
    print("\nThe same schedule with leases:")
    sched = (0, 0, 1, 1, 0)
    for line in run("lease", 1, 1, sched).log:
        print("   ", line)


if __name__ == "__main__":
    main()
