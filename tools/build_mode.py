"""
Build mode: implement the core of a module yourself, graded by the module's own check.

Reading finished code is not the same as building it. `start` copies a module's Python files
into mine/<module>/ and replaces the bodies of its core functions with
`raise NotImplementedError`, keeping each signature and docstring. You fill them in, then
`check` runs the module's *_check.py against YOUR copy: the same brute-force comparisons,
invariants and negative controls that prove the reference implementation right.

Run:
    python tools/build_mode.py list [module]                every module's build targets
    python tools/build_mode.py start consensus              blank all of consensus's targets
    python tools/build_mode.py start caching policies.py:LRU.access   blank just one function
    python tools/build_mode.py check consensus              progress + grade mine/consensus/
    python tools/build_mode.py hint caching policies.py:LRU.access    reference body of ONE target
    python tools/build_mode.py verify [module ...]          maintainers: prove every target is graded
                                                            (blanking it makes the check fail)

Each target's docstring is its contract: inputs, outputs, invariants, and which check grades it.
A stub raises NotImplementedError, so with several stubs the check stops at the first one it
reaches: to be graded one function at a time, `start` with a single target. `check` lists which
targets you have implemented. Work in mine/ is yours: commit it to your fork. `start` refuses to
overwrite an existing mine/<module>/ unless you pass --force (which deletes your work there).
"""
import ast
import json
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MINE = os.path.join(ROOT, "mine")

# The heart of each module: the functions a principal engineer should be able to write from a
# blank page. Each one is verified (`verify`) to be exercised by the module's check.
TARGETS = {
    "estimation": ["queue_sim.py:erlang_c", "queue_sim.py:fcfs_waits", "availability.py:k_of_n",
                   "tail.py:fanout_quantile"],
    "networking": ["lb.py:maglev_table", "lb.py:BoundedLoadHash.pick",
                   "request_timeline.py:slow_start_rounds", "rtc.py:best_layer"],
    "api_design": ["pagination.py:keyset_page", "idempotency.py:IdempotencyStore.begin",
                   "webhooks.py:verify", "schema_evolution.py:decode"],
    "storage_engines": ["lsm.py:LSMTree.flush", "lsm.py:SSTable.get", "lsm.py:decode_wal",
                        "btree.py:BPlusTree._split_leaf", "bloom.py:BloomFilter.might_contain",
                        "aries.py:ARIES.recover", "aries.py:ARIES._undo"],
    "databases": ["mvcc.py:MVCCStore.visible", "mvcc.py:MVCCStore.commit",
                  "twopl.py:LockManager.acquire", "scheduler.py:find_cycle"],
    "caching": ["policies.py:LRU.access", "policies.py:LFU.access", "policies.py:ARC.access",
                "policies.py:S3FIFO.access", "policies.py:Belady.access",
                "expiry.py:ExpiringStore.active_cycle"],
    "partitioning": ["hashing.py:jump_hash", "hashing.py:Maglev._populate", "rebalance.py:rebalance",
                     "ids.py:Snowflake.next_id", "hotkeys.py:SpaceSaving.add"],
    "replication": ["clocks.py:vc_compare", "clocks.py:HLC.receive", "crdt.py:RGA._integrate",
                    "crdt.py:ot_transform", "merkle.py:diff", "leaderless.py:merge_versions",
                    "membership.py:PhiAccrual.phi", "membership.py:Swim._apply"],
    "consensus": ["raft.py:RaftNode.start_election", "raft.py:RaftNode._on_request_vote",
                  "raft.py:RaftNode._on_append_entries", "raft.py:RaftNode._advance_commit",
                  "linearizability.py:check_key"],
    "messaging": ["log_broker.py:PartitionLog.compact", "log_broker.py:divergence_offset",
                  "consumer_group.py:sticky_assign", "work_queue.py:WorkQueue.receive"],
    "stream_processing": ["mapreduce.py:run_job", "stream.py:WindowOperator.advance_watermark",
                          "stream.py:WindowOperator._merge_session",
                          "lakehouse.py:Transaction.commit", "lakehouse.py:Transaction.conflict_with"],
    "reliability": ["rate_limiters.py:TokenBucket.allow", "rate_limiters.py:GCRA.allow",
                    "rate_limiters.py:SlidingWindowCounter.estimate",
                    "resilience.py:CircuitBreaker.record", "resilience.py:backoff"],
    "observability": ["sketches.py:DDSketch.add", "sketches.py:DDSketch.quantile",
                      "gorilla.py:encode", "gorilla.py:decode", "tracing.py:critical_path",
                      "experiments.py:srm_test", "experiments.py:cuped_estimate"],
    "security": ["passwords.py:verify_password", "tokens.py:verify", "zanzibar.py:Zanzibar._eval",
                 "audit_log.py:verify_inclusion", "envelope.py:open_",
                 "federation.py:ServiceProvider.acs"],
    "probabilistic": ["bloom.py:BloomFilter.might_contain", "cms.py:CountMinSketch.update",
                      "hll.py:HyperLogLog.estimate", "heavy_hitters.py:SpaceSaving.update",
                      "sampling.py:reservoir_sample", "minhash.py:simhash"],
    "search_geo": ["inverted_index.py:intersect_gallop", "inverted_index.py:InvertedIndex.top_k",
                   "geohash.py:encode", "geohash.py:cover_circle", "quadtree.py:QuadTree.knn",
                   "trie.py:TopKTrie._recompute",
                   "vector_search.py:HNSW.search_layer", "vector_search.py:HNSW.select_neighbors"],
    "blob_storage": ["gf256.py:mat_inv", "reed_solomon.py:LinearCode.decode",
                     "chunking.py:fastcdc_chunks", "object_store.py:ChunkStore.gc"],
    "architecture": ["event_sourcing.py:EventStore.append", "saga.py:Orchestrator.resume",
                     "cells.py:CellRouter.place", "feature_flags.py:evaluate"],
    "principal": ["capacity.py:plan", "cost_model.py:tiered_cost",
                  "tradeoff_matrix.py:flip_interval"],
}


def module_files(module):
    folder = os.path.join(ROOT, module)
    return sorted(f for f in os.listdir(folder) if f.endswith(".py"))


def find_function(tree, qualname):
    """Return the FunctionDef for 'func' or 'Class.method' (nested classes allowed)."""
    parts = qualname.split(".")
    nodes = tree.body
    found = None
    for i, part in enumerate(parts):
        found = None
        for node in nodes:
            last = i == len(parts) - 1
            if last and isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and node.name == part:
                found = node
            elif not last and isinstance(node, ast.ClassDef) and node.name == part:
                found = node
        if found is None:
            return None
        nodes = getattr(found, "body", [])
    return found


def body_span(func):
    """(first_line, last_line, indent) of the body to blank, keeping the docstring."""
    body = func.body
    if (body and isinstance(body[0], ast.Expr) and isinstance(getattr(body[0], "value", None),
                                                               ast.Constant)
            and isinstance(body[0].value.value, str)):
        if len(body) == 1:
            return body[0].end_lineno + 1, body[0].end_lineno, body[0].col_offset
        first = body[1]
    else:
        first = body[0]
    return first.lineno, func.end_lineno, first.col_offset


def blank(path, qualnames, module):
    with open(path, encoding="utf-8") as f:
        src = f.read()
    tree = ast.parse(src)
    lines = src.splitlines(keepends=True)
    spans = []
    for q in qualnames:
        func = find_function(tree, q)
        if func is None:
            raise SystemExit(f"{os.path.relpath(path, ROOT)}: no function {q}")
        spans.append((q,) + body_span(func))
    for q, start, end, indent in sorted(spans, key=lambda s: -s[1]):
        stub = (" " * indent + f'raise NotImplementedError("build mode: implement {q} '
                f'(see {module}/README.md)")\n')
        lines[start - 1:end] = [stub]
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("".join(lines))


def reference_body(module, fname, qualname):
    path = os.path.join(ROOT, module, fname)
    with open(path, encoding="utf-8") as f:
        src = f.read()
    func = find_function(ast.parse(src), qualname)
    start, end, _ = body_span(func)
    return "".join(src.splitlines(keepends=True)[start - 1:end])


def parse_targets(module, specs):
    out = {}
    for spec in specs:
        fname, _, qual = spec.partition(":")
        out.setdefault(fname, []).append(qual)
    return out


def copy_module(module, dest):
    os.makedirs(dest, exist_ok=True)
    for fname in module_files(module):
        shutil.copy2(os.path.join(ROOT, module, fname), os.path.join(dest, fname))


def run_checks(folder):
    env = dict(os.environ, PYTHONIOENCODING="utf-8", PYTHONDONTWRITEBYTECODE="1")
    ok, outputs = True, []
    for fname in sorted(os.listdir(folder)):
        if fname.endswith("_check.py"):
            proc = subprocess.run([sys.executable, fname], cwd=folder, env=env,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                  encoding="utf-8", errors="replace", timeout=600)
            ok &= proc.returncode == 0
            outputs.append((fname, proc.returncode, proc.stdout))
    return ok, outputs


MANIFEST = ".build_mode.json"


def validate_specs(module, specs):
    """Fail before touching anything if a spec names a missing file or function."""
    for spec in specs:
        fname, sep, q = spec.partition(":")
        path = os.path.join(ROOT, module, fname)
        if not sep or not os.path.isfile(path):
            raise SystemExit(f"bad target '{spec}': expected <file.py>:<function or Class.method>; "
                             f"see `python tools/build_mode.py list {module}`")
        with open(path, encoding="utf-8") as f:
            if find_function(ast.parse(f.read()), q) is None:
                raise SystemExit(f"bad target '{spec}': {fname} has no function {q}; "
                                 f"see `python tools/build_mode.py list {module}`")


def stubbed(folder, spec):
    """True while the learner's copy of a target still raises the build-mode stub."""
    fname, _, q = spec.partition(":")
    with open(os.path.join(folder, fname), encoding="utf-8") as f:
        src = f.read()
    func = find_function(ast.parse(src), q)
    if func is None:
        return True
    body = "".join(src.splitlines(keepends=True)[func.lineno - 1:func.end_lineno])
    return f"build mode: implement {q} " in body


def cmd_list(modules):
    unknown = [m for m in modules if m not in TARGETS]
    if unknown:
        sys.exit(f"unknown module(s): {', '.join(unknown)}; modules: {', '.join(sorted(TARGETS))}")
    for m in modules or sorted(TARGETS):
        print(f"{m}:")
        for spec in TARGETS.get(m, []):
            print(f"    {spec}")


def cmd_start(module, specs, force):
    if module not in TARGETS:
        raise SystemExit(f"unknown module {module}; choose from {', '.join(sorted(TARGETS))}")
    specs = specs or TARGETS[module]
    validate_specs(module, specs)
    dest = os.path.join(MINE, module)
    if os.path.exists(dest) and not force:
        raise SystemExit(f"{os.path.relpath(dest, ROOT)} exists; pass --force to start over "
                         f"(this deletes your work in it)")
    if os.path.exists(dest):
        shutil.rmtree(dest)
    copy_module(module, dest)
    targets = parse_targets(module, specs)
    for fname, quals in targets.items():
        blank(os.path.join(dest, fname), quals, module)
    with open(os.path.join(dest, MANIFEST), "w", encoding="utf-8") as f:
        json.dump({"module": module, "targets": list(specs)}, f, indent=2)
    print(f"mine/{module}/ ready. Implement these (the docstring is the contract), then run "
          f"`python tools/build_mode.py check {module}`:")
    for spec in specs:
        fname, _, q = spec.partition(":")
        print(f"    mine/{module}/{fname}  {q}")
    if len(specs) > 1:
        print("Tip: a stub raises NotImplementedError, so the check stops at the first one it "
              "reaches. To grade one function at a time, start with a single target.")


def cmd_check(module):
    folder = os.path.join(MINE, module)
    manifest = os.path.join(folder, MANIFEST)
    if not os.path.isfile(manifest):
        raise SystemExit(f"no build in progress for {module}: run "
                         f"`python tools/build_mode.py start {module}` first")
    with open(manifest, encoding="utf-8") as f:
        specs = json.load(f)["targets"]
    todo = [s for s in specs if stubbed(folder, s)]
    print(f"Targets implemented: {len(specs) - len(todo)}/{len(specs)}")
    for s in specs:
        print(f"    {'[ ]' if s in todo else '[x]'} {s}")
    ok, outputs = run_checks(folder)
    for fname, code, out in outputs:
        print(out)
    if ok and not todo:
        print(f"Your {module}: PASSED, every check holds for your implementation")
    elif todo:
        print(f"Your {module}: not done, {len(todo)} target(s) still stubbed")
    else:
        print(f"Your {module}: FAILED: read the FAIL lines above; each names the property "
              f"your code breaks")
    return ok and not todo


def cmd_hint(module, specs):
    """Print the reference body of ONE target (or the ones named), not the whole module."""
    if not specs:
        raise SystemExit(f"name the target you are stuck on, e.g. `python tools/build_mode.py "
                         f"hint {module} {TARGETS[module][0]}`")
    validate_specs(module, specs)
    for spec in specs:
        fname, _, q = spec.partition(":")
        print(f"# {module}/{fname}  {q}")
        print(reference_body(module, fname, q))


def cmd_verify(modules):
    """Every target must be graded: the untouched copy passes, each blanked target fails.
    Every target must also state its contract (a docstring), since that is all a learner sees."""
    all_ok = True
    for m in modules or sorted(TARGETS):
        for spec in TARGETS[m]:
            fname, _, q = spec.partition(":")
            with open(os.path.join(ROOT, m, fname), encoding="utf-8") as f:
                func = find_function(ast.parse(f.read()), q)
            doc = ast.get_docstring(func) if func else None
            if func is None or not doc or len(doc.strip().splitlines()) < 2:
                all_ok = False
                print(f"    FAIL {m}/{spec}: missing, or no contract docstring of >= 2 lines")
        with tempfile.TemporaryDirectory() as tmp:
            base = os.path.join(tmp, "base")
            copy_module(m, base)
            ok, _ = run_checks(base)
            print(f"{m:18s} reference copy {'passes' if ok else 'FAILS'}")
            all_ok &= ok
            for spec in TARGETS[m]:
                work = os.path.join(tmp, "work")
                shutil.rmtree(work, ignore_errors=True)
                copy_module(m, work)
                fname, _, q = spec.partition(":")
                blank(os.path.join(work, fname), [q], m)
                failed = not run_checks(work)[0]
                all_ok &= failed
                print(f"    {'OK  ' if failed else 'FAIL'} blanking {spec} makes the check fail")
    print("Build mode verify", "PASSED" if all_ok else "FAILED")
    return all_ok


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    force = "--force" in sys.argv
    if not args or args[0] not in {"list", "start", "check", "hint", "verify"}:
        print(__doc__)
        return True
    cmd, rest = args[0], args[1:]
    if cmd in {"start", "check", "hint"} and not rest:
        raise SystemExit(f"usage: python tools/build_mode.py {cmd} <module>"
                         f"{' [targets...]' if cmd == 'start' else ' <target>' if cmd == 'hint' else ''}; modules: "
                         f"{', '.join(sorted(TARGETS))}")
    if cmd == "list":
        cmd_list(rest)
    elif cmd == "start":
        cmd_start(rest[0], rest[1:], force)
    elif cmd == "check":
        return cmd_check(rest[0])
    elif cmd == "hint":
        cmd_hint(rest[0], rest[1:])
    elif cmd == "verify":
        return cmd_verify(rest)
    return True


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
