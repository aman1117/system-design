# Search and geospatial indexing: inverted indexes, typeahead and "near me", from scratch

Two families of questions show up in almost every product: *"which documents contain these
words, best first?"* and *"what is near this point?"*. Neither can be answered by the B-tree
of an ordinary database at scale, and both are answered by the same trick: **build an index
whose keys are the thing you query by** (terms, prefixes, cells of the planet), precompute
as much as possible at write time, and pay with write amplification, staleness and memory.
You build every piece with the standard library: an inverted index with compression, BM25
and WAND, Lucene-style segments, a sharded cluster with scatter-gather, a typeahead trie,
geohash, a quadtree, Hilbert curves and a moving-driver grid. No Lucene, no Elasticsearch, no
PostGIS: you see every line, and `search_check.py` proves every fast path equal to brute force.

> **Prerequisite:** [`../storage_engines/`](../storage_engines/) (immutable segments and
> compaction are the LSM idea applied to text), [`../partitioning/`](../partitioning/)
> (sharding, routing, hot spots), [`../caching/`](../caching/) (typeahead is mostly a cache),
> [`../estimation/`](../estimation/) (fan-out and tail latency). Helpful:
> [`../stream_processing/`](../stream_processing/) for the freshness pipelines of sections 8 and 9.
>
> **Used by:** [`../interviews/08-typeahead.md`](../interviews/08-typeahead.md),
> [`../interviews/12-ride-hailing.md`](../interviews/12-ride-hailing.md),
> [`../interviews/13-proximity-service.md`](../interviews/13-proximity-service.md),
> [`../interviews/22-search-engine.md`](../interviews/22-search-engine.md).

## Files

| File | What it teaches |
|------|-----------------|
| `inverted_index.py` | The analyzer (`tokenize`: lowercase, split, stop words, a tiny stemmer); `InvertedIndex` with positions; `varint_encode`/`encode_postings` (delta + LEB128 varint) and `block_packed_bytes` (128-doc frame-of-reference bit packing, Lucene's idea); `intersect_linear`, `intersect_skips`, `intersect_gallop`; `boolean(must, should, must_not)`; `phrase()`; BM25 (`bm25_term`), `top_k` with a size-k min-heap and `top_k_wand` (WAND early termination); `Segment`, `merge_segments`, `SegmentedIndex` (buffer → `refresh()` → immutable segments, tombstone deletes, a merge policy); a Zipf corpus generator. |
| `distributed_search.py` | `Cluster`: document-partitioned shards with hash or custom (topic) routing, `global_stats` (the "DFS" round trip), scatter-gather and `merge_top_k`; local vs global IDF; `simulate_fanout` (tail latency of waiting for the slowest shard, with and without hedged requests); `term_partition_cost`. |
| `trie.py` | `TopKTrie`: every node caches the top-k completions below it, updated bottom-up from the children's caches on any count change; `suggest_uncached` (the naive subtree walk, with nodes visited); `PrefixHashTable` (prefix → top-k, one GET per keystroke); a Zipf query log. |
| `geohash.py` | `encode`/`encode_trace` (bit interleaving), `decode`/`bbox`, `cell_size_m` (the precision table), `neighbor`/`neighbors` with antimeridian wrap, `cover_circle` (every cell intersecting a circle), `choose_precision` + `nearby_3x3`, `GeohashIndex` (points under 12-char keys in a sorted array, a prefix = a key range), `haversine_m`. |
| `quadtree.py` | `QuadTree`: insert with split on overflow, remove, `range_rect`, `range_circle`, best-first `knn` with a priority queue; `clustered_points` (a city with downtowns and suburbs). |
| `space_curves.py` | `z_index` (Morton/Z-order: what geohash is) vs `hilbert_index`/`hilbert_xy` (what S2 uses); `ranges_for_rect` (key-range seeks per query); `max_jump` (locality). |
| `driver_index.py` | `GridIndex` for moving points: O(1) `update` that only touches cell sets on a cell change, `radius`, ring-search `knn`; `simulate` (drivers moving every 4 s) and `p_cross_formula` (the closed form for cell-change churn). |
| `search_check.py` | 32 checks: every index vs a brute-force scan, formula or invariant, plus five negative controls (local IDF, a stale trie cache, a single-cell geo search, Z-order jumps, deleted docs skewing scores). ~11 s measured on a busy shared machine (faster when idle). |
| `geo_visual.py` | Step-by-step terminal walkthrough: the Eiffel Tower's coordinates become `u09tun` bit by bit, then a 500 m "near me" query over the 3x3 cells, and what a single-cell search misses. |
| `make_figures.py` → `images/` | Draws every figure in this README from the code above (~75 s). |

### Suggested order

1. Read sections 1–2 (why a database `LIKE` cannot do search; the analyzer).
2. Run `python search_geo/inverted_index.py` (~10 s): a tiny index of 14 sentences, then a
   20,000-document corpus. Read sections 3–5 with its output next to you; read
   `inverted_index.py` from `varint_encode` down to `top_k_wand`.
3. Read section 6 and the `SegmentedIndex` class (numbers: step 5 of the same script).
4. Read section 7 and run `python search_geo/distributed_search.py` (~10 s): global vs local
   IDF, the fan-out tail, term partitioning.
5. Read section 8 (ranking and indexing pipelines; no code, two diagrams).
6. Read section 9 and run `python search_geo/trie.py` (~2 s).
7. Run `python search_geo/search_check.py`: everything so far, checked against brute force.
8. Read sections 10–11, then run `python search_geo/geo_visual.py` and press Enter through the
   five steps. Run `python search_geo/geohash.py` for the precision table.
9. Read sections 12–13 with `python search_geo/quadtree.py` and
   `python search_geo/space_curves.py` (~1 s each).
10. Read sections 14–15 and run `python search_geo/driver_index.py` (~2 s).
11. Read the case studies and the principal-level lens (sections 16–18), then answer the
    interview questions out loud and do the exercises.

Redraw the pictures with `python search_geo/make_figures.py`. Run everything from the repo
root; corpora are generated (Zipf pseudo-words) or embedded, nothing is downloaded.

---

## 1. Why search needs its own index

**The problem.** You have 100 million product descriptions in Postgres and a user types
`wireless noise cancelling headphones`. `WHERE description LIKE '%wireless%'` cannot use a
B-tree (the pattern does not start at the beginning of the value), so the database scans
every row. At ~1 KB per row that is 100 GB; at 2 GB/s of sequential read that is
**50 seconds per query**, and it still does not rank results, ignore case and plurals, or
match "headphone" to "headphones".

**The mechanism.** Invert the relationship once, at write time:

```
forward:   doc 0 -> [load, balanc, spread, request, acros, many, serv]
           doc 12 -> [load, balanc, check, serv, health, remove, fail, serv]
inverted:  "serv"  -> [(0, [6]), (1, [4]), (3, [4]), (12, [3, 7])]     doc ids + positions
           "load"  -> [(0, [0]), (2, [7]), (12, [0])]
```

(These are real postings: `python search_geo/inverted_index.py` prints them for the 14 sample
sentences in `SAMPLE_DOCS`.) A query now reads only the postings of its 3–4 terms. A term
that appears in 0.1% of 100M documents has a 100,000-entry postings list: at ~1 byte per
entry after compression (section 3) that is 100 KB, read in well under a millisecond from
RAM. **The query cost now scales with the size of the answer, not with the size of the
corpus.** Everything else in sections 2–8 refines this: smaller postings, faster
intersections, better ranking, cheaper updates, and many machines.

```mermaid
flowchart LR
    subgraph Write["Write path (indexing)"]
        D["Document"] --> A["Analyzer<br/>tokenize, lowercase,<br/>stop words, stem"]
        A --> P["Postings<br/>term -> doc ids + positions"]
        P --> S["Segment<br/>immutable, compressed"]
    end
    subgraph Read["Read path (query)"]
        Q["Query text"] --> A2["SAME analyzer"]
        A2 --> L["Look up each term"]
        L --> I["Intersect / union<br/>postings"]
        I --> R["Score BM25<br/>keep top k"]
    end
    S -.-> L
```

**When not to build one:** for small data or exact/prefix matches on one column, a B-tree,
Postgres `tsvector`/GIN or SQLite FTS5 in the database you already run is simpler and
transactionally consistent; a search cluster is a second copy with its own failure modes.

## 2. Text analysis: tokenize, normalize, stem

**The problem.** "Servers", "server" and "SERVER" must match; "the" must not match everything;
"C++" must survive (our toy analyzer fails that one). The index can only match what the analyzer produced: the analyzer *is*
your recall. It is a chain applied identically at index time and query time:

```python
# inverted_index.py
def tokenize(text: str) -> List[str]:
    words = re.findall(r"[a-z0-9]+", text.lower())
    return [stem(w) for w in words if w not in STOP_WORDS]
```

`tokenize('The servers are checking health')` → `['serv', 'check', 'health']`. Our `stem` is a
ten-suffix stripper you can read (it turns "across" into "acros": stemmers are crude); production engines use Porter/Snowball stemmers or
lemmatizers per language, ICU segmentation for scripts without spaces (Chinese, Japanese,
Thai), ASCII folding (`café` → `cafe`), synonyms, and per-field analyzers (never stem an
`email` field).

| Choice | Gains | Costs | Use when |
|---|---|---|---|
| Stemming | recall: plurals and tenses match | precision: `university`/`universe` can collide | natural-language fields |
| Stop-word removal | smaller index, faster ORs | "to be or not to be" vanishes; many engines keep them and rely on low IDF | huge indexes |
| Edge n-grams (`hea`, `heal`) | prefix search inside the engine | many more postings | search-as-you-type on short fields |
| Synonyms at query vs index time | no reindex vs fast queries | slower queries vs reindex on every change | evolving vs stable lists |

**The rule that bites:** changing the analyzer changes the terms, so every document must be
**reindexed** (section 8 shows how without downtime). An index/query analyzer mismatch is the
#1 "search returns nothing" bug.

## 3. Postings and compression: delta + varint, bit packing

**The problem.** Postings are the bulk of the index. 20,000 synthetic documents with a Zipf
vocabulary (`synthetic_corpus` in `inverted_index.py`: 1,350,276 tokens, 5,000 terms,
1,002,364 postings) take 4.01 MB as 32-bit doc ids and **13.44 MB** with term frequencies and
positions. Scale that to a web index and the postings no longer fit in RAM, and every query
becomes disk-bound.

**The mechanism.** Postings are sorted, so store **gaps** (deltas) instead of ids: a term in
half the documents has gaps around 2. Then store each gap in as few bytes as it needs with a
**varint** (LEB128: 7 data bits per byte, the high bit says "more bytes follow"):

```python
# inverted_index.py
def varint_encode(n: int, out: bytearray) -> None:
    while n >= 0x80:
        out.append((n & 0x7F) | 0x80)
        n >>= 7
    out.append(n)
```

Varint has a floor: a gap of 1 still costs 8 bits. **Frame-of-reference bit packing** removes
it: cut the gaps into blocks of 128, find the largest gap's bit width $b$, store all 128 in
$b$ bits each (`block_packed_bytes`). This is the idea behind Lucene's postings format (blocks
of 128 packed integers since Lucene 4.1) and PForDelta, which additionally stores the few
outliers of a block as exceptions so one huge gap does not inflate the width of all 128.

Measured on the 20,000-document corpus (`python search_geo/inverted_index.py`):

| Encoding | Doc ids only | ids + tf + positions |
|---|---|---|
| raw 32-bit integers | 4.01 MB (32 bits/posting) | 13.44 MB |
| delta + varint | 1.19 MB (**3.37x**, 9.5 bits/posting) | 3.57 MB (**3.76x**) |
| delta + 128-block bit packing | 0.92 MB (**4.35x**) | — |

| Term (rank by df) | df | varint bits/id | bit-packed bits/id |
|---|---|---|---|
| rank 1 | 19,803 | 8.00 | 1.75 |
| rank 10 | 9,918 | 8.00 | 3.76 |
| rank 100 | 1,455 | 8.00 | 6.63 |
| rank 1,000 | 148 | 11.35 | 9.84 |

![Postings compression](images/postings_compression.png)

**What to look at:** left, each dot is one term. The black line at 32 bits is what you pay
without compression. Varint (blue) bottoms out at exactly 8 bits for every term with
df above ~500: its one-byte floor. Bit packing (orange) keeps falling to under 2 bits for the
most common term, and hugs the dashed line, the **entropy of random gaps**
$H(q)/q$ with $q = df/N$, the best any coder can do if documents containing the term are
spread at random: for $q = 0.5$ it is 2 bits, for $q = 0.001$ about 11.4 bits
($\log_2(1/q) + \log_2 e$). Right, whole-index totals: compression shrinks the index 3.4–4.4x,
which is the difference between "fits in RAM" and "doesn't".

**Beyond bytes, decoding speed is query latency:** Google's "group varint" (one length tag
per four integers, Jeff Dean's WSDM 2009 keynote) and SIMD bit-unpacking (Lemire & Boytsov,
2015) exist to decode faster than memory can deliver. **When not to compress hard:** small or
write-heavy structures (the in-memory buffer of section 6) stay simple and uncompressed.

## 4. Boolean and phrase queries: intersecting postings fast

**The problem.** `wireless AND headphones` is the intersection of two sorted lists. If
"wireless" is in 148 documents and "headphones" in 9,918, a two-pointer merge walks both
lists: ~10,000 steps to find 84 matches. Most of that walking is wasted on the long list.

**The mechanism.** Three intersection algorithms, all in `inverted_index.py`, all checked
equal to Python's set intersection over 300 random pairs:

| Algorithm | How | Steps, rare (148) AND common (9,918) | Best when |
|---|---|---|---|
| `intersect_linear` | two pointers, advance the smaller | 9,977 | lists of similar length |
| `intersect_skips` | every $\sqrt{n}$ entries a skip pointer; jump whole blocks that end below the target | 5,763 | on-disk postings read block by block |
| `intersect_gallop` | for each id of the short list, exponential then binary search in the long one: $O(m \log(n/m))$ | **1,347** | very different lengths (the common case) |

Two rules make real engines fast: **intersect the rarest lists first** (`boolean()` sorts the
`must` lists by length) and **skip, don't scan** (Lucene's multi-level skip data makes
`advance(target)` cheap, so `rare AND common` costs about the same as `rare`).

**Semantics.** `boolean(must, should, must_not)` follows Lucene's `BooleanQuery`: every
`must` term, else at least one `should`; never a `must_not`. OR is a k-way merge (or a union
of sets); NOT is a filter on the result, never a starting point (`NOT x` alone means "almost
every document").

**Phrase queries** need positions. `"load balancer"` = documents containing both terms, where
some position $p$ of `load` has $p+1$ in the positions of `balanc`:

```python
# inverted_index.py, InvertedIndex.phrase
for doc in self.boolean(must=terms):
    pos_sets = [set(self._positions_of(t, doc)) for t in terms]
    if any(all(p + i in pos_sets[i] for i in range(1, len(terms))) for p in pos_sets[0]):
        out.append(doc)
```

On the sample documents, `phrase 'load balancer'` → `[0, 12]` and `phrase 'balancer load'` →
`[]`. The check compares 300 phrases against a substring scan of every document.

**The cost of positions:** they are most of the index (13.44 vs 4.01 MB raw above); common
phrases are sped up with shingles (word pairs indexed as terms). **When not to index them:**
fields never phrase-queried (ids, tags); Elasticsearch sets this per field.

## 5. Ranking: from TF-IDF to BM25, top-k with a heap, and WAND

**The problem.** A query with two common words matches millions of documents. The user looks
at ten. You need a score that puts the right ten first, and an algorithm that finds those ten
without fully scoring millions.

**TF-IDF** (tf x $\log(N/df)$) has two flaws visible in the figure below: repeating a word 20
times scores 20x (spam wins), and long documents match more just by being long.

**BM25** (Robertson et al., the default in Lucene since 6.0 and in Elasticsearch since 5.0)
fixes both:

```math
\text{score}(q, d) = \sum_{t \in q} \text{idf}(t) \cdot \frac{tf_{t,d} \cdot (k_1 + 1)}{tf_{t,d} + k_1 \cdot \left(1 - b + b \cdot \frac{|d|}{\text{avgdl}}\right)}
\qquad
\text{idf}(t) = \ln\left(1 + \frac{N - df_t + 0.5}{df_t + 0.5}\right)
```

```python
# inverted_index.py
def bm25_term(tf, df, dl, avgdl, n_docs, k1=K1, b=B):
    norm = k1 * (1.0 - b + b * dl / avgdl)
    return bm25_idf(df, n_docs) * tf * (k1 + 1.0) / (tf + norm)
```

**Worked example** (the 14 sample documents, query `inverted index search` → terms
`invert, index, search`; $N = 14$, avgdl $= 102/14 = 7.29$). Document 4 ("A search engine builds
an inverted index of every term") has 7 terms, each query term once:

- norm $= 1.2 \cdot (1 - 0.75 + 0.75 \cdot 7/7.29) = 1.165$, so each tf=1 term gets
  $\text{idf} \cdot 2.2 / 2.165 = 1.016 \cdot \text{idf}$
- idf(invert) = idf(search) $= \ln(1 + 12.5/2.5) = \ln 6 = 1.792$ (df = 2);
  idf(index) $= \ln(1 + 11.5/3.5) = 1.455$ (df = 3)
- score $= 1.016 \cdot (1.792 + 1.455 + 1.792) = 5.121$, which is exactly what
  `small.top_k(q, 3)` prints: `[(4, 5.121), (5, 3.3), (13, 1.723)]`.

![BM25 shape](images/bm25_shape.png)

**What to look at:** left, TF-IDF grows linearly with tf (20 repetitions = 20x the score)
while BM25 saturates at $\text{idf} \cdot (k_1+1)$: with the default $k_1 = 1.2$ the 20th
occurrence adds almost nothing, and most of the gain is in the first 2–3. $k_1$ is the
"how much does repetition matter" knob. Right, the length norm at tf = 3: with $b = 0$ length
is ignored; with the default $b = 0.75$ a document 5x longer than average scores 46% less
than an average-length one (3.90 vs 7.24), and a very short one 24% more (8.96 at 0.1x). Short fields (titles) want small $b$; long bodies
want large $b$.

**Top-k with a heap.** `top_k` accumulates scores term-at-a-time, then keeps the best $k$ in a
size-$k$ min-heap: $O(M \log k)$ instead of sorting all $M$ matches. The key `(score, -doc)`
breaks ties by doc id; that total order lets the check match a brute-force sort exactly and
makes the distributed merge (section 7) reproducible.

**WAND: don't score what cannot win.** Each term has an upper bound on its contribution
(BM25 with the term's max tf and the shortest document containing it; Lucene stores such
"impacts" per block of postings). Walk documents in id order with one cursor per term:

```python
# inverted_index.py, top_k_wand (one iteration)
cursors.sort(key=lambda c: c[0][c[1]])              # by current doc id
theta = heap[0][0] if len(heap) == k else -1.0       # the score to beat
acc, pivot = 0.0, -1
for i, c in enumerate(cursors):
    acc += c[2]                                      # sum of upper bounds
    if acc >= theta - 1e-9:
        pivot = i
        break
```

No document before the pivot document can beat $\theta$ (only the cursors before the pivot
point at it, and their bounds sum below $\theta$), so those cursors jump straight to it.
Measured: on 50 two-term queries (one common, one rarer term) over the 20,000-document corpus,
WAND fully scored **13.4%** of the 341,553 matching documents (`inverted_index.py` step 4); on
the check's random 1–4 term queries, 57%. The more skewed the term weights, the more it
skips. Lucene 8 (2019) shipped **block-max WAND** (Ding & Suel, 2011: an upper bound per
block of 128 postings, not per term) and Elasticsearch 7 stopped counting all hits by
default (`track_total_hits` defaults to 10,000) precisely so this skipping can happen: an
exact total hit count forces you to visit every match.

**When BM25 is not enough:** it sees only words, not synonyms, quality or location; that is
the job of the later ranking stages (section 8).

## 6. Segments: how a search index takes writes

**The problem.** Compressed, sorted postings are terrible to update in place: inserting doc
5,000,001 into the middle of a varint stream means rewriting it. Yet users expect a new
product or tweet to be searchable within about a second.

**The mechanism** is the LSM tree of [`../storage_engines/`](../storage_engines/) applied to
postings, and it is exactly how Lucene works:

```mermaid
flowchart LR
    W["add / update / delete"] --> B["In-memory buffer<br/>NOT searchable"]
    W --> T["Translog<br/>append-only, for durability"]
    B -->|"refresh, every 1 s by default"| S1["New small segment<br/>searchable, not yet fsynced"]
    S1 -->|"flush / commit"| D["Segments fsynced to disk<br/>translog truncated"]
    S1 --> M["Merge policy<br/>merge similar-size segments,<br/>drop deleted docs"]
    D --> M
    M --> BIG["Fewer, larger segments"]
```

- **Immutable segments:** written once, never changed: no reader locks, compressible, cacheable.
- **Refresh = near-real-time:** `refresh()` turns the buffer into a searchable segment without
  an fsync; Elasticsearch does it every second by default (`refresh_interval`). Durability
  comes from the translog, not the refresh.
- **Deletes are tombstones** in a per-segment bitmap; an **update = delete + add**
  (`SegmentedIndex.add`).
- **Merges** rewrite segments into one, dropping deleted docs (`merge_segments`); Lucene's
  default `TieredMergePolicy` merges similar sizes, like size-tiered compaction.

Measured (`inverted_index.py` step 5): 3,000 adds with a refresh every 200 docs, then 300
updates, end in **4 segments** after **4 merges that rewrote 3,240 documents** (write
amplification > 1 even at this toy scale). Before the final merge, 240 tombstoned documents
still sit inside segments and BM25 uses $N = 3{,}240$ instead of 3,000.

**The scoring surprise.** Deleted documents stay in the postings until merged, so they still
count in $df$ and $N$. In the check (1,500 random adds, updates and deletes, 82 tombstones in 3
segments) **all 60/60** top-10 score lists differ from a fresh index of the live documents;
after `force_merge` every one matches exactly. In production: "scores changed but nobody
changed the data" (a merge ran).

**Knobs:** a shorter refresh interval means fresher results but tiny segments and more merging;
during bulk loads use 30 s or `-1`, as Elasticsearch's indexing-speed guide recommends. More
segments per tier mean cheaper writes and slower queries (one lookup per segment).

**When not to use this design:** for read-your-writes on a user's own data, refresh on that
write (`refresh=wait_for`), merge in the newest items from the primary database, or make the
second of staleness explicit in the product.

## 7. Distributed search: sharding, scatter-gather, global IDF and the tail

**The problem.** One machine holds a few hundred GB of index and a few thousand queries per
second; bigger indexes need many machines. How do you cut an inverted index into pieces?

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Document-partitioned** | each shard holds all terms for a subset of docs; queries go to every shard | shards independent; only $k$ hits per shard travel; local writes | fan-out to every shard: the tail (below) | almost always (Lucene/Elasticsearch, Earlybird) |
| **Term-partitioned** | each shard holds the full postings of some terms | a 2-term query touches 2 machines | AND ships posting lists; hot terms = hot shards; one doc update touches many shards | rarely |
| **Doc-partitioned + routing** | route by tenant/user/region | fan-out of 1 for scoped queries | a huge tenant = a hot shard | multi-tenant SaaS, "search in this chat server" |

`term_partition_cost` puts a number on the AND problem: a three-term query on 16 machines
touches 3 and ships ~1 KB of compressed postings (dfs 62, 4,481 and 907 → 990 bytes) on an
8,000-document corpus, growing with the corpus; a doc-partitioned shard ships ten hits.

**Scatter-gather and the top-k merge.** The coordinator sends the query to every shard; each
returns its local top $k$; the coordinator merges:

```python
# distributed_search.py
def merge_top_k(lists, k):
    merged = heapq.merge(*lists, key=lambda h: (-h[1], h[0]))
    return [h for _, h in zip(range(k), merged)]
```

Why $k$ per shard is enough: if a document is in the global top $k$, at most $k-1$ documents
anywhere beat it, so at most $k-1$ on its own shard do: it is in its shard's top $k$. **Deep
pagination breaks this economy:** page 1,000 (`from=10000, size=10`) makes every shard return
10,010 hits, and on 20 shards the coordinator sorts 200,200 to return 10. That is why
Elasticsearch caps `from + size` at 10,000 by default (`index.max_result_window`) and offers
`search_after` (a cursor: "the 10 after this sort key").

**Global vs local IDF.** Each shard computes BM25 with its own $N$, avgdl and $df$, so
scores from different shards are not comparable. Measured on 8 shards of an 8,000-document
corpus (200 queries, `distributed_search.py`):

| Routing | Global stats (a "DFS" round trip first) | Local stats: identical top-10 | Local stats: mean overlap@10 |
|---|---|---|---|
| hash of doc id (shards of 999–1,002 docs) | **200/200 identical** | 0/200 | 0.77 |
| by topic (shards of 962–1,041 docs, skewed vocabularies) | **200/200 identical** | 31/200 | 0.68 |

With global statistics the merged ranking equals the single index exactly (checked for both
routings). With local statistics even random routing reorders almost every top-10 on small
shards, and topic routing loses a third of the right answers. Elasticsearch's default
`query_then_fetch` uses **local** statistics; `dfs_query_then_fetch` adds the round trip. With
random routing and millions of documents per shard local statistics converge, so the default
is fine for large indexes and wrong for small or custom-routed ones.

**The fan-out tail.** A scatter-gather query is as slow as its slowest shard. If each shard
call is slow with probability $p$, a query over $S$ shards is slow with probability

```math
P(\text{query slow}) = 1 - (1 - p)^{S} \qquad p = 1\%,\ S = 100:\ 1 - 0.99^{100} = 63\%
```

`simulate_fanout` gives each shard a log-normal ~10 ms latency plus a 1% chance of a 50–150 ms
hiccup (a GC pause, a merge, a cold page):

| Shards | p50 | p99 | P(≥1 slow) simulated / formula | p99 with hedging after 20 ms | extra requests |
|---|---|---|---|---|---|
| 1 | 11.0 ms | 74.4 ms | 0.012 / 0.010 | 29.2 ms | 1.7% |
| 16 | 16.8 ms | 155.7 ms | 0.145 / 0.149 | 35.2 ms | 1.3% |
| 64 | 22.8 ms | 160.0 ms | 0.468 / 0.474 | 39.1 ms | 1.3% |
| 256 | **133.9 ms** | 163.0 ms | 0.917 / 0.924 | 97.3 ms | 1.3% |

![Scatter-gather tail latency](images/scatter_gather_tail.png)

**What to look at:** left, p99 jumps to the hiccup level at 2 shards, and at 128–256 shards
even the **median** query hits a hiccup. Hedging (re-send to another replica after 20 ms, take
the first reply) cuts p99 from ~156 to ~35 ms at 16 shards for 1.3% extra requests, because both
copies are slow with probability $p^2 = 10^{-4}$; at 256 shards $256 \cdot 10^{-4} \approx 2.5\%$
of queries still see a double hiccup, more than p99 tolerates. (At 1 shard, p99 sits exactly on
the 1% boundary.) Right, formula vs simulation. See Dean & Barroso's "The Tail at Scale", and
[`../estimation/`](../estimation/) and [`../reliability/`](../reliability/).

**Replicas** give read throughput, availability, and the second copy that hedging needs.
**Shard sizing:** many small shards multiply fan-out; a few huge ones make recovery slow
(Elastic's guidance is on the order of tens of GB per shard). Naturally scoped queries (one
tenant, one mailbox, one city) should route to one shard instead of fanning out.

## 8. Ranking pipelines and the indexing pipeline

**Multi-stage ranking.** BM25 is a cheap first stage. Production search runs a funnel, where
each stage is ~10x more expensive per document and sees ~10x fewer documents:

```mermaid
flowchart LR
    Q["Query + user context"] --> R1["Retrieval<br/>BM25 over inverted index<br/>and/or ANN over embeddings<br/>~1,000s of candidates"]
    R1 --> R2["Light ranker<br/>features + GBDT or<br/>learning-to-rank<br/>~100s"]
    R2 --> R3["Heavy ranker<br/>neural cross-encoder or<br/>large model<br/>~10s"]
    R3 --> B["Business rules<br/>dedup, diversity,<br/>ads, filters"]
    B --> U["Top 10 to the user"]
```

- **Lexical retrieval** (this module) matches words; **semantic retrieval** embeds queries
  and documents with a *two-tower* model (query and document towers trained so relevant pairs
  have a high dot product; YouTube's 2016 recommender paper is the classic candidate
  generation + ranking split) and finds nearest vectors with an approximate nearest-neighbour
  index (HNSW, IVF-PQ). Many systems run both and fuse the lists (reciprocal rank fusion).
- **Features** for later stages (per-field BM25, freshness, popularity, CTR, distance,
  personalization) are often the real latency cost, hence the shrinking candidate counts.

**Vector retrieval in numbers.** A 768-dimension float32 embedding is 3 KB, so 100 million
documents are ~300 GB of raw vectors, and exact search costs
$10^8 \times 768 \approx 7.7 \times 10^{10}$ multiply-adds per query: approximate
nearest-neighbour (ANN) indexes trade recall for speed. **HNSW** (a layered proximity graph)
typically reaches 95–99% recall@10 in milliseconds but keeps every vector plus up to $2M$
neighbour ids per node in RAM ($M$, typically 16–64, is the graph degree), and its `ef_search`
knob trades recall for latency; **IVF-PQ** clusters the vectors and compresses each to tens of
bytes with product quantization (64 B instead of 3 KB with 64 one-byte codes), then re-ranks a
shortlist with the full vectors. Three traps interviewers probe: a filter ("in stock, in my
country") applied *after* ANN can return far fewer than $k$ results, so the index must filter
during traversal or pre-filter; an embedding-model upgrade re-embeds the whole corpus (a reindex
with the alias swap below); and recall must be *measured* against exact brute force on a sample,
exactly like every check in this module.

**The indexing pipeline.** The source of truth is usually a database; the index is a derived,
eventually consistent copy. Never dual-write from the application (a crash between the two
writes leaves them inconsistent forever). Use change data capture:

```mermaid
flowchart LR
    APP["App writes"] --> DB[("Primary DB")]
    DB -->|"WAL / binlog"| CDC["CDC connector<br/>e.g. Debezium"]
    CDC --> K["Log / queue<br/>partitioned by doc id"]
    K --> IX["Indexer workers<br/>enrich, join, batch"]
    IX -->|"bulk API, external version"| ES[("Search index<br/>alias: products")]
    BF["Backfill job<br/>full scan"] --> K
```

- **Order and idempotency:** partition the log by document id, and write with the source's
  version (Elasticsearch `version_type=external`) so a replayed or reordered old update cannot
  overwrite a newer one ([`../messaging/`](../messaging/)).
- **Freshness budget** = CDC lag + queue lag + bulk batching + refresh interval: seconds.
  Measure it end to end with a canary document written every minute.
- **Reindexing without downtime** (new analyzer, mapping or shard count): backfill a new index
  while the live stream also feeds it, verify, then atomically switch an **alias** from
  `products_v7` to `products_v8`; keep v7 for rollback.

**When not to build the pipeline:** if minutes of staleness are fine and the data is small, a
periodic full rebuild (bulk load + alias swap) is simpler and self-healing.

## 9. Typeahead: answering every keystroke

**The problem.** Search-as-you-type sends a request on (nearly) every keystroke: a 6-letter
query is ~6 requests, so typeahead QPS is several times search QPS, and each answer must
arrive before the next keystroke (an end-to-end budget on the order of 100 ms, so tens of ms
on the server). Scanning all queries that start with the prefix is too slow for short
prefixes: they match everything.

**The mechanism: a trie where every node caches its top-k.** `trie.py`:

```python
# trie.py, TopKTrie._recompute
cands = [s for child in node.children.values() for s in child.top]
if node.count > 0:
    cands.append((prefix, node.count))
cands.sort(key=rank_key)
node.top = cands[: self.k]
```

A node's top-k is the best $k$ of its own term plus its children's cached top-k lists: any term
in the subtree's top $k$ must be in its child subtree's top $k$. So `suggest(prefix)` walks
`len(prefix)` nodes and returns a precomputed list; `set_count` repairs the lists only on the
path from the changed term to the root, $O(\text{depth} \cdot \text{fanout} \cdot k)$.

```
suggest('s')  -> [('search', 90), ('system', 50), ('sync', 40)]
suggest('sy') -> [('system', 50), ('sync', 40), ('syntax', 35)]
after symbol += 45: suggest('sy') -> [('symbol', 55), ('system', 50), ('sync', 40)]
```

**Correctness under decrements.** The "obvious" incremental cache (update the changed term in
each ancestor's list, re-sort) is wrong when a count *drops*: the term that should replace it
was never cached, so nobody pulls it in. The check's `StaleTrie` does that and gets
47 of 2,460 prefix answers wrong after 3,000 random increments and decrements; `TopKTrie`
(recompute from the children) matches brute force on every prefix.

![Typeahead cost](images/typeahead_cost.png)

**What to look at:** left, nodes visited per keystroke for 400 queries from a 300,000-query
Zipf log (18,380 distinct, a 48,172-node trie). Uncached: the empty prefix walks all 48,172
nodes, one letter ~3,700, two ~750, three ~65: **the shortest prefixes, typed first and most
often, cost the most**. Cached: the prefix length (1–6 nodes). Right, memory: top 10 at every
node is 72,701 entries (1.5x the nodes); a prefix table for lengths 1–4 is ~28k entries, with
longer prefixes falling back to the trie (`PrefixHashTable.suggest` returns `None`).

**Scaling it out.**

| Concern | Technique |
|---|---|
| Serving | the top-k map for a market often fits in RAM (millions of prefixes x 10); replicate it, or a KV store (`prefix -> top10`) behind a cache |
| Sharding | by prefix range keeps a keystroke on one shard but is skewed (`s...` vastly outnumbers `x...`): split hot ranges, or hash the full prefix |
| Freshness | stream-count queries over decayed windows; rebuild or patch the map every few minutes so trending queries appear fast |
| Personalization | merge global top-k with the user's recent queries and a per-country/language list at request time, not per-user tries |
| Safety and client | denylist offensive or removed suggestions; debounce ~50–100 ms, cache per prefix in the browser, CDN-cache 1–2 character prefixes |

```mermaid
flowchart LR
    U["Search box"] -->|"prefix"| API["Typeahead service<br/>prefix -> top k in RAM"]
    U -->|"submitted queries"| LOG["Query log topic"]
    LOG --> AGG["Stream aggregation<br/>count per query,<br/>windowed, decayed"]
    AGG --> BUILD["Builder<br/>filter, rank, top k<br/>per prefix"]
    BUILD -->|"new snapshot<br/>every few minutes"| API
```

**When not to use a trie.** For prefix search over a field of an existing search index
(product names), an edge-n-gram analyzer or Lucene's completion suggester (an FST in memory)
is less to operate. For fuzzy typo-tolerant matching, you need edit-distance automata or
n-gram similarity, not an exact-prefix trie. See [`../interviews/08-typeahead.md`](../interviews/08-typeahead.md).

## 10. Why "near me" needs its own index

**The problem.** "Restaurants within 1 km of (48.8584, 2.2945)." The obvious schema is a
table with `lat` and `lng` columns and a B-tree on each (or on `(lat, lng)`):

```sql
SELECT id FROM places
WHERE lat BETWEEN 48.8494 AND 48.8674 AND lng BETWEEN 2.2808 AND 2.3082;
```

A B-tree orders by one key. The `lat` range selects a **band 2 km tall around the entire
planet**; the `lng` condition is only a filter on that band (in a composite `(lat, lng)`
index the second column helps only among rows with *equal* `lat`). With, say, 200 million
places spread over ~120 degrees of populated latitude, the band holds about
$200\text{M} \cdot 0.018/120 = 30{,}000$ rows, to return the few dozen in the box: ~1,000x more
reads than necessary, and far worse on bands that cross dense regions. Two single-column
indexes combined with a bitmap AND still read both bands.

**The fix** is a key whose *one-dimensional* order keeps *two-dimensional* neighbours close,
so "nearby" becomes "a few key ranges" in any sorted store (B-tree, LSM, Redis sorted set,
Bigtable/DynamoDB row keys). Three ways to get one: **space-filling curves over a fixed grid**
(geohash = Z-order, S2 = Hilbert; sections 11 and 13), **adaptive trees** (quadtrees,
section 12), and **multi-dimensional trees** inside the database (R-trees in PostGIS, BKD trees
in Lucene).

## 11. Geohash: a Z-order curve you can read

**The mechanism.** Binary-search the longitude and the latitude alternately; each halving is
one bit (1 = upper half); interleave the bits starting with longitude; read them 5 at a time
as base-32 characters (the alphabet `0123456789bcdefghjkmnpqrstuvwxyz` drops a, i, l, o).
`python search_geo/geo_visual.py` does it for the Eiffel Tower step by step:

```
bit 0  lng in [-180, 180): 2.2945 >= 0       -> 1
bit 1  lat in [ -90,  90): 48.8584 >= 0      -> 1
bit 2  lng in [   0, 180): 2.2945 >= 90      -> 0
bit 3  lat in [   0,  90): 48.8584 >= 45     -> 1
bit 4  lng in [   0,  90): 2.2945 >= 45      -> 0      bits 11010 = 26 -> 'u'
...                                                     u09tun (6 chars, 30 bits)
```

The check verifies the encoder against the reference vectors from the original geohash
description (`u4pruydqqvj` for (57.64911, 10.40744); `ezs42` decodes to about (42.605, −5.603)).

**The precision table.** $p$ characters = $5p$ bits: $\lceil 5p/2 \rceil$ for longitude and
$\lfloor 5p/2 \rfloor$ for latitude. Cell height $= 180°/2^{\text{lat bits}}$, width
$= 360°/2^{\text{lng bits}}$; at the equator one degree is 111.32 km
(`python search_geo/geohash.py`):

| Length | Bits (lat, lng) | Width x height at the equator | Typical use |
|---|---|---|---|
| 1 | 2, 3 | 5,009 km x 5,009 km | continent |
| 2 | 5, 5 | 1,252 km x 626 km | |
| 3 | 7, 8 | 156.5 km x 156.5 km | region |
| 4 | 10, 10 | 39.1 km x 19.6 km | metro area |
| 5 | 12, 13 | **4.9 km x 4.9 km** | "nearby" for a 1–5 km search |
| 6 | 15, 15 | **1.2 km x 0.61 km** | neighbourhood, ~500 m search |
| 7 | 17, 18 | 153 m x 153 m | street block |
| 8 | 20, 20 | 38.2 m x 19.1 m | building |
| 9 | 22, 23 | 4.8 m x 4.8 m | |
| 12 | 30, 30 | 3.7 cm x 1.9 cm | (a stored key: plenty of precision) |

Width shrinks with $\cos(\text{lat})$: at Paris (48.86° N) a length-5 cell is 3.2 km x 4.9 km
and a length-6 cell 805 m x 611 m. Near the poles cells become slivers; that distortion is the
main geometric weakness of any lat/lng grid.

**The edge problem.** A shared prefix means "close", but close does not mean a shared prefix.
Two points 1.4 m apart on either side of the Greenwich meridian (51.4779, ∓0.00001) encode as
`gcpuzgrb` and `u10hb520`: **common prefix length 0**. The same happens at the equator and
along every cell edge at every level, so a geohash query always reads the cell **and its 8
neighbours**. `neighbors()` steps one cell from the centre in each direction, wraps longitude
across ±180° (Fiji's neighbours have unrelated prefixes) and returns `None` beyond a pole.

**The 3x3 query.** Pick the finest precision whose cell is at least as tall *and* wide (in
degrees at this latitude) as the circle's half-extent; then a circle around any point of the
centre cell stays inside the 3x3 block:

```python
# geohash.py, choose_precision
for p in range(1, max_precision + 1):
    h, w = cell_size_deg(p)
    if h >= dlat and w >= dlng:
        best = p
```

For 500 m at the Eiffel Tower that is precision 6; for 1 km precision 5 (a precision-6 cell
is only 611 m tall). Each cell is one key range (`GeohashIndex.prefix_scan` bisects a sorted
list of 12-character keys, like a B-tree range scan); candidates are then filtered by exact
haversine distance.

![Geohash cells around the query](images/geohash_grid.png)

**What to look at:** 1,500 synthetic points around the Eiffel Tower and the precision-6 grid.
The orange 3x3 block holds all **138 hits** within 500 m (red) but also 583 candidates that
are farther (blue): the 3x3 block is ~2.4 km x 1.8 km to cover a 1 km-wide circle. The
centre cell `u09tun` alone holds only **67 of the 138**; the query point sits near the
cell's south-east corner, so half the circle spills into the neighbours. The check measures the
same thing over 140 random queries: a single-cell search has **recall 0.61** (2,204 points
missed), the 3x3 search and the exact cover both match brute force exactly.

**Exact covers trade seeks for reads.** `cover_circle` lists every cell at a chosen
precision that intersects the circle: finer cells waste fewer candidates but each is a seek.

![Geohash query cost vs precision](images/geo_query_cost.png)

**What to look at:** 60,000 points around Paris; radius 1 km (blue) and 5 km (orange). Left:
seeks grow toward 32x per character once cells are smaller than the circle (1 km: 3 cells
at precision 5, 16 at 6, 238 at 7, 6,766 at 8). Right: candidates read fall toward the true hit
count (813 for 1 km): 10,934 at precision 5, 2,068 at 6, 938 at 7. The stars are the 3x3
method: 9 seeks but **26,499 candidates** for the 1 km query (33x the hits). The sweet spot is
where the circle spans a few cells (precision 6–7 here: 16–238 seeks, 1.15–2.5x the hits).
Real libraries pick it the same way: S2's `RegionCoverer` takes `max_cells` (default 8) and
a level range. In the check, a cover one precision finer than the 3x3 choice reads 3.3x fewer
candidates (8,803 vs 29,169 over 140 queries).

**When not to use geohash:** polygons need real geometry (R-trees, S2 coverings); high
latitudes suffer from distortion; a native spatial index (PostGIS, Elasticsearch `geo_point`,
MongoDB `2dsphere`) is simpler when you have one. Geohash shines on a plain sorted KV store,
or as a cell id to shard, cache or aggregate by.

## 12. Quadtrees: cells that adapt to density

**The problem.** A fixed grid has one cell size for Manhattan and for the Sahara. Pick it small
and the desert is millions of empty cells; pick it large and a downtown cell holds thousands of
points that every query must scan.

**The mechanism.** Start with one square; when a leaf holds more than `capacity` points,
split it into four quadrants and push its points down (`QuadTree._split`). Dense areas get deep,
small leaves; sparse areas stay as one big leaf. Queries descend only into children whose
rectangle intersects the query.

![Quadtree vs fixed grid](images/quadtree.png)

**What to look at:** 6,000 points in a 100 x 100 km "city" with downtowns (80% of points) and
suburbs. With capacity 16 the quadtree has 919 leaves, depth 8, **no leaf over 16 points**; a
fixed 32 x 32 grid (1,024 cells) has a fullest cell of **291 points** and a long overloaded tail
(right, log scale). On 20,000 points (`quadtree.py`): 2,830 leaves, depth 9 (smallest cell
195 m), while a 64 x 64 grid has 1,152 empty cells and a fullest cell of 253.

**k-nearest neighbours, best-first.** Put the root in a priority queue keyed by the minimum
possible distance from the query to its rectangle. Pop: a node pushes its children (keyed by
their rectangle distance) or its points (keyed by true distance); a *point* that pops is
provably the next nearest, because nothing left in the queue can be closer.

```python
# quadtree.py, QuadTree.knn (core)
dist, kind, key, item = heapq.heappop(heap)
if kind == 1:
    out.append((key, dist))                 # a point: next nearest, guaranteed
elif item.children is not None:
    for child in item.children:
        heapq.heappush(heap, (min_dist_to_rect(qx, qy, child.rect), 0, counter, child))
```

Finding the 5 nearest of 20,000 points took 14 heap pops. The check compares range and kNN
results against brute force for 200 queries after moving and deleting a seventh of the points.

**When not to use a quadtree:** for constantly moving points (section 15: splits and merges on
every move are churn you don't need), or when the index must live in a store that only knows
sorted keys; a geohash cell id is computable from coordinates alone, a quadtree leaf needs the
tree. A geohash is literally a quadtree of fixed depth in Z-order (2.5 levels per character).

## 13. S2, H3 and the Hilbert curve

**Why Hilbert.** Each contiguous run of curve positions inside a query region is one
key-range seek. Z-order (geohash) jumps from the end of one quadrant to the start of the next;
Hilbert never jumps: consecutive positions are always adjacent cells.

![Z-order vs Hilbert](images/space_curves.png)

**What to look at:** left and middle, the two curves on an 8 x 8 grid (green start, red end);
the red 3x3 query needs 5 key ranges on Z-order and 4 on Hilbert. On a 64 x 64 grid,
**2,047 of 4,095** Z-order steps land on a non-adjacent cell (jumps up to 64 cells), Hilbert
**none** (`space_curves.py`). Right, mean ranges per random square query: 2.6 vs 1.9 (side 2),
6.1 vs 3.9 (4), 13.8 vs 7.7 (8), 29.0 vs 15.5 (16): Hilbert needs about half the seeks.

**Google S2** projects the sphere onto a cube, puts a quadtree on each of the 6 faces and orders
cells along a Hilbert curve. A cell id is a 64-bit integer (3 face bits, then 2 bits per level,
levels 0–30), so containment and ranges are integer comparisons. Average area = Earth's surface
($5.1 \times 10^{8}$ km²) $/ (6 \cdot 4^{L})$: level 12 ≈ 5 km², level 30 ≈ 0.74 cm². The cube is
far less distorted near the poles than a lat/lng grid.

**Uber H3** tiles the sphere with hexagons on an icosahedron: 16 resolutions; resolution 0 has
122 cells (110 hexagons + 12 unavoidable pentagons) and each finer one ~7x more, so area
$\approx 5.1 \times 10^{8} / (122 \cdot 7^{r})$ km²: ≈ 5 km² at resolution 7, ≈ 0.1 km² at 9.
Hexagons have **6 neighbours at equal centre distance** (a square grid has 4 at 1 and 4 at
$\sqrt 2$), so rings, smoothing and flows are uniform: ideal for supply/demand aggregation
(case study 16.5). The price: 7 hexagons don't exactly tile their parent, so the hierarchy is
approximate.

| Index | Cells | Hierarchy | Neighbours | Strength | Weakness |
|---|---|---|---|---|---|
| Geohash | lat/lng rectangles, Z-order | exact, 32 children | 8 unequal; ±180°, poles | readable; any sorted KV store; Redis GEO | distortion, jumps |
| Quadtree | adaptive squares | exact, 4 children | irregular | density-adaptive | needs the tree; churn |
| S2 | cube-face quads, Hilbert | exact, 4 children | 4 edge | low distortion, coverings, 64-bit ids | opaque ids |
| H3 | hexagons (+12 pentagons) | approximate, ~7 | 6 equidistant | rings, analytics | approximate containment |
| R-tree (PostGIS) | data bounding boxes | data-driven | n/a | polygons, joins, in-DB | not a shard key |
| BKD (Lucene points) | k-d blocks on disk | data-driven | n/a | fast static ranges | rebuilt by merges |

## 14. Radius and k-nearest search in practice

**Radius search:** choose a cell level from $r$ (section 11), cover, range-scan each cell,
filter by exact distance (haversine; the ellipsoid only below 0.5% error), sort by distance or
a ranking score. **k-nearest:** the radius is unknown, so **expand** (double the radius until
$k$ results, 1–3 rounds in practice), **ring-search** a grid (`GridIndex.knn`, section 15) or go
**best-first** on a tree (section 12). Two subtleties interviewers probe: a point in ring 1 can
be farther than one in ring 2's corner, so "found $k$" is not a stopping rule; and "nearest"
usually means *travel time*, so production re-ranks geometric candidates with a routing engine.

| Store | Geo index | Notes |
|---|---|---|
| Redis | `GEOADD`/`GEOSEARCH`: a sorted set scored by a 52-bit geohash | in memory; one key = one shard, shard by region yourself |
| PostgreSQL + PostGIS | GiST (R-tree), `ST_DWithin` | polygons, joins, transactions |
| Elasticsearch / OpenSearch | `geo_point` on Lucene BKD trees | geo filter + text + ranking in one query |
| DynamoDB / Bigtable / Cassandra | none: key = geohash or S2 prefix + id | you implement the covering (AWS published a geohash library for DynamoDB) |

**Read-mostly places** ([`../interviews/13-proximity-service.md`](../interviews/13-proximity-service.md))
change rarely: build the index offline, replicate it to every read node, cache per
(cell, filters). 200 million places x ~100 bytes = 20 GB: one replicated in-memory dataset.

## 15. Moving objects: indexing drivers

**The problem.** A ride-hailing app has drivers moving continuously, each sending a location
update every few seconds, and riders asking "the 10 nearest available drivers" constantly.
Here the index is write-dominated:

```math
\frac{1{,}000{,}000 \text{ active drivers}}{4 \text{ s per update}} = 250{,}000 \text{ location writes/s}
```

(the 4-second interval and the 1M fleet are assumptions for the arithmetic; plug in your own).

**The mechanism.** A fixed grid in memory: `cell -> set of driver ids` plus
`driver -> (x, y, cell)`. An update recomputes the cell from the coordinates (O(1)); only if
the cell **changed** does it touch two sets. How often is that? A driver at speed $v$ updating
every $\Delta t$ moves $s = v \Delta t$; for a uniformly random position in a $c \times c$
cell and a random heading, it crosses a vertical edge with probability $s|\cos\theta|/c$ and
a horizontal one with $s|\sin\theta|/c$; averaging over $\theta$ ($E|\cos\theta| = 2/\pi$,
$E|\sin\theta\cos\theta| = 1/\pi$):

```math
P(\text{cell change}) = \frac{4s}{\pi c} - \frac{s^{2}}{\pi c^{2}} \qquad s = 40\text{ m},\ c = 500\text{ m}:\ 0.102 - 0.002 = 0.100
```

| Cell size | Simulated cell changes per update (5,000 drivers, 10 m/s, every 4 s) | Formula |
|---|---|---|
| 100 m | 0.460 | 0.458 |
| 250 m | 0.194 | 0.196 |
| 500 m | 0.101 | 0.100 |
| 1,000 m | 0.051 | 0.050 |
| 2,000 m | 0.025 | 0.025 |

So with 500 m cells, 250,000 writes/s become ~25,000 set moves/s; the other 90% overwrite a
position in place. Memory: 1M drivers x ~64 bytes (id, x, y, cell, timestamp, status in a
compact layout) = 64 MB: **one machine can hold a whole country's drivers**; you shard for
throughput and fault isolation, not capacity.

![Driver grid churn and query cost](images/driver_grid.png)

**What to look at:** left, formula vs simulation over two decades of cell size: churn falls
as $1/c$. Right, 20,000 drivers in 50 x 50 km: smaller cells mean fewer drivers examined (5-NN:
~8 at 50 m, ~400 at 3 km) but far more **cells probed** (~1,700 for a 1 km radius at 50 m); the
curves cross around 300–1,000 m. With 500 m cells (`driver_index.py`) a 1 km query examined 40
drivers to return 28, and the 5 nearest took 2 rings.

**The production shape** ([`../interviews/12-ride-hailing.md`](../interviews/12-ride-hailing.md)):

```mermaid
sequenceDiagram
    participant D as Driver app
    participant G as Location gateway
    participant L as Location service shard for cell
    participant M as Matching service
    participant R as Rider app
    D->>G: location update every few seconds
    G->>L: upsert driver position, TTL about 20 s
    Note over L: grid cell sets in memory<br/>stale drivers expire via TTL
    G-->>M: position stream for ETAs and analytics
    R->>M: request ride at a point
    M->>L: k nearest available drivers in nearby cells
    L-->>M: candidates with distances
    M->>M: re-rank by road ETA, offer to best driver
```

- **Shard by geography** (city, or a coarse S2/H3 cell), because every query is local. Hot
  spots (an airport, a stadium after a concert) need finer cells or replicas of hot shards; see
  [`../partitioning/`](../partitioning/).
- **Expire, don't delete:** a TTL (3–5 missed updates) removes drivers whose app died.
- **History elsewhere:** the index keeps only the latest position; the raw stream goes to a
  log for trips and analytics ([`../stream_processing/`](../stream_processing/)).
- **Shard borders:** a query near a shard edge must ask the neighbouring shards: the 3x3
  lesson again.

## 16. Case studies

### 16.1 Google (1998): barrels, hit lists and PageRank

- **Context:** the Stanford prototype described by Brin and Page indexed about 24 million web
  pages on commodity machines.
- **Problem:** index a fast-growing web cheaply, and rank better than engines that matched
  words only.
- **What they did:** a forward index split into "barrels" by word-id range, sorted into
  inverted barrels (term-partitioned, section 7); compact hand-designed hit lists recording
  position, font and capitalization in two bytes (section 3); "short" barrels with title and
  anchor-text hits searched before the full ones (a tiered index); a text score whose count
  weights "taper off" with repetition (tf saturation, section 5) combined with PageRank.
- **Trade-off / what it cost:** term partitioning and disk-resident barrels; Jeff Dean's WSDM
  2009 keynote describes the later move to document-partitioned, in-memory serving with
  faster integer codes such as group varint.
- **Lesson for your interviews:** "Rank = text relevance x query-independent quality, and the
  index layout follows the query path: rarest, most valuable postings first."
- **Source:** Brin & Page, *The Anatomy of a Large-Scale Hypertextual Web Search Engine*,
  WWW7, 1998; J. Dean, *Challenges in Building Large-Scale Information Retrieval Systems*,
  WSDM 2009 keynote.

### 16.2 Lucene and Elasticsearch: near-real-time search on immutable segments

- **Context:** Lucene is the index library under Elasticsearch, OpenSearch and Solr.
- **Problem:** compressed immutable segments are fast to read and impossible to update, yet
  users expect a write to be searchable within about a second, without an fsync per document.
- **What they did:** exactly `SegmentedIndex` (section 6): an in-memory buffer, a refresh that
  opens a new searchable segment without fsync (default every 1 s in Elasticsearch), a
  translog for durability, deletes as per-segment bitmaps, updates as delete + add, and a
  tiered merge policy that rewrites similar-size segments and drops deleted documents.
- **Trade-off / what it cost:** write amplification from merges, many small segments at short
  refresh intervals, and relevance skew from deleted documents still counted in term
  statistics until merged (the check reproduces it: 60/60 score lists differ before
  `force_merge`).
- **Lesson for your interviews:** "Search freshness is a refresh interval, not a transaction;
  durability is the log. I'd raise the interval during bulk loads."
- **Source:** Gormley & Tong, *Elasticsearch: The Definitive Guide*, O'Reilly 2015 (chapter
  "Inside a Shard"); M. McCandless, *Visualizing Lucene's segment merges*, 2011.

### 16.3 Twitter Earlybird: real-time search in memory

- **Context:** Twitter's search over the live tweet stream (ICDE 2012 paper).
- **Problem:** tweets had to be searchable on the order of seconds after posting, at high
  ingest and query rates, with recency as the main ranking signal.
- **What they did:** a custom in-memory inverted index, document-partitioned across servers
  (section 7); within an index, a single writer thread and many lock-free readers coordinated
  through memory barriers instead of segment refreshes (section 6); postings traversed newest
  first so a query can stop as soon as it has enough recent results (early termination, the
  spirit of WAND in section 5); full segments frozen and optimized.
- **Trade-off / what it cost:** RAM-only storage, a ranking model built around recency, and
  custom code instead of an off-the-shelf engine.
- **Lesson for your interviews:** "When freshness is the product, order postings by the
  ranking signal (time) so top-k becomes 'read the first k'."
- **Source:** Busch, Gade, Larson, Lok, Luckenbill, Lin, *Earlybird: Real-Time Search at
  Twitter*, ICDE 2012.

### 16.4 LinkedIn: typeahead and the Galene search stack

- **Context:** LinkedIn search (members, companies, jobs) with typeahead on every search box.
- **Problem:** per-keystroke latency over a personalized corpus (your network matters more
  than global popularity), and an index that must combine large offline rebuilds with live
  updates.
- **What they did:** Cleo (open-sourced 2012) served typeahead from in-memory prefix indexes,
  including per-member network data, so a keystroke never scans (section 9); Galene (2014)
  moved search onto Lucene with base indexes built offline on Hadoop plus live updates, and
  static ranks that let queries terminate early (sections 5, 6 and 8).
- **Trade-off / what it cost:** memory for per-prefix structures, and a two-path (offline +
  live) indexing pipeline to operate.
- **Lesson for your interviews:** "Typeahead = global top-k per prefix merged at request time
  with a small personal candidate set."
- **Source:** LinkedIn Engineering blog, *Cleo: the open source technology behind LinkedIn's
  typeahead search* (2012) and *Did you mean "Galene"?* (2014).

### 16.5 Uber H3: hexagons for the marketplace

- **Context:** Uber's marketplace (pricing, dispatch analytics, forecasting) needs supply and
  demand per small area in every city.
- **Problem:** hand-drawn city zones are uneven and hard to compare; square grids have two
  neighbour distances, which biases smoothing and "nearby area" analyses.
- **What they did:** H3 (open-sourced 2018): a global hexagonal grid on an icosahedron with 16
  resolutions; events are bucketed by cell id, and k-rings of equidistant neighbours give
  uniform smoothing (section 13). Earlier talks on Uber's dispatch system describe sharding
  supply and demand by Google S2 cells (Hilbert-ordered, section 13): the same "cell id as
  shard key" idea (section 15).
- **Trade-off / what it cost:** approximate parent/child containment, 12 pentagons per
  resolution, conversions to polygons for display.
- **Lesson for your interviews:** "I'd bucket by H3 cell for aggregation and use the cell id
  as the shard and cache key; exact distances only for the final candidates."
- **Source:** Uber Engineering blog, *H3: Uber's Hexagonal Hierarchical Spatial Index*, 2018;
  h3geo.org and s2geometry.io documentation.

### 16.6 Strava Global Heatmap (2018): aggregated locations still leak

- **Context:** Strava published a global heatmap built from about a billion user activities
  (Strava Engineering, November 2017).
- **Problem:** in January 2018 researchers pointed out that in sparsely populated areas the
  heatmap revealed the layout and jogging routes of military bases: an aggregate over very few
  people is not anonymous.
- **What they did:** the product response, as widely reported, tightened privacy defaults and
  restricted detailed heatmap access; the general fix is a minimum-count threshold per cell
  before publishing, coarser cells where data is sparse, and honouring privacy zones.
- **Trade-off / what it cost:** less detail exactly where data is sparse.
- **Lesson for your interviews:** "Location is personal data even in aggregate: k-anonymity per
  cell, snapping and rounding (never return exact distances that allow trilateration)."
- **Source:** D. Robb, *Building the Global Heatmap*, Strava Engineering (Medium), 2017;
  coverage in The Guardian and The Washington Post, January 2018.

## 17. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing the engine | "Use Elasticsearch" | sizes shards and replicas from data size, QPS and recovery time | asks whether search is core: a managed service or the DB's full-text index may beat owning a cluster |
| Relevance | tunes BM25 boosts | multi-stage ranking with offline metrics (NDCG) and A/B tests | owns the loop: query logs, labels, launch criteria, relevance regressions treated as incidents |
| Freshness and consistency | "index on write" | CDC + versioned upserts, freshness SLO measured with canaries | decides which paths need read-your-writes and pays only there |
| Geo | geohash 3x3 | precision from radius and density, exact covers, hot-cell handling | picks the cell system (S2/H3) as a company-wide shared id for sharding, caching and analytics |
| Operability | dashboards for latency | per-shard p99, merge and refresh metrics, slow-query logs | zero-downtime reindex and analyzer migrations, capacity model for 10x |

- **The question behind the question:** "Design Yelp" is about the read/write ratio (places
  rarely change: precompute and replicate) and about ranking and freshness, not quadtree math.
- **Fan-out is a compounding tax:** before adding shards, consider replicas, routing (fan-out
  1) or tiering (search the best documents first).
- **Reindexing is the migration you run every quarter:** design aliases, dual indexing and
  verification from day one.
- **Cost at scale.** 1 TB of source documents typically becomes on the order of 1–2 TB of
  index per copy (postings, stored fields, doc values); with 1 primary + 2 replicas on SSD
  instances at an assumed \$0.10 per GB-month, 6 TB is ~\$600/month in storage before
  compute; most of the bill is RAM to keep postings in page cache. The levers: fewer
  replicas off-peak, fewer stored fields, and hot-warm tiers for old data.
- **Geo cells are an organizational standard:** once pricing, dispatch and analytics share one
  cell system, cross-team joins are trivial; changing it later is a multi-year migration.
- **Privacy is a design input:** location history and queries are among the most sensitive
  data you hold; retention, aggregation thresholds and access control are architecture.

## 18. Practical tips, debugging and common interview mistakes

- **"Search returns nothing for X":** run the analyzer on the document and on the query
  (`_analyze` in Elasticsearch) and compare the tokens.
- **"Scores changed but the data didn't":** a merge expunged deleted documents (section 6), or
  the query hit a different replica with different segment statistics. Use DFS or
  preference-based routing when comparing.
- **p99 doubled after adding shards:** fan-out (section 7). Check per-shard latency
  distributions, add hedging or route by key.
- **Indexing slow:** refresh interval too short, single-document requests instead of bulk,
  too many replicas during the load.
- **Geo misses near cell edges:** someone queried only the user's cell. Always 3x3 or a
  proper cover, then filter by exact distance.
- **Interview mistakes:** `LIKE '%term%'` or a lat/lng B-tree as the plan; forgetting
  neighbours; "store all driver locations in Postgres and query it every second"; ignoring
  update rates (250k writes/s is the real constraint for drivers); quoting Elasticsearch as if
  it were strongly consistent; deep pagination with offsets.

## 19. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. What is an inverted index and why is it faster than scanning?
   <details><summary>Answer</summary>

   A term → sorted doc ids (+ positions) map built at write time. A query reads only its
   terms' postings: cost scales with the result (100k postings, ~100 KB), not the corpus
   (a 100 GB scan).

   </details>
2. Why must the same analyzer run at index and query time? What happens when you change it?
   <details><summary>Answer</summary>

   Matching is exact on analyzed terms: `Servers` indexed as `serv` only matches a query
   analyzed to `serv`. Changing the analyzer changes the terms, so all documents must be
   reindexed (new index + alias swap).

   </details>
3. How does delta + varint compression work, and where does it stop helping?
   <details><summary>Answer</summary>

   Store gaps between sorted doc ids, each in 7-bit groups with a continuation bit. Small
   gaps take one byte (3.37x smaller here), but never less than 8 bits; block bit-packing
   (128 gaps at the block's max bit width) reaches 1.75 bits for the most frequent term.

   </details>
4. Intersect a 148-entry list with a 9,918-entry list. Which algorithm and why?
   <details><summary>Answer</summary>

   Galloping (exponential + binary search from the short list): $O(m \log(n/m))$, 1,347 steps
   here vs 9,977 for a linear merge and 5,763 with skip pointers. Always intersect rarest
   first.

   </details>
5. How do you answer a phrase query?
   <details><summary>Answer</summary>

   AND the terms' postings, then for each candidate check positions: some $p$ for term 0
   with $p+i$ for term $i$. Costs position reads; common phrases are sped up with shingles.

   </details>
6. Write BM25 and explain $k_1$ and $b$.
   <details><summary>Answer</summary>

   $\sum_t \text{idf}(t) \cdot tf(k_1+1)/(tf + k_1(1-b+b\,dl/avgdl))$. $k_1$ (1.2) sets tf
   saturation (contribution caps at idf$(k_1+1)$); $b$ (0.75) sets length normalization (0 =
   none, 1 = full). idf $= \ln(1 + (N-df+0.5)/(df+0.5))$.

   </details>
7. Why use a size-k heap for top-k, and what does WAND add?
   <details><summary>Answer</summary>

   Heap: $O(M \log k)$ time and $O(k)$ memory instead of sorting all $M$ matches. WAND uses
   per-term score upper bounds to skip documents that cannot beat the current $k$-th score:
   13.4% of matches fully scored in our 2-term test. It requires not counting total hits
   exactly.

   </details>
8. How does Lucene make new documents searchable in ~1 s without updating segments?
   <details><summary>Answer</summary>

   Buffer in memory; refresh writes a new small immutable segment and opens it (no fsync);
   the translog provides durability; background merges combine segments. Deletes are
   bitmaps; update = delete + add.

   </details>
9. Why can relevance scores change after a merge with no data change?
   <details><summary>Answer</summary>

   Deleted documents still count in $df$ and $N$ until a merge physically removes them; the
   merge changes the statistics and hence BM25 scores (60/60 queries differed in the check
   before force_merge).

   </details>
10. Document-partitioned vs term-partitioned: which and why?
    <details><summary>Answer</summary>

    Document-partitioned almost always: shards answer independently, only $k$ hits per
    shard travel, and writes are local. Term-partitioning needs posting lists shipped for
    AND, has hot-term shards, and spreads each document's update over many shards.

    </details>
11. Prove that each shard only needs to return its local top $k$.
    <details><summary>Answer</summary>

    A document in the global top $k$ has at most $k-1$ better documents overall, hence at most
    $k-1$ on its own shard, so it is in its shard's top $k$ (with a consistent tie-break).

    </details>
12. What is the difference between query_then_fetch and dfs_query_then_fetch?
    <details><summary>Answer</summary>

    The DFS variant first collects term statistics from all shards so scores use global
    idf; the default uses local statistics. Global stats reproduce the single-index ranking
    exactly (200/200 here); local stats on topic-routed shards matched in only 31/200.

    </details>
13. 1% of shard calls take 100 ms. What fraction of 100-shard queries is slow? Fix?
    <details><summary>Answer</summary>

    $1 - 0.99^{100} = 63\%$. Fixes: hedged requests (p99 156 → 35 ms at 16 shards for 1.3%
    extra load), routing to fewer shards, partial results at a deadline, removing hiccups.

    </details>
14. Why is deep pagination expensive and what do you use instead?
    <details><summary>Answer</summary>

    Page at offset $o$ makes every shard return $o+k$ hits; 20 shards at offset 10,000 sort
    200,200 hits for 10. Use `search_after` cursors (sort key of the last hit), cap the
    window.

    </details>
15. How do you keep a search index in sync with the database?
    <details><summary>Answer</summary>

    CDC from the WAL/binlog into a log partitioned by document id; indexers upsert in bulk
    with the source version (external versioning) so replays and reordering are harmless;
    backfills through the same path; measure freshness with canary documents.

    </details>
16. Design the data structure for typeahead. Cost per keystroke?
    <details><summary>Answer</summary>

    A trie whose nodes cache their subtree's top-k (or a prefix → top-k table): a keystroke
    walks len(prefix) nodes; uncached, one letter walked ~3,700 nodes here.

    </details>
17. A query's count drops. How do you update cached top-k correctly?
    <details><summary>Answer</summary>

    Recompute each ancestor's list from its children's cached lists plus its own term,
    bottom-up. Only patching the existing list goes stale (47 wrong answers in the check),
    because the rightful replacement was never cached.

    </details>
18. How do you make typeahead reflect trending queries within minutes?
    <details><summary>Answer</summary>

    Stream the query log, count per query over sliding windows with time decay, rebuild the
    per-prefix top-k (or patch hot prefixes) every few minutes, publish snapshots to the
    serving tier; merge a trending list at request time.

    </details>
19. Why does a B-tree on (lat, lng) fail for radius queries?
    <details><summary>Answer</summary>

    It orders by lat first: the lat range selects a band around the planet and lng only
    filters it (~30,000 rows read for a few dozen results in our estimate). You need a
    locality-preserving 1-D key (geohash/S2) or a multi-dimensional index (R-tree, BKD).

    </details>
20. How is a geohash built, and what are lengths 5 and 6 in size?
    <details><summary>Answer</summary>

    Alternate lng/lat halvings, one bit each, interleaved (lng first), 5 bits per base-32
    char. Length 5 ≈ 4.9 x 4.9 km, length 6 ≈ 1.2 x 0.61 km at the equator (width shrinks
    with cos(lat)).

    </details>
21. Why query the 8 neighbours, and how do you pick the precision?
    <details><summary>Answer</summary>

    Close points can share no prefix (1.4 m apart across Greenwich: prefix 0). Pick the
    finest precision whose cell height and width exceed the radius; then the 3x3 block
    contains the circle. A single cell had recall 0.61 in the check.

    </details>
22. Geohash vs quadtree vs S2 vs H3: when each?
    <details><summary>Answer</summary>

    Geohash: simple string keys in any sorted store. Quadtree: very uneven, read-mostly
    point data in memory. S2: low distortion, region coverings, Hilbert locality. H3:
    analytics and smoothing with equidistant hexagon neighbours.

    </details>
23. Find the 10 nearest drivers among 1M moving drivers. Design the index.
    <details><summary>Answer</summary>

    In-memory grid (or H3/S2 cells) sharded by region: cell → driver set, driver → position,
    TTL for stale drivers. Ring search until the 10th distance is below the next ring's
    bound; re-rank by road ETA. 250k updates/s at 4 s; ~10% change cell at 500 m.

    </details>
24. Derive the cell-change rate for a driver moving $s$ per update in cells of size $c$.
    <details><summary>Answer</summary>

    $P = E[s|\cos\theta|/c + s|\sin\theta|/c - s^2|\cos\theta\sin\theta|/c^2]$
    $= 4s/(\pi c) - s^2/(\pi c^2)$: 0.100 for 40 m in 500 m cells (simulated 0.101).

    </details>
25. (Principal) Pricing uses H3, dispatch uses geohash and analytics uses zip codes. What do
    you do?
    <details><summary>Answer</summary>

    Pick one cell system as the shared id (usually H3 or S2), publish conversion functions and a
    mapping table, migrate the consumer with the most joins first, dual-write cell ids during
    the transition, and set a deprecation date. The value is cross-team joins and one cache key.

    </details>
26. (Principal) Your search cluster's p99 is creeping up month over month. How do you lead it?
    <details><summary>Answer</summary>

    Decompose: per-shard latency vs fan-out vs merge/refresh load vs query mix (new expensive
    queries, deep pages). Capacity model (docs per shard, QPS per replica), SLO with error
    budget, then structural fixes: routing, hedging, tiering, shard resizing via reindex,
    and query guardrails.

    </details>
27. (Principal) Should your company run its own search cluster?
    <details><summary>Answer</summary>

    Depends on whether search quality is a differentiator, data size, freshness and team
    capacity. Start with the database's full-text index or a managed service; own the
    cluster when relevance tuning, scale or cost demand it, and staff it as a product.

    </details>

## 20. Exercises

1. **Break it (WAND).** In `top_k_wand`, change `acc >= theta - 1e-9` to `acc > theta + 1.0`.
   Predict which check fails (WAND == exhaustive) and why: you now skip documents that can
   still beat the $k$-th score.
2. **Break it (trie).** In `TopKTrie.set_count`, recompute only `path[-1]` instead of the whole
   path. Which check fails? (The ancestors' caches go stale, like `StaleTrie`.)
3. **Break it (geo).** In `cover_circle`, set `margin = 0` and replace the `asin` longitude
   extent by `dlat`. Run the check at high latitudes (Tromsø): which queries now miss points?
4. **Extend: PForDelta.** Add exceptions to `block_packed_bytes` (store the top 10% of gaps of a
   block separately) and measure bits per posting for rank 1,000 terms; add a round-trip check.
5. **Extend: block-max WAND.** Store an upper bound per block of 64 postings and skip whole
   blocks; report the fraction of documents scored vs plain WAND on the same 50 queries.
6. **Extend: fuzzy typeahead.** Return completions within edit distance 1 of the prefix by
   walking the trie with a Levenshtein row; check against brute force over all terms.
7. **Extend: geohash kNN.** Implement k-nearest with expanding geohash rings and compare
   candidates read against `QuadTree.knn` on `clustered_points`; check equality with brute force.
8. **Extend: H3-like hex grid.** Implement axial hexagon coordinates on the plane, `cell_of`,
   and k-ring; repeat the cell-change churn experiment of `driver_index.py` and derive the
   formula for hexagons.
9. **Extend: hot-spot sharding.** Shard `GridIndex` by coarse cell across 8 "machines", put 30%
   of drivers in one stadium cell, and implement splitting a hot shard; measure the max/mean
   load before and after.
10. **Design:** a product search for a 50M-item marketplace with 2 s freshness, typo tolerance
    and personalized ranking. Write a one-page design doc using the templates in
    [`../principal/`](../principal/) (sections 1, 7, 8, 9 of this module).
11. **Design:** "friends nearby" for a 500M-user social app with privacy guarantees (opt-in,
    no exact distances). Cover the index, update rates, sharding and the anti-trilateration
    rules from case study 16.6.

## 21. Resources

- Manning, Raghavan & Schütze, *Introduction to Information Retrieval*, Cambridge University
  Press, 2008 (free online): indexes, compression, scoring.
- Zobel & Moffat, *Inverted Files for Text Search Engines*, ACM Computing Surveys, 2006.
- Robertson & Zaragoza, *The Probabilistic Relevance Framework: BM25 and Beyond*, 2009.
- Broder et al., *Efficient Query Evaluation using a Two-Level Retrieval Process* (WAND),
  CIKM 2003; Ding & Suel, *Faster Top-k Document Retrieval Using Block-Max Indexes*, SIGIR 2011.
- Lemire & Boytsov, *Decoding billions of integers per second through vectorization*,
  Software: Practice and Experience, 2015.
- Brin & Page, *The Anatomy of a Large-Scale Hypertextual Web Search Engine*, WWW7, 1998.
- Busch et al., *Earlybird: Real-Time Search at Twitter*, ICDE 2012.
- Dean & Barroso, *The Tail at Scale*, Communications of the ACM, 2013.
- Covington, Adams & Sargin, *Deep Neural Networks for YouTube Recommendations*, RecSys 2016;
  Malkov & Yashunin, *Efficient and robust approximate nearest neighbor search using HNSW
  graphs* (arXiv 1603.09320).
- Gormley & Tong, *Elasticsearch: The Definitive Guide*, O'Reilly, 2015.
- Guttman, *R-Trees: A Dynamic Index Structure for Spatial Searching*, SIGMOD 1984; Samet,
  *Foundations of Multidimensional and Metric Data Structures*, 2006.
- G. Niemeyer, geohash (2008); Google S2 documentation (s2geometry.io); Uber H3 documentation
  (h3geo.org) and *H3: Uber's Hexagonal Hierarchical Spatial Index*, Uber Engineering, 2018.
