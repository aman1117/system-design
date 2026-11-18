"""
GraphQL's N+1 problem from scratch: a tiny executor, a DataLoader that batches, and a query
cost limit that refuses to run a query that would read a million rows.

The key idea: a GraphQL server resolves a query field by field. Resolve `users(first: 20)
{ posts(first: 5) { comments(first: 3) { author { name } } } }` naively and every user issues
its own posts query, every post its own comments query, every comment its own author query:

    up to 1 + 20 + 100 + 300 = 421 database queries for one HTTP request

A DataLoader collects every key requested at one level of the tree and issues ONE batched
query per field (`WHERE author_id IN (...)`), deduplicating and caching keys for the request:

    1 + 1 + 1 + 1 = 4 queries (one per level), whatever the page sizes

A batched `WHERE fk IN (...)` cannot apply `first: 5` per parent, so it reads every child and
slices in memory; `execute_batched(..., per_key_limit=True)` pushes the limit into the query per
key (ROW_NUMBER() OVER (PARTITION BY fk ORDER BY id) <= 5, or a LATERAL ... LIMIT 5 join).

Batching fixes the database side; it does not stop a client from asking for an exponential
amount of data. So public GraphQL APIs compute a cost BEFORE executing: every connection must
carry `first`, and the worst-case node count must stay under a limit. GitHub documents such a
node limit (`first`/`last` in 1..100, at most 500,000 nodes per call) and counts only
connections: the sum over connections of the product of `first` along the path (`max_nodes`).
`max_objects` also counts single-object fields such as `author`, i.e. everything the server may
have to load.

Run:
    python api_design/graphql_n1.py
"""
from __future__ import annotations

import random
from typing import Dict, List, Sequence, Tuple

# relation field -> (child table, foreign key in child, parent key, is_list)
RELATIONS = {
    "posts": ("posts", "author_id", "id", True),
    "comments": ("comments", "post_id", "id", True),
    "author": ("users", "id", "author_id", False),
}

QUERY = {"users": {"args": {"first": 20}, "fields": {
    "name": {},
    "posts": {"args": {"first": 5}, "fields": {
        "title": {},
        "comments": {"args": {"first": 3}, "fields": {
            "body": {},
            "author": {"fields": {"name": {}}}}}}}}}}


class DB:
    """Rows in dicts, plus counters: every call to `select` is one round trip to the database."""

    def __init__(self, seed: int = 0, n_users: int = 500):
        rng = random.Random(seed)
        self.tables: Dict[str, List[Dict]] = {"users": [], "posts": [], "comments": []}
        for u in range(n_users):
            self.tables["users"].append({"id": u, "name": f"user{u}"})
        pid = cid = 0
        for u in range(n_users):
            for _ in range(rng.randrange(0, 9)):
                self.tables["posts"].append({"id": pid, "author_id": u, "title": f"post{pid}"})
                for _ in range(rng.randrange(0, 6)):
                    self.tables["comments"].append({"id": cid, "post_id": pid,
                                                    "author_id": rng.randrange(n_users),
                                                    "body": f"comment{cid}"})
                    cid += 1
                pid += 1
        self.index = {(t, col): {} for t in self.tables for col in ("id", "author_id", "post_id")}
        for t, rows in self.tables.items():
            for r in rows:
                for col in ("id", "author_id", "post_id"):
                    if col in r:
                        self.index[(t, col)].setdefault(r[col], []).append(r)
        self.queries = 0
        self.rows = 0

    def select(self, table: str, column: str, values: Sequence,
               limit_per_key: int = None) -> List[Dict]:
        """SELECT * FROM table WHERE column IN (values) ORDER BY id. With limit_per_key = k, only
        the first k rows (by id) of EACH value are read, as SQL does with
        ROW_NUMBER() OVER (PARTITION BY column ORDER BY id) <= k or a LATERAL ... LIMIT k join."""
        self.queries += 1
        out = []
        for v in values:
            rows = sorted(self.index[(table, column)].get(v, []), key=lambda r: r["id"])
            out.extend(rows if limit_per_key is None else rows[:limit_per_key])
        out.sort(key=lambda r: r["id"])
        self.rows += len(out)
        return out

    def first_users(self, n: int) -> List[Dict]:
        self.queries += 1
        self.rows += n
        return self.tables["users"][:n]


# ------------------------------------------------------------------------- naive executor

def execute_naive(db: DB, query: Dict) -> Dict:
    """Depth-first: each object resolves its own relations with its own query."""
    root = query["users"]
    users = db.first_users(root["args"]["first"])
    return {"users": [_resolve_naive(db, u, root["fields"]) for u in users]}


def _resolve_naive(db: DB, obj: Dict, fields: Dict) -> Dict:
    out = {}
    for name, sel in fields.items():
        if name not in RELATIONS:
            out[name] = obj[name]
            continue
        table, fk, pk, is_list = RELATIONS[name]
        rows = db.select(table, fk, [obj[pk]])
        if is_list:
            rows = rows[:sel.get("args", {}).get("first", len(rows))]
            out[name] = [_resolve_naive(db, r, sel["fields"]) for r in rows]
        else:
            out[name] = _resolve_naive(db, rows[0], sel["fields"]) if rows else None
    return out


# -------------------------------------------------------------------- batched (DataLoader)

class DataLoader:
    """Per-request batching + caching for one relation. `load_many(keys)` issues one query for
    all keys not already cached (Facebook's DataLoader does this per event-loop tick)."""

    def __init__(self, db: DB, table: str, column: str, limit_per_key: int = None):
        self.db, self.table, self.column = db, table, column
        self.limit_per_key = limit_per_key
        self.cache: Dict = {}

    def load_many(self, keys: Sequence) -> Dict:
        missing = sorted({k for k in keys if k not in self.cache})
        if missing:
            for k in missing:
                self.cache[k] = []
            for row in self.db.select(self.table, self.column, missing, self.limit_per_key):
                self.cache[row[self.column]].append(row)
        return {k: self.cache[k] for k in keys}


def execute_batched(db: DB, query: Dict, per_key_limit: bool = False) -> Dict:
    """Breadth-first: resolve one level for ALL parents, then descend. A plain batched query
    (`WHERE fk IN (...)`) cannot apply `first: 5` per parent, so it reads every child and slices
    in memory; per_key_limit=True pushes `first` into the query per parent key instead."""
    root = query["users"]
    users = db.first_users(root["args"]["first"])
    loaders: Dict[Tuple, DataLoader] = {}
    results = [{} for _ in users]
    _resolve_level(db, users, results, root["fields"], loaders, per_key_limit)
    return {"users": results}


def _resolve_level(db: DB, objs: List[Dict], outs: List[Dict], fields: Dict,
                   loaders: Dict, per_key_limit: bool = False) -> None:
    for name, sel in fields.items():
        if name not in RELATIONS:
            for o, out in zip(objs, outs):
                out[name] = o[name]
            continue
        table, fk, pk, is_list = RELATIONS[name]
        limit = sel.get("args", {}).get("first") if is_list and per_key_limit else None
        loader = loaders.setdefault((table, fk, limit), DataLoader(db, table, fk, limit))
        found = loader.load_many([o[pk] for o in objs])
        child_objs, child_outs = [], []
        for o, out in zip(objs, outs):
            rows = found[o[pk]]
            if is_list:
                rows = rows[:sel.get("args", {}).get("first", len(rows))]
                out[name] = [{} for _ in rows]
                child_objs.extend(rows)
                child_outs.extend(out[name])
            else:
                out[name] = {} if rows else None
                if rows:
                    child_objs.append(rows[0])
                    child_outs.append(out[name])
        if child_objs:
            _resolve_level(db, child_objs, child_outs, sel["fields"], loaders, per_key_limit)


# ----------------------------------------------------------------------------- query cost

class QueryTooExpensive(ValueError):
    pass


def _list_fields(query: Dict, mult: int = 1, depth: int = 1, max_depth: int = 10):
    """Yield (name, worst-case count, is_connection, first) for every object-valued field, where
    the count is the product of `first` along the path. Validates `first` and depth on the way."""
    if depth > max_depth:
        raise QueryTooExpensive(f"depth > {max_depth}")
    for name, sel in query.items():
        if not sel.get("fields"):
            continue
        is_list = name == "users" or RELATIONS[name][3]
        if is_list:
            first = sel.get("args", {}).get("first")
            if first is None:
                raise QueryTooExpensive(f"`{name}` needs a `first` argument")
            m = mult * first
        else:
            m = mult
        yield name, m, is_list, first if is_list else None
        yield from _list_fields(sel["fields"], m, depth + 1, max_depth)


def max_objects(query: Dict, max_depth: int = 10) -> int:
    """Worst-case objects the query can return, computed statically before execution: every
    object-valued field counts, lists AND single-object relations (`author`). This is what the
    server may have to load and serialize."""
    return sum(m for _, m, _, _ in _list_fields(query, max_depth=max_depth))


def max_nodes(query: Dict, limit: int = 500_000, max_first: int = 100,
              max_depth: int = 10) -> int:
    """GitHub's node limit, as GitHub documents it: every connection needs `first` (or `last`) in
    1..100, and the node count is the sum over CONNECTIONS of the product of `first` along the
    path (single-object fields such as `author` are not counted); more than 500,000 is rejected.
    users(100){posts(100){comments(100){author}}} = 100 + 10,000 + 1,000,000 = 1,010,100 nodes."""
    total = 0
    for name, m, is_list, first in _list_fields(query, max_depth=max_depth):
        if not is_list:
            continue
        if not 1 <= first <= max_first:
            raise QueryTooExpensive(f"`{name}(first: {first})` outside 1..{max_first}")
        total += m
    if total > limit:
        raise QueryTooExpensive(f"query may return {total:,} nodes (limit {limit:,})")
    return total


def count_nodes(result) -> int:
    """Objects actually returned below the root: every dict, whether it is a list element
    (a user, a post, a comment) or a single-object field value (an author), counts 1."""
    if isinstance(result, list):
        return sum((1 if isinstance(r, dict) else 0) + count_nodes(r) for r in result)
    if isinstance(result, dict):
        return sum((1 if isinstance(v, dict) else 0) + count_nodes(v) for v in result.values())
    return 0


def count_direct(result: Dict) -> Tuple[int, int, int, int]:
    """(users, posts, comments, authors) counted level by level from a page_query result: the
    independent reference that count_nodes is checked against."""
    users = result["users"]
    posts = [p for u in users for p in u.get("posts", [])]
    comments = [c for p in posts for c in p.get("comments", [])]
    authors = [c["author"] for c in comments if c.get("author") is not None]
    return len(users), len(posts), len(comments), len(authors)


def page_query(users: int, posts: int, comments: int) -> Dict:
    return {"users": {"args": {"first": users}, "fields": {
        "name": {},
        "posts": {"args": {"first": posts}, "fields": {
            "title": {},
            "comments": {"args": {"first": comments}, "fields": {
                "body": {}, "author": {"fields": {"name": {}}}}}}}}}}


def main() -> None:
    print("1. One query, three executors")
    for name, fn in (("naive resolvers", execute_naive), ("DataLoader batching", execute_batched),
                     ("DataLoader + first per key",
                      lambda d, q: execute_batched(d, q, per_key_limit=True))):
        db = DB()
        result = fn(db, QUERY)
        print(f"  {name:<27} {db.queries:>4} SQL queries, {db.rows:>5} rows read, "
              f"{count_nodes(result)} objects returned")
    naive_db = DB()
    same = execute_naive(naive_db, QUERY) == execute_batched(DB(), QUERY) == \
        execute_batched(DB(), QUERY, per_key_limit=True)
    print(f"  identical JSON: {same} (a plain `WHERE fk IN (...)` reads every child and slices in "
          "memory;\n  per-key ROW_NUMBER() OVER (PARTITION BY fk ORDER BY id) <= first reads only "
          "what is returned)")
    calls = naive_db.queries
    print(f"  a REST client doing the same walk over a 50 ms RTT: {calls} sequential calls "
          f"~ {calls * 0.05:.1f} s, or 4 levels x 50 ms = 0.2 s if each level is fetched in "
          "parallel")

    print("\n2. Queries vs page size (users = posts = comments = n)")
    for n in (1, 5, 10, 20, 50):
        q = page_query(n, n, n)
        a, b = DB(), DB()
        execute_naive(a, q)
        execute_batched(b, q)
        print(f"  n={n:>3}: naive {a.queries:>6,}   batched {b.queries}   "
              f"connection nodes {max_nodes(q):>7,}   objects incl. authors {max_objects(q):>7,}")

    print("\n3. Cost limits (GitHub's rules: `first` required, 1..100, <= 500,000 connection nodes)")
    for label, q in (("users(100){posts(100){comments(100){author}}}", page_query(100, 100, 100)),
                     ("users(50){posts(20){comments(10){author}}}", page_query(50, 20, 10)),
                     ("posts without first", {"users": {"args": {"first": 5}, "fields": {
                         "posts": {"fields": {"title": {}}}}}})):
        try:
            print(f"  {label:<48} accepted, {max_nodes(q):,} nodes "
                  f"({max_objects(q):,} objects incl. authors)")
        except QueryTooExpensive as e:
            print(f"  {label:<48} rejected: {e}")


if __name__ == "__main__":
    main()
