"""
Tenant isolation from scratch: a tiny SQL-like WHERE engine, three ways to add the tenant filter
(two of them wrong), and row-level security enforced by the table itself.

In a pooled multi-tenant database every row carries tenant_id and EVERY query must be scoped
to the caller's tenant. One forgotten or mis-composed filter is a cross-tenant data leak, the
worst incident a SaaS company can have. This file shows why "append AND tenant_id = ?" is not
enough and what actually holds:

    naive_concat          "tenant_id = 'A' AND " + user_filter
                          SQL precedence: AND binds tighter than OR, so a user filter
                          "status = 'open' OR priority = 'high'" becomes
                          (tenant AND open) OR high  -> every tenant's high-priority rows
    paren_concat          "tenant_id = 'A' AND (" + user_filter + ")"
                          fixes precedence, but a filter containing ") OR (" escapes the parens
                          (injection), because the composition is still string concatenation
    scoped_query          parse the user filter ON ITS OWN into a tree, then build
                          And(TenantEq, tree): the tenant predicate cannot be escaped
    row-level security    the TABLE applies a policy to every scan using the session's tenant,
                          so even a code path that forgets the filter (a report, an admin
                          script, a new endpoint) cannot read other tenants' rows

Run:
    python security/rls.py
"""
from __future__ import annotations

import random
import re
from typing import Callable, Dict, List, Optional, Tuple

TOKEN = re.compile(r"\s*(?:(\()|(\))|(AND|OR|NOT)\b|(!=|=)|'([^']*)'|([A-Za-z_][A-Za-z_0-9]*))")


class QuerySyntaxError(Exception):
    pass


def tokenize(s: str) -> List[Tuple[str, str]]:
    out, pos = [], 0
    s = s.rstrip()
    while pos < len(s):
        m = TOKEN.match(s, pos)
        if not m or m.end() == pos:
            raise QuerySyntaxError(f"bad input at {pos}: {s[pos:pos + 10]!r}")
        lp, rp, kw, op, string, ident = m.groups()
        if lp:
            out.append(("(", lp))
        elif rp:
            out.append((")", rp))
        elif kw:
            out.append((kw, kw))
        elif op:
            out.append(("op", op))
        elif string is not None:
            out.append(("str", string))
        else:
            out.append(("ident", ident))
        pos = m.end()
    return out


def parse(s: str):
    """Precedence NOT > AND > OR, like SQL. Returns a tree of tuples:
    ('cmp', col, op, value) | ('not', x) | ('and', a, b) | ('or', a, b)."""
    toks = tokenize(s)
    pos = 0

    def peek(kind: str) -> bool:
        return pos < len(toks) and toks[pos][0] == kind

    def take(kind: str) -> str:
        nonlocal pos
        if not peek(kind):
            raise QuerySyntaxError(f"expected {kind} at token {pos}")
        pos += 1
        return toks[pos - 1][1]

    def expr():
        node = conj()
        while peek("OR"):
            take("OR")
            node = ("or", node, conj())
        return node

    def conj():
        node = neg()
        while peek("AND"):
            take("AND")
            node = ("and", node, neg())
        return node

    def neg():
        if peek("NOT"):
            take("NOT")
            return ("not", neg())
        if peek("("):
            take("(")
            node = expr()
            take(")")
            return node
        col = take("ident")
        op = take("op")
        return ("cmp", col, op, take("str"))

    tree = expr()
    if pos != len(toks):
        raise QuerySyntaxError(f"trailing tokens from {pos}")
    return tree


def evaluate(tree, row: Dict[str, str]) -> bool:
    kind = tree[0]
    if kind == "cmp":
        _, col, op, val = tree
        return (row.get(col) == val) if op == "=" else (row.get(col) != val)
    if kind == "not":
        return not evaluate(tree[1], row)
    if kind == "and":
        return evaluate(tree[1], row) and evaluate(tree[2], row)
    return evaluate(tree[1], row) or evaluate(tree[2], row)


# --------------------------------------------------------------------- the database layer

class Table:
    def __init__(self, rows: List[Dict[str, str]]) -> None:
        self.rows = rows
        self.policy: Optional[Callable[[Dict[str, str], str], bool]] = None

    def enable_rls(self) -> None:
        """Like Postgres: CREATE POLICY tenant_isolation USING (tenant_id =
        current_setting('app.tenant')) plus ALTER TABLE ... ENABLE (and FORCE) ROW LEVEL
        SECURITY."""
        self.policy = lambda row, tenant: row["tenant_id"] == tenant

    def scan(self, where: str, session_tenant: str) -> List[Dict[str, str]]:
        tree = parse(where)
        return [r for r in self.rows if evaluate(tree, r)
                and (self.policy is None or self.policy(r, session_tenant))]

    def scan_tree(self, tree, session_tenant: str) -> List[Dict[str, str]]:
        return [r for r in self.rows if evaluate(tree, r)
                and (self.policy is None or self.policy(r, session_tenant))]


def naive_concat(table: Table, tenant: str, user_filter: str) -> List[Dict[str, str]]:
    return table.scan(f"tenant_id = '{tenant}' AND {user_filter}", tenant)


def paren_concat(table: Table, tenant: str, user_filter: str) -> List[Dict[str, str]]:
    return table.scan(f"tenant_id = '{tenant}' AND ({user_filter})", tenant)


def scoped_query(table: Table, tenant: str, user_filter: str) -> List[Dict[str, str]]:
    """Parse the user's filter alone (unbalanced parens are a syntax error, not an escape),
    then compose trees."""
    return table.scan_tree(("and", ("cmp", "tenant_id", "=", tenant), parse(user_filter)),
                           tenant)


def forgot_filter(table: Table, tenant: str, user_filter: str) -> List[Dict[str, str]]:
    """The code path someone added later without the tenant predicate (a report, an export)."""
    return table.scan(user_filter, tenant)


def get_by_id_unscoped(table: Table, tenant: str, row_id: str) -> List[Dict[str, str]]:
    """GET /tickets/{id} that checks login but not ownership: IDOR / BOLA."""
    return table.scan(f"id = '{row_id}'", tenant)


def get_by_id_scoped(table: Table, tenant: str, row_id: str) -> List[Dict[str, str]]:
    return table.scan_tree(("and", ("cmp", "tenant_id", "=", tenant),
                            ("cmp", "id", "=", row_id)), tenant)


# ------------------------------------------------------------------------- random worlds

COLUMNS = {"status": ["open", "closed", "pending"], "priority": ["low", "high"],
           "owner": [f"u{i}" for i in range(5)]}


def random_table(rng: random.Random, tenants: int = 4, rows: int = 120) -> Table:
    out = []
    for i in range(rows):
        row = {"id": f"t{i}", "tenant_id": f"T{rng.randrange(tenants)}"}
        for col, vals in COLUMNS.items():
            row[col] = rng.choice(vals)
        out.append(row)
    return Table(out)


def random_filter(rng: random.Random, depth: int = 0) -> str:
    if depth >= 3 or rng.random() < 0.35:
        col = rng.choice(list(COLUMNS))
        return f"{col} {rng.choice(['=', '!='])} '{rng.choice(COLUMNS[col])}'"
    r = rng.random()
    if r < 0.15:
        return f"NOT {random_filter(rng, depth + 1)}"
    joiner = "AND" if r < 0.5 else "OR"
    left, right = random_filter(rng, depth + 1), random_filter(rng, depth + 1)
    if rng.random() < 0.5:
        return f"{left} {joiner} {right}"
    return f"({left} {joiner} {right})"


def expected_rows(table: Table, tenant: str, user_filter: str) -> List[Dict[str, str]]:
    """Brute-force reference: filter in Python, tenant first."""
    tree = parse(user_filter)
    return [r for r in table.rows if r["tenant_id"] == tenant and evaluate(tree, r)]


INJECTION = "status = 'open') OR (status != 'nothing'"


def leak_rates(trials: int = 300, seed: int = 0) -> Dict[str, float]:
    """Fraction of random queries that return at least one other tenant's row."""
    rng = random.Random(seed)
    methods = {"naive_concat": naive_concat, "paren_concat": paren_concat,
               "scoped_query": scoped_query, "forgot_filter": forgot_filter}
    leaks = {k: 0 for k in methods}
    leaks["forgot_filter + RLS"] = 0
    for _ in range(trials):
        table = random_table(rng)
        tenant, f = f"T{rng.randrange(4)}", random_filter(rng)
        for name, fn in methods.items():
            if any(r["tenant_id"] != tenant for r in fn(table, tenant, f)):
                leaks[name] += 1
        table.enable_rls()
        if any(r["tenant_id"] != tenant for r in forgot_filter(table, tenant, f)):
            leaks["forgot_filter + RLS"] += 1
    return {k: v / trials for k, v in leaks.items()}


def _demo() -> None:
    rng = random.Random(3)
    table = random_table(rng)
    f = "status = 'open' OR priority = 'high'"
    print(f"1. Tenant T0 asks for: {f}")
    for name, fn in (("naive_concat", naive_concat), ("paren_concat", paren_concat),
                     ("scoped_query", scoped_query)):
        rows = fn(table, "T0", f)
        others = sorted({r['tenant_id'] for r in rows} - {"T0"})
        print(f"   {name:13} {len(rows):3} rows, other tenants' rows: "
              f"{sum(r['tenant_id'] != 'T0' for r in rows):3} {others}")

    print(f"\n2. Injection through the filter: {INJECTION}")
    rows = paren_concat(table, "T0", INJECTION)
    print(f"   paren_concat  {len(rows)} rows, {sum(r['tenant_id'] != 'T0' for r in rows)}"
          " from other tenants")
    try:
        scoped_query(table, "T0", INJECTION)
    except QuerySyntaxError as e:
        print("   scoped_query  rejected:", e)

    print("\n3. Leak rate over 300 random filters (4 tenants, 120 rows)")
    for k, v in leak_rates().items():
        print(f"   {k:22} {100 * v:5.1f}% of queries leak")

    victim = next(r for r in table.rows if r["tenant_id"] == "T2")
    print(f"\n4. IDOR: T0 requests ticket {victim['id']} (owned by T2):",
          f"unscoped -> {len(get_by_id_unscoped(table, 'T0', victim['id']))} row,",
          f"scoped -> {len(get_by_id_scoped(table, 'T0', victim['id']))} rows")


if __name__ == "__main__":
    _demo()
