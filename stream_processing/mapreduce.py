"""
MapReduce from scratch: map, partition, sort-based shuffle, combine, reduce, and fault
tolerance by re-execution, all in one process so you can read every step.

The key idea (Dean & Ghemawat, OSDI 2004): if the user writes two *deterministic*,
side-effect-free functions,

    map(key, value)          -> list of (k2, v2)
    reduce(k2, list of v2)   -> list of (k3, v3)

then the framework can split the input into M pieces, run the maps anywhere, route every
k2 to one of R reducers with a partitioner (hash(k2) mod R), sort each reducer's input by
key, and call reduce once per key. Because the functions are deterministic, *any* failed or
slow task can simply be run again: no checkpoints, no distributed transactions. The only
thing that must be atomic is the commit of a reducer's output file (a rename).

This file builds:
  - run_job()            the engine: M map tasks, R reduce tasks, hash partitioner, map-side
                         sort, optional combiner, k-way merge on the reduce side, simulated
                         worker deaths (completed map output lost with the worker's disk),
                         flaky task attempts, and an atomic (or deliberately non-atomic) commit
  - word_count / inverted_index / reduce_side_join / broadcast_join / salted_join jobs
  - simulate_makespan()  a discrete-event model of a cluster with stragglers and backup tasks
                         (speculative execution), used for the speed-up figure

Run:
    python stream_processing/mapreduce.py
"""
from __future__ import annotations

import heapq
import itertools
import random
import zlib
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from typing import Any, Callable, Dict, Iterable, List, Optional, Sequence, Tuple

KV = Tuple[Any, Any]

WORDS = ("the of and to in a is that for it as was with be by on not he this are or his from at "
         "which but have an they you were her she there been one all we their has would when "
         "if so no will can more other into time only new some could these two may first then "
         "do any like my now over such our man me even most made after also did many before "
         "must through back years where much your way well down should because each just those "
         "people how too little state good very make world still own see men work long get here "
         "between both life being under never day same another know while last might us great "
         "old year off come since against go came right used take three stream batch window").split()


def stable_hash(key: Any) -> int:
    """A hash that is the same in every process. Python's hash() of a str is salted per
    process (PYTHONHASHSEED), so two map workers would route the same word differently."""
    return zlib.crc32(repr(key).encode("utf-8"))


def hash_partitioner(key: Any, n_reducers: int) -> int:
    return stable_hash(key) % n_reducers


@dataclass
class Job:
    name: str
    mapper: Callable[[Any, Any], Iterable[KV]]
    reducer: Callable[[Any, List[Any]], Iterable[KV]]
    combiner: Optional[Callable[[Any, List[Any]], Iterable[KV]]] = None
    partitioner: Callable[[Any, int], int] = hash_partitioner


@dataclass
class Stats:
    map_attempts: int = 0
    reduce_attempts: int = 0
    map_output_records: int = 0     # records emitted by mappers (before the combiner)
    shuffle_records: int = 0        # records that crossed the network to reducers
    reexecuted_maps: int = 0        # completed maps redone because their worker died
    partition_sizes: List[int] = field(default_factory=list)


def split_input(records: Sequence[KV], n_splits: int) -> List[List[KV]]:
    """Contiguous splits, like 64 MB chunks of a file in GFS."""
    size = -(-len(records) // n_splits)
    return [list(records[i * size:(i + 1) * size]) for i in range(n_splits)]


def group_sorted(pairs: Iterable[KV]) -> Iterable[Tuple[Any, List[Any]]]:
    for key, group in itertools.groupby(pairs, key=lambda kv: kv[0]):
        yield key, [v for _, v in group]


def run_map_task(job: Job, split: List[KV], n_reducers: int, stats: Stats) -> List[List[KV]]:
    """One map task: map every record, bucket the output by reducer, sort each bucket by key
    (the map-side 'spill' sort), then run the combiner on each sorted bucket."""
    buckets: List[List[KV]] = [[] for _ in range(n_reducers)]
    for k, v in split:
        for k2, v2 in job.mapper(k, v):
            buckets[job.partitioner(k2, n_reducers)].append((k2, v2))
            stats.map_output_records += 1
    for b in buckets:
        b.sort(key=lambda kv: kv[0])
    if job.combiner is not None:
        buckets = [[kv for key, vals in group_sorted(b) for kv in job.combiner(key, vals)]
                   for b in buckets]
    return buckets


def run_reduce_task(job: Job, runs: List[List[KV]]) -> List[KV]:
    """One reduce task: k-way merge of the sorted runs fetched from every map task, then one
    reduce call per distinct key, in key order."""
    merged = heapq.merge(*runs, key=lambda kv: kv[0])
    out: List[KV] = []
    for key, values in group_sorted(merged):
        out.extend(job.reducer(key, values))
    return out


def run_job(job: Job, records: Sequence[KV], n_map: int = 4, n_reduce: int = 3,
            n_workers: int = 4, dead_workers: Iterable[int] = (),
            flaky_maps: Iterable[int] = (), flaky_reduces: Iterable[int] = (),
            atomic_commit: bool = True) -> Tuple[List[KV], Stats]:
    """Run a job and return (output, sorted by key within each reducer; stats).

    Failures are simulated the way the paper describes them:
      flaky_maps / flaky_reduces: the first attempt of these tasks dies half-way; the master
          notices the missing heartbeat and re-runs the task on another worker.
      dead_workers: these workers die after the map phase. Their *completed* map outputs live on
          their local disks, so they are gone too and must be re-executed before the shuffle.
      atomic_commit: a reducer writes to a temp file and renames it on success. With
          atomic_commit=False the half-written output of a failed attempt stays visible.
    """
    stats = Stats()
    dead, flaky_m, flaky_r = set(dead_workers), set(flaky_maps), set(flaky_reduces)
    splits = split_input(records, n_map)
    owner: Dict[int, int] = {}
    map_out: Dict[int, List[List[KV]]] = {}
    for t, split in enumerate(splits):
        stats.map_attempts += 1
        if t in flaky_m:                     # first attempt died; its output is discarded
            run_map_task(job, split[:len(split) // 2], n_reduce, Stats())
            stats.map_attempts += 1
        owner[t] = t % n_workers
        map_out[t] = run_map_task(job, split, n_reduce, stats)
    alive = [w for w in range(n_workers) if w not in dead] or [0]
    for t in sorted(map_out):
        if owner[t] in dead:                 # output lost with the worker's disk: redo it
            stats.reexecuted_maps += 1
            stats.map_attempts += 1
            owner[t] = alive[t % len(alive)]
            map_out[t] = run_map_task(job, splits[t], n_reduce, Stats())
    output: List[KV] = []
    for r in range(n_reduce):
        runs = [map_out[t][r] for t in sorted(map_out)]
        stats.shuffle_records += sum(len(run) for run in runs)
        stats.partition_sizes.append(sum(len(run) for run in runs))
        stats.reduce_attempts += 1
        result = run_reduce_task(job, runs)
        if r in flaky_r:
            stats.reduce_attempts += 1
            if not atomic_commit:            # the dead attempt's partial file was published
                output.extend(result[:len(result) // 2])
        output.extend(result)
    return output, stats


# ---------------------------------------------------------------- jobs


def make_corpus(n_docs: int = 200, words_per_doc: int = 60, seed: int = 0,
                zipf_s: float = 1.1) -> List[KV]:
    """(doc_id, text) records whose word frequencies follow a Zipf law, like real text."""
    rng = random.Random(seed)
    weights = [1.0 / (i + 1) ** zipf_s for i in range(len(WORDS))]
    docs = []
    for d in range(n_docs):
        words = rng.choices(WORDS, weights=weights, k=words_per_doc)
        docs.append((f"doc{d:04d}", " ".join(words)))
    return docs


def wc_map(doc_id: Any, text: str) -> Iterable[KV]:
    for w in text.split():
        yield w, 1


def wc_reduce(word: Any, counts: List[int]) -> Iterable[KV]:
    yield word, sum(counts)


def word_count(combiner: bool = False) -> Job:
    """The combiner is the reducer itself: legal because + is associative and commutative."""
    return Job("word count", wc_map, wc_reduce, wc_reduce if combiner else None)


def ii_map(doc_id: Any, text: str) -> Iterable[KV]:
    for w in set(text.split()):
        yield w, doc_id


def ii_reduce(word: Any, doc_ids: List[Any]) -> Iterable[KV]:
    yield word, sorted(set(doc_ids))


def inverted_index() -> Job:
    return Job("inverted index", ii_map, ii_reduce)


def make_join_tables(n_users: int = 300, n_clicks: int = 6000, seed: int = 1,
                     zipf_s: float = 0.0) -> Tuple[List[KV], List[KV]]:
    """users(user_id -> country) and clicks(click_id -> user_id). zipf_s > 0 makes a few users
    produce most clicks (a bot, a celebrity): the skew that breaks hash partitioning."""
    rng = random.Random(seed)
    countries = ["US", "IN", "BR", "DE", "JP", "NG", "FR", "ID"]
    users = [(u, rng.choice(countries)) for u in range(n_users)]
    weights = [1.0 / (u + 1) ** zipf_s for u in range(n_users)]
    who = rng.choices(range(n_users), weights=weights, k=n_clicks)
    clicks = [(c, who[c]) for c in range(n_clicks)]
    return users, clicks


def tag_join_input(users: List[KV], clicks: List[KV]) -> List[KV]:
    """A reduce-side join reads both tables as one input, tagging each record with its side."""
    return [(("U", u), c) for u, c in users] + [(("C", cid), u) for cid, u in clicks]


def join_map(tagged_key: Any, value: Any) -> Iterable[KV]:
    side, k = tagged_key
    if side == "U":
        yield k, ("U", value)            # user_id -> country
    else:
        yield value, ("C", k)            # user_id -> click_id


def join_reduce(user_id: Any, values: List[Any]) -> Iterable[KV]:
    countries = [v for side, v in values if side == "U"]
    for side, click_id in values:
        if side == "C":
            for country in countries:
                yield click_id, (user_id, country)


def reduce_side_join() -> Job:
    return Job("reduce-side join", join_map, join_reduce)


def broadcast_join(users: List[KV], clicks: List[KV], n_map: int = 4) -> List[KV]:
    """Map-side (broadcast hash) join: ship the small table to every mapper as a hash map,
    stream the big table through. No shuffle of the big side at all."""
    table = dict(users)
    out: List[KV] = []
    for split in split_input(clicks, n_map):
        for click_id, user_id in split:
            if user_id in table:
                out.append((click_id, (user_id, table[user_id])))
    return out


def salted_join_input(users: List[KV], clicks: List[KV], hot: Iterable[Any],
                      salts: int) -> List[KV]:
    """Skew fix: give each click of a hot user a salt 0..salts-1 (round robin), and replicate
    that user's row once per salt. The join key becomes (user_id, salt), so one hot key is
    spread over up to `salts` reducers. Cold keys keep salt 0 and are not replicated."""
    hot = set(hot)
    tagged: List[KV] = []
    for u, country in users:
        for s in range(salts if u in hot else 1):
            tagged.append((("U", (u, s)), country))
    for cid, u in clicks:
        salt = cid % salts if u in hot else 0
        tagged.append((("C", cid), (u, salt)))
    return tagged


def salted_join_reduce(salted_key: Any, values: List[Any]) -> Iterable[KV]:
    user_id, _ = salted_key
    for click_id, row in join_reduce(user_id, values):
        yield click_id, row


def salted_join() -> Job:
    return Job("salted join", join_map, salted_join_reduce)


def nested_loop_join(users: List[KV], clicks: List[KV]) -> List[KV]:
    return [(cid, (u, c)) for cid, uid in clicks for u, c in users if u == uid]


# ---------------------------------------------------------------- stragglers


def simulate_makespan(n_tasks: int, n_workers: int, seed: int = 0, slow_frac: float = 0.0,
                      slowdown: float = 5.0, backup: bool = False,
                      task_time: float = 1.0) -> float:
    """Job completion time on a cluster where `slow_frac` of the machines are stragglers (bad
    disk, noisy neighbour) running `slowdown` times slower. Greedy list scheduling: an idle
    worker takes the next task. With backup=True, once no unstarted task remains, idle workers
    launch a backup copy of the in-progress task that will finish last; a task is done when
    its first copy finishes (the paper's 'backup tasks')."""
    rng = random.Random(seed)
    speed = [1.0 / slowdown if rng.random() < slow_frac else 1.0 for _ in range(n_workers)]
    durations = [task_time * rng.uniform(0.9, 1.1) for _ in range(n_tasks)]
    done_at: Dict[int, float] = {}
    running: Dict[int, List[float]] = defaultdict(list)    # task -> finish times of its copies
    events: List[Tuple[float, int, int]] = []               # (finish time, worker, task)
    next_task = 0
    idle = list(range(n_workers))

    def start(worker: int, task: int, t: float) -> None:
        finish = t + durations[task] / speed[worker]
        running[task].append(finish)
        heapq.heappush(events, (finish, worker, task))

    def assign(t: float) -> None:
        nonlocal next_task
        while idle:
            if next_task < n_tasks:
                start(idle.pop(0), next_task, t)
                next_task += 1
            elif backup:
                pending = [k for k in running if k not in done_at and len(running[k]) == 1]
                if not pending:
                    return
                worst = max(pending, key=lambda k: running[k][0])
                if running[worst][0] <= t + durations[worst] / speed[idle[0]]:
                    return                    # a backup could not finish earlier
                start(idle.pop(0), worst, t)
            else:
                return

    assign(0.0)
    while len(done_at) < n_tasks:
        now, worker, task = heapq.heappop(events)
        if task not in done_at:
            done_at[task] = now
        idle.append(worker)
        idle.sort(key=lambda w: -speed[w])    # the master prefers healthy machines
        assign(now)
    return max(done_at.values())


def demo() -> None:
    docs = make_corpus()
    ref = Counter(w for _, text in docs for w in text.split())
    for comb in (False, True):
        out, st = run_job(word_count(comb), docs, n_map=8, n_reduce=4)
        print(f"word count, combiner={comb!s:5}: {len(out)} words, map output "
              f"{st.map_output_records:,} records, shuffled {st.shuffle_records:,}; "
              f"correct={dict(out) == dict(ref)}")
    out, st = run_job(word_count(True), docs, n_map=8, n_reduce=4, dead_workers=[1],
                      flaky_maps=[3], flaky_reduces=[2])
    print(f"with failures: {st.map_attempts} map attempts for 8 tasks "
          f"({st.reexecuted_maps} re-executed after worker death), "
          f"{st.reduce_attempts} reduce attempts for 4; correct={dict(out) == dict(ref)}")
    top = sorted(ref.items(), key=lambda kv: -kv[1])[:5]
    print("top words:", ", ".join(f"{w}={c}" for w, c in top))
    users, clicks = make_join_tables(zipf_s=1.2)
    out, st = run_job(reduce_side_join(), tag_join_input(users, clicks), n_reduce=8)
    print(f"skewed join: reducer input sizes {st.partition_sizes} "
          f"(max/mean {max(st.partition_sizes) / (sum(st.partition_sizes) / 8):.2f})")
    hot = [u for u, _ in Counter(u for _, u in clicks).most_common(4)]
    out2, st2 = run_job(salted_join(), salted_join_input(users, clicks, hot, 8), n_reduce=8)
    print(f"salted join:  reducer input sizes {st2.partition_sizes} "
          f"(max/mean {max(st2.partition_sizes) / (sum(st2.partition_sizes) / 8):.2f}); "
          f"same rows={sorted(out) == sorted(out2)}")
    for slow, bk in ((0.0, False), (0.05, False), (0.05, True)):
        t = simulate_makespan(400, 50, seed=3, slow_frac=slow, backup=bk)
        print(f"400 tasks on 50 workers, {slow:.0%} stragglers, backup={bk!s:5}: "
              f"makespan {t:.2f} task-times (ideal 8.0)")


if __name__ == "__main__":
    demo()
