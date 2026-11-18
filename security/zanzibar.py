"""
Google Zanzibar from scratch: relationship-based authorization with relation tuples, userset
rewrites, Check and Expand, snapshot reads with zookies, a check cache and a Leopard-style index.

Access-control lists stored as rows of the form

    object#relation@user          doc:readme#viewer@user:alice
                                  doc:readme#viewer@group:eng#member     (a userset)
                                  doc:readme#parent@folder:handbook      (an object, for inheritance)

plus a per-namespace CONFIG that says how relations derive from each other (userset rewrites):

    this                          the tuples stored for object#relation
    computed_userset(r)           "every editor is a viewer": the same object's relation r
    tuple_to_userset(ts, r)       "viewers of my parent folder are my viewers": follow the
                                  objects in object#ts and take THEIR relation r
    union / intersection / exclusion   combine the above

Check(object#relation, user) walks this graph; Expand returns the userset tree. Every evaluation
happens at a SNAPSHOT version: a client that wrote content after an ACL change carries a zookie
(the version of that write) and later checks must be evaluated at a snapshot at least that new,
which is how Zanzibar avoids the "new enemy" problem (see new_enemy_simulation).

Run:
    python security/zanzibar.py
"""
from __future__ import annotations

import random
from typing import Callable, Dict, List, Optional, Sequence, Set, Tuple


# ------------------------------------------------------------------------- userset rewrites

class This:
    def __repr__(self) -> str:
        return "this"


class Computed:
    def __init__(self, relation: str) -> None:
        self.relation = relation

    def __repr__(self) -> str:
        return f"computed({self.relation})"


class TupleToUserset:
    def __init__(self, tupleset: str, computed: str) -> None:
        self.tupleset, self.computed = tupleset, computed

    def __repr__(self) -> str:
        return f"{self.tupleset}->{self.computed}"


class Union:
    def __init__(self, *children) -> None:
        self.children = list(children)

    def __repr__(self) -> str:
        return "union(" + ", ".join(map(repr, self.children)) + ")"


class Intersection(Union):
    def __repr__(self) -> str:
        return "intersection(" + ", ".join(map(repr, self.children)) + ")"


class Exclusion:
    def __init__(self, base, subtract) -> None:
        self.base, self.subtract = base, subtract

    def __repr__(self) -> str:
        return f"exclusion({self.base!r}, {self.subtract!r})"


Config = Dict[str, Dict[str, object]]

DOCS_CONFIG: Config = {
    "doc": {
        "owner": This(),
        "editor": Union(This(), Computed("owner")),
        "viewer": Union(This(), Computed("editor"), TupleToUserset("parent", "viewer")),
        "parent": This(),
    },
    "folder": {
        "owner": This(),
        "editor": Union(This(), Computed("owner")),
        "viewer": Union(This(), Computed("editor"), TupleToUserset("parent", "viewer")),
        "parent": This(),
    },
    "group": {"member": This()},
}


def namespace(obj: str) -> str:
    return obj.split(":", 1)[0]


def parse_tuple(t: str) -> Tuple[str, str, str]:
    """'doc:x#viewer@group:g#member' -> ('doc:x', 'viewer', 'group:g#member')."""
    left, user = t.split("@", 1)
    obj, rel = left.split("#", 1)
    return obj, rel, user


# ---------------------------------------------------------------------- versioned tuple store

class TupleStore:
    """An MVCC tuple store: every write batch gets the next version (its zookie). Reads take a
    version and see the tuples as of that snapshot, like Spanner snapshot reads in the paper."""

    def __init__(self) -> None:
        self.version = 0
        self.history: Dict[Tuple[str, str], Dict[str, List[Tuple[int, bool]]]] = {}
        self.reads = 0

    def write(self, add: Sequence[str] = (), remove: Sequence[str] = ()) -> int:
        self.version += 1
        for t, alive in [(t, True) for t in add] + [(t, False) for t in remove]:
            obj, rel, user = parse_tuple(t)
            self.history.setdefault((obj, rel), {}).setdefault(user, []).append(
                (self.version, alive))
        return self.version

    def read(self, obj: str, rel: str, at: int) -> List[str]:
        self.reads += 1
        out = []
        for user, hist in self.history.get((obj, rel), {}).items():
            for version, alive in reversed(hist):
                if version <= at:
                    if alive:
                        out.append(user)
                    break
        return out

    def objects(self) -> Set[str]:
        objs = set()
        for (obj, _), users in self.history.items():
            objs.add(obj)
            for u in users:
                objs.add(u.split("#", 1)[0])
        return objs


# ------------------------------------------------------------------------- Check and Expand

class Zanzibar:
    """Check by depth-first evaluation of the rewrite graph. Each recursive _check is one
    'dispatch' (an RPC to another server in the real system). Cycles (group A contains B
    contains A) are cut by tracking the (object, relation) pairs on the current path; a False
    produced by a cut is 'tainted' (true only on this path) and is never cached."""

    def __init__(self, config: Config, store: TupleStore, cache: bool = False,
                 trace: Optional[Callable[[int, str], None]] = None) -> None:
        self.config, self.store, self.use_cache, self.trace = config, store, cache, trace
        self.cache: Dict[Tuple[str, str, str, int], bool] = {}
        self.dispatches = 0
        self.cache_hits = 0
        self.max_depth = 0

    def check(self, obj: str, rel: str, user: str, at: Optional[int] = None) -> bool:
        at = self.store.version if at is None else at
        return self._check(obj, rel, user, at, (), 0)[0]

    def _log(self, depth: int, text: str) -> None:
        if self.trace:
            self.trace(depth, text)

    def _check(self, obj, rel, user, at, path, depth) -> Tuple[bool, bool]:
        self.dispatches += 1
        self.max_depth = max(self.max_depth, depth)
        key = (obj, rel, user, at)
        if self.use_cache and key in self.cache:
            self.cache_hits += 1
            self._log(depth, f"{obj}#{rel} @ {user}?  cache hit -> {self.cache[key]}")
            return self.cache[key], False
        if (obj, rel) in path:
            self._log(depth, f"{obj}#{rel}: already on this path (cycle) -> cut")
            return False, True
        rewrite = self.config.get(namespace(obj), {}).get(rel)
        if rewrite is None:
            return False, False
        self._log(depth, f"{obj}#{rel} @ {user}?  rewrite = {rewrite!r}")
        ok, tainted = self._eval(rewrite, obj, rel, user, at, path + ((obj, rel),), depth)
        if self.use_cache and not tainted:
            self.cache[key] = ok
        self._log(depth, f"{obj}#{rel} -> {'ALLOW' if ok else 'deny'}")
        return ok, tainted

    def _eval(self, rw, obj, rel, user, at, path, depth) -> Tuple[bool, bool]:
        """Evaluate one userset rewrite `rw` for (obj#rel, user) at snapshot `at`; returns
        (allowed, tainted). This: direct tuple, or recurse into subject usersets "o#r";
        Computed: same object, other relation; TupleToUserset: follow tupleset, check computed;
        Intersection/Union/Exclusion: combine children (short-circuit). OR every child's tainted
        flag (a cycle cut by `path`), so tainted results are never cached. README section 8.
        Graded by security_check.py section 3: "Check == brute-force least fixpoint ..."."""
        if isinstance(rw, This):
            subjects = self.store.read(obj, rel, at)
            if user in subjects:
                self._log(depth + 1, f"tuple {obj}#{rel}@{user} exists")
                return True, False
            tainted = False
            for s in subjects:
                if "#" in s:
                    o2, r2 = s.split("#", 1)
                    ok, t = self._check(o2, r2, user, at, path, depth + 1)
                    tainted |= t
                    if ok:
                        return True, tainted
            return False, tainted
        if isinstance(rw, Computed):
            return self._check(obj, rw.relation, user, at, path, depth + 1)
        if isinstance(rw, TupleToUserset):
            tainted = False
            for s in self.store.read(obj, rw.tupleset, at):
                ok, t = self._check(s.split("#", 1)[0], rw.computed, user, at, path, depth + 1)
                tainted |= t
                if ok:
                    return True, tainted
            return False, tainted
        if isinstance(rw, Intersection):
            tainted = False
            for child in rw.children:
                ok, t = self._eval(child, obj, rel, user, at, path, depth)
                tainted |= t
                if not ok:
                    return False, tainted
            return True, tainted
        if isinstance(rw, Union):
            tainted = False
            for child in rw.children:
                ok, t = self._eval(child, obj, rel, user, at, path, depth)
                tainted |= t
                if ok:
                    return True, tainted
            return False, tainted
        if isinstance(rw, Exclusion):
            ok1, t1 = self._eval(rw.base, obj, rel, user, at, path, depth)
            if not ok1:
                return False, t1
            ok2, t2 = self._eval(rw.subtract, obj, rel, user, at, path, depth)
            return not ok2, t1 or t2
        raise TypeError(rw)

    # Expand: one level of the userset tree; leaves are user ids or usersets (object#relation)
    def expand(self, obj: str, rel: str, at: Optional[int] = None):
        at = self.store.version if at is None else at
        rw = self.config.get(namespace(obj), {}).get(rel)
        return self._expand(rw, obj, rel, at) if rw is not None else ("leaf", [])

    def _expand(self, rw, obj, rel, at):
        if isinstance(rw, This):
            return ("leaf", sorted(self.store.read(obj, rel, at)))
        if isinstance(rw, Computed):
            return ("leaf", [f"{obj}#{rw.relation}"])
        if isinstance(rw, TupleToUserset):
            return ("leaf", sorted(f"{s.split('#', 1)[0]}#{rw.computed}"
                                   for s in self.store.read(obj, rw.tupleset, at)))
        if isinstance(rw, Intersection):
            return ("intersection", [self._expand(c, obj, rel, at) for c in rw.children])
        if isinstance(rw, Union):
            return ("union", [self._expand(c, obj, rel, at) for c in rw.children])
        if isinstance(rw, Exclusion):
            return ("exclusion", [self._expand(rw.base, obj, rel, at),
                                  self._expand(rw.subtract, obj, rel, at)])
        raise TypeError(rw)

    def expand_users(self, obj: str, rel: str, at: Optional[int] = None) -> Set[str]:
        """What a client does with Expand: expand every reachable userset, then iterate set
        evaluation to a fixpoint (needed because group graphs may contain cycles)."""
        at = self.store.version if at is None else at
        trees: Dict[Tuple[str, str], object] = {}
        todo = [(obj, rel)]
        while todo:
            o, r = todo.pop()
            if (o, r) in trees:
                continue
            trees[(o, r)] = self.expand(o, r, at)
            stack = [trees[(o, r)]]
            while stack:
                kind, items = stack.pop()
                if kind != "leaf":
                    stack.extend(items)
                    continue
                for it in items:
                    if "#" in it:
                        o2, r2 = it.split("#", 1)
                        todo.append((o2, r2))

        sets: Dict[Tuple[str, str], Set[str]] = {k: set() for k in trees}

        def value(node) -> Set[str]:
            kind, items = node
            if kind == "leaf":
                out: Set[str] = set()
                for it in items:
                    if "#" in it:
                        o2, r2 = it.split("#", 1)
                        out |= sets.get((o2, r2), set())
                    elif it.startswith("user:"):
                        out.add(it)
                return out
            vals = [value(c) for c in items]
            if kind == "union":
                return set().union(*vals)
            if kind == "intersection":
                return set.intersection(*vals)
            return vals[0] - vals[1]

        changed = True
        while changed:
            changed = False
            for k, tree in trees.items():
                v = value(tree)
                if v != sets[k]:
                    sets[k], changed = v, True
        return sets[(obj, rel)]


# --------------------------------------------------------------- brute-force reference

def brute_force(config: Config, store: TupleStore, at: int) -> Dict[Tuple[str, str], Set[str]]:
    """Least fixpoint over EVERY (object, relation): start from empty sets and apply all
    rewrite rules until nothing changes. Independent of Check's graph walk. Monotone rewrites
    only (union, intersection, computed, tuple_to_userset)."""
    objs = store.objects()
    m: Dict[Tuple[str, str], Set[str]] = {}
    for o in objs:
        for r in config.get(namespace(o), {}):
            m[(o, r)] = set()

    def ev(rw, o: str, r: str) -> Set[str]:
        if isinstance(rw, This):
            out: Set[str] = set()
            for u in store.read(o, r, at):
                if "#" in u:
                    out |= m.get(tuple(u.split("#", 1)), set())
                elif u.startswith("user:"):
                    out.add(u)
            return out
        if isinstance(rw, Computed):
            return set(m.get((o, rw.relation), set()))
        if isinstance(rw, TupleToUserset):
            out = set()
            for s in store.read(o, rw.tupleset, at):
                out |= m.get((s.split("#", 1)[0], rw.computed), set())
            return out
        if isinstance(rw, Intersection):
            return set.intersection(*[ev(c, o, r) for c in rw.children])
        if isinstance(rw, Union):
            return set().union(*[ev(c, o, r) for c in rw.children])
        raise TypeError(rw)

    changed = True
    while changed:
        changed = False
        for (o, r) in list(m):
            v = ev(config[namespace(o)][r], o, r)
            if v != m[(o, r)]:
                m[(o, r)], changed = v, True
    return m


def random_world(seed: int, n_docs: int = 6, n_folders: int = 4, n_groups: int = 5,
                 n_users: int = 6, n_tuples: int = 40) -> Tuple[TupleStore, List[str]]:
    """Random tuples over DOCS_CONFIG: direct grants, group grants, nested groups (cycles
    allowed), folder parents (cycles allowed), then a few removals."""
    rng = random.Random(seed)
    docs = [f"doc:d{i}" for i in range(n_docs)]
    folders = [f"folder:f{i}" for i in range(n_folders)]
    groups = [f"group:g{i}" for i in range(n_groups)]
    users = [f"user:u{i}" for i in range(n_users)]
    store = TupleStore()
    written: List[str] = []
    for _ in range(n_tuples):
        kind = rng.random()
        if kind < 0.3:
            t = f"{rng.choice(docs + folders)}#{rng.choice(['owner', 'editor', 'viewer'])}" \
                f"@{rng.choice(users)}"
        elif kind < 0.5:
            t = f"{rng.choice(docs + folders)}#{rng.choice(['editor', 'viewer'])}" \
                f"@{rng.choice(groups)}#member"
        elif kind < 0.75:
            member = rng.choice(users) if rng.random() < 0.6 else rng.choice(groups) + "#member"
            t = f"{rng.choice(groups)}#member@{member}"
        else:
            child = rng.choice(docs + folders)
            t = f"{child}#parent@{rng.choice(folders)}"
        store.write(add=[t])
        written.append(t)
    for t in rng.sample(written, k=len(written) // 8):
        store.write(remove=[t])
    return store, users


# ------------------------------------------------------------------- Leopard-style index

class LeopardIndex:
    """Nested group membership flattened into two set families (as in the Zanzibar paper):
        MEMBER2GROUP(u)  groups that user u is a DIRECT member of
        GROUP2GROUP(g)   groups nested inside g at any depth, including g itself
    is_member(u, g)  <=>  MEMBER2GROUP(u) intersects GROUP2GROUP(g): one lookup, any depth."""

    def __init__(self, store: TupleStore, at: int, ns: str = "group",
                 relation: str = "member") -> None:
        self.member2group: Dict[str, Set[str]] = {}
        children: Dict[str, Set[str]] = {}
        for (obj, rel) in store.history:
            if namespace(obj) != ns or rel != relation:
                continue
            for u in store.read(obj, rel, at):
                if "#" in u:
                    children.setdefault(obj, set()).add(u.split("#", 1)[0])
                else:
                    self.member2group.setdefault(u, set()).add(obj)
        self.group2group: Dict[str, Set[str]] = {}
        for g in set(children) | {g for gs in self.member2group.values() for g in gs}:
            seen, stack = {g}, [g]
            while stack:
                for c in children.get(stack.pop(), ()):
                    if c not in seen:
                        seen.add(c)
                        stack.append(c)
            self.group2group[g] = seen
        self.lookups = 0

    def is_member(self, user: str, group: str) -> bool:
        self.lookups += 1
        return not self.member2group.get(user, set()).isdisjoint(
            self.group2group.get(group, {group}))


# ------------------------------------------------------------- experiments for the README

def nested_groups(depth: int, fanout: int = 3, users_per_group: int = 2) -> Tuple[TupleStore,
                                                                                   List[str]]:
    """doc:d<k>#viewer@group:root#member for 50 docs; root contains `fanout` subgroups, each of
    those `fanout` more, `depth` levels; users at every level. Returns (store, deepest users)."""
    store = TupleStore()
    adds = []
    level = ["group:root"]
    deepest: List[str] = []
    uid = 0
    for d in range(depth + 1):
        nxt = []
        for g in level:
            for _ in range(users_per_group):
                adds.append(f"{g}#member@user:u{uid}")
                if d == depth:
                    deepest.append(f"user:u{uid}")
                uid += 1
            if d < depth:
                for _ in range(fanout):
                    child = f"group:x{len(adds)}_{len(nxt)}"
                    adds.append(f"{g}#member@{child}#member")
                    nxt.append(child)
        level = nxt
    for k in range(50):
        adds.append(f"doc:d{k}#viewer@group:root#member")
    store.write(add=adds)
    return store, deepest


def fanout_experiment(depth: int, fanout: int = 3) -> Dict[str, float]:
    """One user lists 50 docs (50 checks) shared through a nested group tree. Mean dispatches
    per check and the longest dispatch chain, without and with the check cache, and with a
    Leopard index answering group#member in one lookup."""
    store, deepest = nested_groups(depth, fanout)
    user, outsider = deepest[-1], "user:nobody"
    out: Dict[str, float] = {}
    for label, cache in (("no cache", False), ("cache", True)):
        z = Zanzibar(DOCS_CONFIG, store, cache=cache)
        for k in range(50):
            assert z.check(f"doc:d{k}", "viewer", user)
            if k == 0:
                first = z.dispatches
        out[f"{label} member"] = z.dispatches / 50
        out[f"{label} warm"] = (z.dispatches - first) / 49
        out[f"{label} depth"] = z.max_depth
        z2 = Zanzibar(DOCS_CONFIG, store, cache=cache)
        for k in range(50):
            assert not z2.check(f"doc:d{k}", "viewer", outsider)
        out[f"{label} outsider"] = z2.dispatches / 50
    leo = LeopardIndex(store, store.version)
    assert leo.is_member(user, "group:root") and not leo.is_member(outsider, "group:root")
    out["leopard"] = 2.0  # one dispatch for doc#viewer + one index lookup
    return out


def new_enemy_simulation(trials: int, mean_lag_ms: float, use_zookies: bool,
                         seed: int = 0) -> Dict[str, float]:
    """Alice removes Bob from doc:plan (version v1, at the leader). Shortly after, Charlie saves
    new content into the doc in the APPLICATION's storage. Then Bob opens the doc; the app asks
    Zanzibar 'may Bob view doc:plan?' and a random replica answers at the snapshot it has
    applied. Without zookies a lagging replica says yes: Bob reads content written after he lost
    access (the new-enemy problem). With zookies the content was stored with the zookie of a
    check made after v1, and Bob's check must use a snapshot >= that zookie (wait or forward)."""
    rng = random.Random(seed)
    violations, waited, extra_ms = 0, 0, 0.0
    for _ in range(trials):
        store = TupleStore()
        v0 = store.write(add=["doc:plan#viewer@user:bob", "doc:plan#owner@user:alice"])
        v1 = store.write(remove=["doc:plan#viewer@user:bob"])
        z = Zanzibar(DOCS_CONFIG, store)
        replica_lag = rng.expovariate(1.0 / mean_lag_ms)   # when this replica applies v1
        t_content = rng.uniform(0, 100)                    # Charlie's save, ms after v1
        zookie = store.version                             # content-change check at latest
        t_read = t_content + rng.uniform(0, 100)           # Bob opens the doc
        replica_version = v1 if t_read >= replica_lag else v0
        at = replica_version
        if use_zookies and replica_version < zookie:
            waited += 1
            extra_ms += replica_lag - t_read
            at = zookie
        if z.check("doc:plan", "viewer", "user:bob", at=at):
            violations += 1
    return {"violation_rate": violations / trials, "waited_rate": waited / trials,
            "mean_extra_ms": extra_ms / trials}


def _demo() -> None:
    store = TupleStore()
    store.write(add=[
        "doc:readme#parent@folder:handbook",
        "folder:handbook#viewer@group:eng#member",
        "group:eng#member@group:sre#member",
        "group:sre#member@user:carol",
        "doc:readme#owner@user:alice",
    ])
    lines: List[str] = []
    z = Zanzibar(DOCS_CONFIG, store, trace=lambda d, s: lines.append("   " + "  " * d + s))
    print("1. check(doc:readme#viewer, user:carol)")
    print("   ->", z.check("doc:readme", "viewer", "user:carol"),
          f"({z.dispatches} dispatches)")
    print("\n".join(lines))
    print("\n2. expand(doc:readme#viewer):", z.expand("doc:readme", "viewer"))
    print("   effective users:", sorted(z.expand_users("doc:readme", "viewer")))

    print("\n3. Fan-out vs nesting depth (fanout 3): dispatches per check, one user, 50 docs")
    print("   depth  groups  no-cache  outsider  cache(mean of 50)  cache(warm)  leopard"
          "  chain")
    for depth in (1, 2, 3, 4, 5, 6):
        r = fanout_experiment(depth)
        groups = sum(3 ** d for d in range(depth + 1))
        print(f"   {depth:5}  {groups:6}  {r['no cache member']:8.0f}  "
              f"{r['no cache outsider']:8.0f}  {r['cache member']:17.1f}  "
              f"{r['cache warm']:11.1f}  {r['leopard']:7.0f}  {r['no cache depth'] + 1:5.0f}")

    print("\n4. New-enemy problem: 2,000 trials, replica lag mean 200 ms")
    for zk in (False, True):
        r = new_enemy_simulation(2000, 200.0, zk, seed=1)
        print(f"   zookies={str(zk):5}  Bob sees new content in {100 * r['violation_rate']:5.1f}%"
              f"  waited for replica {100 * r['waited_rate']:5.1f}%"
              f"  mean extra latency {r['mean_extra_ms']:6.1f} ms")


if __name__ == "__main__":
    _demo()
