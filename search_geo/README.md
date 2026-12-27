# Search and geospatial indexing: inverted indexes, typeahead and "near me", from scratch

Two families of questions show up in almost every product: *"which documents contain these
words, best first?"* and *"what is near this point?"*. Neither can be answered by the B-tree
of an ordinary database at scale, and both are answered by the same trick: **build an index
whose keys are the thing you query by** (terms, prefixes, cells of the planet), precompute
as much as possible at write time, and pay with write amplification, staleness and memory.
You build every piece yourself in plain C++20: an inverted index with compression, BM25
and WAND, Lucene-style segments, a sharded cluster with scatter-gather, replication and
facets, HNSW and IVF vector search with filters, a typeahead trie,
geohash, a quadtree, Hilbert curves and a moving-driver grid. No Lucene, no Elasticsearch, no
PostGIS, no FAISS: you see every line, and `search_check.cpp` and `vector_check.cpp` prove every
fast path against brute force.

> **Prerequisite:** [`../storage_engines/`](../storage_engines/) (immutable segments and
> compaction are the LSM idea applied to text), [`../partitioning/`](../partitioning/)
> (sharding, routing, hot spots), [`../caching/`](../caching/) (typeahead is mostly a cache),
> [`../estimation/`](../estimation/) (fan-out and tail latency). Helpful:
> [`../stream_processing/`](../stream_processing/) for the freshness pipelines of sections 8 and 9.
>
> **Used by:** [`../interviews/08-typeahead.md`](../interviews/08-typeahead.md),
> [`../interviews/12-ride-hailing.md`](../interviews/12-ride-hailing.md),
> [`../interviews/13-proximity-service.md`](../interviews/13-proximity-service.md),
> [`../interviews/22-search-engine.md`](../interviews/22-search-engine.md),
> [`../interviews/29-recommendation-system.md`](../interviews/29-recommendation-system.md),
> [`../interviews/33-vector-search-rag.md`](../interviews/33-vector-search-rag.md).

<!-- maths -->
> **Maths for this module:** [Sorting and merging](https://github.com/aman1117/math/blob/main/complexity/README.md#sorting-and-merging) (posting lists) · [Shared information and rare words](https://github.com/aman1117/math/blob/main/information/README.md#shared-information-and-rare-words) (rare words) · [Curves that saturate or blow up](https://github.com/aman1117/math/blob/main/functions/README.md#curves-that-saturate-or-blow-up) (BM25) · [Ranking](https://github.com/aman1117/math/blob/main/metrics/README.md#ranking) (nDCG) · [Distances on a map](https://github.com/aman1117/math/blob/main/geometry/README.md#distances-on-a-map) (distance on a globe) · [Grids, quadtrees and space-filling curves](https://github.com/aman1117/math/blob/main/geometry/README.md#grids-quadtrees-and-space-filling-curves) (cells) · [Nearest neighbours](https://github.com/aman1117/math/blob/main/geometry/README.md#nearest-neighbours) (vector search) · [Halving: logarithmic time](https://github.com/aman1117/math/blob/main/complexity/README.md#halving-logarithmic-time) (skip lists and trees). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#search_geo).
<!-- /maths -->

## Files

Each topic is a header with all the code and a small program that runs it and prints the numbers
quoted below (`./run search_geo/inverted_index`, for example).

| File | What it teaches |
|------|-----------------|
| `inverted_index.hpp`, `inverted_index.cpp` | The analyzer (`tokenize`: lowercase, split, stop words, a tiny stemmer); `InvertedIndex` with positions; `varint_encode`/`encode_postings` (delta + LEB128 varint) and `block_packed_bytes` (128-doc frame-of-reference bit packing, Lucene's idea); `intersect_linear`, `intersect_skips`, `intersect_gallop`; `boolean(must, should, must_not)`; `phrase()`; BM25 (`bm25_term`), `top_k` with a size-k min-heap (`TopK`) and `top_k_wand` (WAND early termination); `Segment`, `merge_segments`, `SegmentedIndex` (buffer → `refresh()` → immutable segments, tombstone deletes, a merge policy); a Zipf corpus generator. |
| `distributed_search.hpp`, `distributed_search.cpp` | `Cluster`: document-partitioned shards with hash or custom (topic) routing, `global_stats` (the "DFS" round trip), scatter-gather and `merge_top_k`; local vs global IDF; `simulate_fanout` (tail latency of waiting for the slowest shard, with and without hedged requests); `term_partition_cost`. |
| `aggregations.hpp`, `aggregations.cpp` | `DocValues` (per-field ordinals for facets and sorting), `facet_counts`; `terms_aggregation` (per-shard top `shard_size`, merge, `doc_count_error_upper_bound`) vs `exact_terms`; `catalog` (topic-routed shards). |
| `vector_search.hpp`, `vector_search.cpp` | `brute_force_knn`, `recall_at_k`; `HNSW` after Malkov & Yashunin (layer draw, greedy descent, `search_layer`, neighbour heuristic, $M$, $M_{max0}$, `ef_construction`); `IVF`; `post_filter`, `pre_filter`, filter-in-traversal; `filtered_comparison`. |
| `trie.hpp`, `trie.cpp` | `TopKTrie`: every node caches the top-k completions below it, updated bottom-up from the children's caches on any count change; `suggest_uncached` (the naive subtree walk, with nodes visited); `PrefixHashTable` (prefix → top-k, one GET per keystroke); a Zipf query log. |
| `geohash.hpp`, `geohash.cpp` | `encode`/`encode_trace` (bit interleaving), `decode`/`bbox`, `cell_size_m` (the precision table), `neighbor`/`neighbors` with antimeridian wrap, `cover_circle` (every cell intersecting a circle), `choose_precision` + `nearby_3x3`, `GeohashIndex` (points under 12-char keys in a sorted array, a prefix = a key range), `haversine_m`. |
| `quadtree.hpp`, `quadtree.cpp` | `QuadTree`: insert with split on overflow, remove, `range_rect`, `range_circle`, best-first `knn` with a priority queue; `clustered_points` (a city with downtowns and suburbs). |
| `space_curves.hpp`, `space_curves.cpp` | `z_index` (Morton/Z-order: what geohash is) vs `hilbert_index`/`hilbert_xy` (what S2 uses); `ranges_for_rect` (key-range seeks per query); `max_jump` (locality). |
| `driver_index.hpp`, `driver_index.cpp` | `GridIndex` for moving points: O(1) `update` that only touches cell sets on a cell change, `radius`, ring-search `knn`; `simulate` (drivers moving every 4 s) and `p_cross_formula` (the closed form for cell-change churn). |
| `search_check.cpp` | 36 checks: every index vs a brute-force scan, formula or invariant, plus six negative controls (local IDF, `shard_size = size`, a stale trie cache, a single-cell geo search, Z-order jumps, deleted docs skewing scores). ~1 s. |
| `vector_check.cpp` | 15 checks of HNSW, IVF and filtered search against exact k-NN (layer distribution, degree caps, no self-loops with `extend_candidates`, recall vs `ef`, heuristic, `nprobe = nlist`, filters), negative controls: self-loops when a shrink does not exclude the node, one-way links, post-filtering. Under 1 s. |
| `geo_visual.cpp` | Step-by-step terminal walkthrough: the Eiffel Tower's coordinates become `u09tun` bit by bit, then a 500 m "near me" query over the 3x3 cells, and what a single-cell search misses. |
| `make_figures.cpp` → `images/` | Draws every figure in this README from the code above (~5 s). |

### Suggested order

1. Read sections 1–2 (why a database `LIKE` cannot do search; the analyzer).
2. Run `./run search_geo/inverted_index`: a tiny index of 14 sentences, then a
   20,000-document corpus. Read sections 3–5 with its output next to you; read
   `inverted_index.hpp` from `varint_encode` down to `top_k_wand`.
3. Read section 6 and the `SegmentedIndex` class (numbers: step 5 of the same program).
4. Read section 7 and run `./run search_geo/distributed_search`: global vs local
   IDF, the fan-out tail, term partitioning. Then sections 7.1–7.2 with
   `./run search_geo/aggregations`: doc values and the `shard_size` error.
5. Read section 8: multi-stage ranking, then run `./run search_geo/vector_search`
   and read sections 8.2–8.5 with its output and `HNSW` open; finish with the indexing
   pipeline (8.6).
6. Read section 9 and run `./run search_geo/trie`.
7. Run `./run search_geo/search_check` and `./run search_geo/vector_check`:
   everything so far, checked against brute force.
8. Read sections 10–11, then run `./run search_geo/geo_visual` and press Enter through the
   five steps. Run `./run search_geo/geohash` for the precision table.
9. Read sections 12–13 with `./run search_geo/quadtree` and
   `./run search_geo/space_curves`.
10. Read sections 14–15 and run `./run search_geo/driver_index`.
11. Read the case studies and the principal-level lens (sections 16–18), then answer the
    interview questions out loud and do the exercises.

Every program takes a second or two (`./run` builds it first if needed). Redraw the pictures with
`./run search_geo/make_figures`. Run everything from the repo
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

(These are real postings: `./run search_geo/inverted_index` prints them for the 14 sample
sentences in `SAMPLE_DOCS`.) A query now reads only the postings of its 3–4 terms. A term
that appears in 0.1% of 100M documents has a 100,000-entry postings list: at ~2 bytes per
entry after compression (section 3) that is 200 KB, read in well under a millisecond from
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
"C++" must survive (our toy analyzer fails that one). The index can only match what the analyzer
produced: the analyzer *is* your **recall** (the share of the right documents that are found;
**precision** is the share of the found documents that are right). It is a chain applied
identically at index time and query time:

```cpp
// inverted_index.hpp, tokenize
Tokens out;
std::string word;
for (const char c : lower(text) + " ") {  // the extra space ends the last word
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
        word += c;
        continue;
    }
    if (!word.empty() && !STOP_WORDS.contains(word)) out.push_back(stem(word));
    word.clear();
}
return out;
```

`tokenize("The servers are checking health")` → `['serv', 'check', 'health']`. Our `stem` is a
ten-suffix stripper you can read (it turns "across" into "acros": stemmers are crude); production
engines use Porter/Snowball stemmers or lemmatizers per language, ICU segmentation for scripts
without spaces (Chinese, Japanese, Thai), ASCII folding (`café` → `cafe`), synonyms, and per-field
analyzers (never stem an `email` field).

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
vocabulary (`synthetic_corpus` in `inverted_index.hpp`: 1,350,276 tokens, 5,000 terms,
1,002,364 postings) take 4.01 MB as 32-bit doc ids and **13.44 MB** with term frequencies and
positions. Scale that to a web index and the postings no longer fit in RAM, and every query
becomes disk-bound.

**The mechanism.** Postings are sorted, so store **gaps** (deltas) instead of ids. A term that is in
a fraction $q$ of the documents has an average gap of $1/q$: in half of them, gaps around 2. Then
store each gap in as few bytes as it needs with a **varint** (LEB128: 7 data bits per byte, the high
bit says "more bytes follow"). For example, 300 is `10 0101100` in binary and becomes the two bytes
`AC 02`: the low 7 bits with the high bit set, then the rest.

```cpp
// inverted_index.hpp
void varint_encode(u64 n, Bytes& out) {
    while (n >= 0x80) {
        out.push_back(static_cast<u8>((n & 0x7F) | 0x80));
        n >>= 7;
    }
    out.push_back(static_cast<u8>(n));
}
```

Varint has a floor: a gap of 1 still costs 8 bits. **Frame-of-reference bit packing** removes
it: cut the gaps into blocks of 128, find the largest gap's bit width $b$, store all 128 in
$b$ bits each (`block_packed_bytes`). This is the idea behind Lucene's postings format (blocks
of 128 packed integers since Lucene 4.1) and PForDelta, which additionally stores the few
outliers of a block as exceptions so one huge gap does not inflate the width of all 128.

Measured on the 20,000-document corpus (`./run search_geo/inverted_index`):

| Encoding | Doc ids only | ids + tf + positions |
|---|---|---|
| raw 32-bit integers | 4.01 MB (32 bits/posting) | 13.44 MB |
| delta + varint | 1.19 MB (**3.37x**, 9.5 bits/posting) | 3.57 MB (**3.76x**) |
| delta + 128-block bit packing | 0.92 MB (**4.35x**) | — |

The **document frequency** of a term, **df**, is the number of documents that contain it:

| Term (rank by df) | df | varint bits/id | bit-packed bits/id |
|---|---|---|---|
| rank 1 | 19,803 | 8.00 | 1.75 |
| rank 10 | 9,918 | 8.00 | 3.76 |
| rank 100 | 1,455 | 8.00 | 6.63 |
| rank 1,000 | 148 | 11.35 | 9.84 |

![Postings compression](images/postings_compression.svg)

**What to look at:** left, each dot is one term. The black line at 32 bits is what you pay without
compression. Varint (blue) flattens out at 8 bits for terms with df above ~1,000: its one-byte
floor. Bit packing (orange) keeps falling, to under 2 bits for the most common term. The dashed
line is the **entropy of random gaps**, $H(q)/q$ with $q = df/N$ ($N$ = number of documents): the
fewest bits any coder can average if the documents containing the term are spread at random. Right,
whole-index totals: compression shrinks the index 3.4–4.4x, which is the difference between "fits
in RAM" and "doesn't".

Where the dashed line comes from: $H(q) = -q \log_2 q - (1-q) \log_2 (1-q)$ is the cost in bits of
one yes/no answer to "does this document contain the term?". It is 1 bit for a fair coin
($q = 0.5$) and close to 0 when the answer is almost always the same. Each posting pays for $1/q$
such answers, one per document since the previous posting. For $q = 0.5$ that is 2 bits. For
$q = 0.001$ it is about 11.4 bits: $\log_2(1/q) = 10$ to write the gap, plus $\log_2 e = 1.4$,
because for small $q$ the second half of $H(q)$ is about $q \log_2 e$. For common terms bit packing
stays 1.3 to 1.7 bits above the line (1.75 instead of 0.08 bits at rank 1, 9.84 instead of 8.52 at
rank 1,000), because every block pays the width of its largest gap for all 128.

**Beyond bytes, decoding speed is query latency:** Google's "group varint" (one length tag
per four integers, Jeff Dean's WSDM 2009 keynote) and SIMD bit-unpacking (Lemire & Boytsov,
2015) exist to decode faster than memory can deliver. **When not to compress hard:** small or
write-heavy structures (the in-memory buffer of section 6) stay simple and uncompressed.

## 4. Boolean and phrase queries: intersecting postings fast

**The problem.** `wireless AND headphones` is the intersection of two sorted lists. If
"wireless" is in 148 documents and "headphones" in 9,918, a two-pointer merge walks both
lists: ~10,000 steps to find 84 matches. Most of that walking is wasted on the long list.

**The mechanism.** Three intersection algorithms, all in `inverted_index.hpp`, all checked
against `std::set_intersection` on 300 random pairs ($m$ and $n$ are the lengths of the short and the
long list):

| Algorithm | How | Steps, rare (148) AND common (9,918) | Best when |
|---|---|---|---|
| `intersect_linear` | two pointers, advance the smaller | 9,977 | lists of similar length |
| `intersect_skips` | every $\sqrt{n}$ entries a skip pointer; jump whole blocks that end below the target | 5,763 | on-disk postings read block by block |
| `intersect_gallop` | for each id of the short list, exponential then binary search in the long one: $O(m \log(n/m))$ | **1,714** | very different lengths (the common case) |

- **Why $\sqrt{n}$?** With a skip pointer every $s$ entries, reaching one target takes at most $n/s$
  jumps and then $s$ single steps. The sum $n/s + s$ is smallest at $s = \sqrt{n}$: for $n = 9{,}918$
  about 100 + 100 instead of 9,918.
- **Why $m \log(n/m)$?** Each search starts where the last one ended, so each of the 148 ids has only
  about 9,918 / 148 = 67 entries to look through. Doubling the stride (1, 2, 4, ..., 64) passes the id
  in about 6 steps, and halving that window finds its place in about 6 more. 12 steps for each of 148
  ids is about 1,800, close to the 1,714 measured.

Two rules make real engines fast: **intersect the rarest lists first** (`boolean()` sorts the
`must` lists by length) and **skip, don't scan** (Lucene's multi-level skip data makes
`advance(target)` cheap, so `rare AND common` costs about the same as `rare`).

**Semantics.** `boolean(must, should, must_not)` follows Lucene's `BooleanQuery`: every
`must` term, else at least one `should`; never a `must_not`. OR is a k-way merge (or a union
of sets); NOT is a filter on the result, never a starting point (`NOT x` alone means "almost
every document").

**Phrase queries** need positions. `"load balancer"` = documents containing both terms, where
some position $p$ of `load` has $p+1$ in the positions of `balanc`:

```cpp
// inverted_index.hpp, InvertedIndex::phrase
for (const int doc : boolean(terms)) {
    const auto follows = [&](int start) {  // is term i at position start + i, for every i?
        for (std::size_t i = 1; i < terms.size(); ++i) {
            const std::vector<int>& at = *positions_in(terms[i], doc);
            if (!std::binary_search(at.begin(), at.end(), start + static_cast<int>(i))) return false;
        }
        return true;
    };
    const std::vector<int>& starts = *positions_in(terms[0], doc);
    if (std::any_of(starts.begin(), starts.end(), follows)) out.push_back(doc);
}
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

**TF-IDF** scores each query term as tf x idf. The **term frequency** tf is how often the term
occurs in the document. The **inverse document frequency** idf $= \log(N/df)$ is large for a term
that few of the $N$ documents contain. It has two flaws visible in the figure below: repeating a
word 20 times scores 20x (spam wins), and long documents match more just by being long.

**BM25** (Robertson et al., the default in Lucene since 6.0 and in Elasticsearch since 5.0) fixes
both: the tf part levels off, and a long document needs more occurrences for the same points.
Numbers first, for a term that 2 of 14 documents contain, in a document of average length, with the
usual settings $k_1 = 1.2$ and $b = 0.75$. The idf is $\ln(1 + 12.5/2.5) = 1.79$. The tf part is
$2.2 \cdot tf / (tf + 1.2)$: 1 for one occurrence, 1.38 for two, 2.08 for twenty. So the term adds
1.79, 2.46 or 3.72 points, and twenty repetitions are worth twice as much as one, not 20 times. In
general:

```math
\text{score}(q, d) = \sum_{t \in q} \text{idf}(t) \cdot \frac{tf_{t,d} \cdot (k_1 + 1)}{tf_{t,d} + k_1 \cdot \left(1 - b + b \cdot \frac{|d|}{\text{avgdl}}\right)}
\qquad
\text{idf}(t) = \ln\left(1 + \frac{N - df_t + 0.5}{df_t + 0.5}\right)
```

Here $tf_{t,d}$ is how often term $t$ occurs in document $d$, $\lvert d \rvert$ the length of $d$
in terms (`dl` in the code), avgdl the average length, $N$ the number of documents and $df_t$ how
many of them contain $t$. In the idf, the two 0.5 keep the fraction finite when df is 0, and the 1
keeps the idf positive even for a term that every document contains.

```cpp
// inverted_index.hpp
double bm25_term(int tf, int df, int dl, double avgdl, int n_docs, double k1 = K1, double b = B) {
    const double norm = k1 * (1.0 - b + b * dl / avgdl);
    return bm25_idf(df, n_docs) * tf * (k1 + 1.0) / (tf + norm);
}
```

**Worked example** (the 14 sample documents, query `inverted index search` → terms
`invert, index, search`; $N = 14$, avgdl $= 102/14 = 7.29$). Document 4 ("A search engine builds
an inverted index of every term") has 7 terms, each query term once:

- norm $= 1.2 \cdot (1 - 0.75 + 0.75 \cdot 7/7.29) = 1.165$, so each tf=1 term gets
  $\text{idf} \cdot 2.2 / 2.165 = 1.016 \cdot \text{idf}$
- idf(invert) = idf(search) $= \ln(1 + 12.5/2.5) = \ln 6 = 1.792$ (df = 2);
  idf(index) $= \ln(1 + 11.5/3.5) = 1.455$ (df = 3)
- score $= 1.016 \cdot (1.792 + 1.455 + 1.792) = 5.121$, which is exactly what
  `./run search_geo/inverted_index` prints for this query: `[(4, 5.121), (5, 3.3), (13, 1.723)]`.

![BM25 shape](images/bm25_shape.svg)

**What to look at:** left, TF-IDF grows linearly with tf (20 repetitions = 20x the score) while
BM25 saturates at $\text{idf} \cdot (k_1+1)$ (dotted), because $tf/(tf + 1.2)$ goes 0.45, 0.63,
..., 0.94 at tf = 1, 2, 20 and never passes 1. With the default $k_1 = 1.2$ the 20th occurrence
adds almost nothing, and most of the gain is in the first 2–3. $k_1$ is the "how much does
repetition matter" knob. Right, the length norm at tf = 3: with $b = 0$ length is ignored; with the
default $b = 0.75$ a document 5x longer than average scores 46% less than an average-length one
(3.90 vs 7.24), and a very short one 24% more (8.96 at 0.1x). Short fields (titles) want small $b$;
long bodies want large $b$.

**Top-k with a heap.** `top_k` accumulates scores term-at-a-time, then keeps the best $k$ in a
min-heap of size $k$ (`TopK`): $O(M \log k)$ instead of sorting all $M$ matches. The root of the
heap is the worst of the best, the one a new hit has to beat. Equal scores are ordered by doc id
(`Better`); that total order lets the check match a brute-force sort exactly and makes the
distributed merge (section 7) reproducible.

**WAND: don't score what cannot win.** Each term has an upper bound on its contribution
(BM25 with the term's max tf and the shortest document containing it; Lucene stores such
"impacts" per block of postings). Walk documents in id order with one cursor per term:

```cpp
// inverted_index.hpp, top_k_wand (one turn of the loop)
std::stable_sort(cursors.begin(), cursors.end(),
                 [](const Cursor& a, const Cursor& b) { return a.doc() < b.doc(); });
const double theta = best.threshold();  // the score to beat
double sum = 0;
std::size_t pivot = 0;
for (; pivot < cursors.size(); ++pivot) {
    sum += cursors[pivot].bound;
    if (sum >= theta - 1e-9) break;  // slack: sums in another order round differently
}
```

For example, take three cursors with bounds 2, 3 and 4, sorted by their current document, and
$\theta = 4.5$. The first bound alone gives 2: too little. The first two give 2 + 3 = 5: enough, so
the second cursor is the pivot. No document before the pivot document can beat $\theta$ (only the
cursors before the pivot point at it, and their bounds sum below $\theta$), so those cursors jump
straight to it.

Measured: on 50 two-term queries (one common, one rarer term) over the 20,000-document corpus,
WAND fully scored **13.4%** of the 341,553 matching documents (`inverted_index.cpp` step 4); on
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
  (`SegmentedIndex::add`).
- **Merges** rewrite segments into one, dropping deleted docs (`merge_segments`); Lucene's
  default `TieredMergePolicy` merges similar sizes, like size-tiered compaction.

Measured (`inverted_index.cpp` step 5): 3,000 adds with a refresh every 200 docs, then 300 updates,
end in **4 segments** after **4 merges that rewrote 3,240 documents**. So each document was written
$(3{,}300 + 3{,}240) / 3{,}300 = 2.0$ times: a write amplification of 2 even at this toy scale.
Before the final merge, 240 tombstoned documents still sit inside segments and BM25 uses
$N = 3{,}240$ instead of 3,000.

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

```cpp
// distributed_search.hpp, merge_top_k: the heap holds the best unread hit of every shard
while (!heads.empty() && std::ssize(out) < k) {
    const Head best = heads.top();
    heads.pop();
    out.push_back(hit(best));
    if (best.at + 1 < lists[best.list].size()) heads.push({best.list, best.at + 1});
}
```

Why $k$ per shard is enough: if a document is in the global top $k$, at most $k-1$ documents
anywhere beat it, so at most $k-1$ on its own shard do: it is in its shard's top $k$. **Deep
pagination breaks this economy:** page 1,001 (`from=10000, size=10`) makes every shard return
10,010 hits, and on 20 shards the coordinator sorts 200,200 to return 10. That is why
Elasticsearch caps `from + size` at 10,000 by default (`index.max_result_window`) and offers
`search_after` (a cursor: "the 10 after this sort key").

**Global vs local IDF.** Each shard computes BM25 with its own $N$, avgdl and $df$, so
scores from different shards are not comparable. Measured on 8 shards of an 8,000-document
corpus (200 queries, `./run search_geo/distributed_search`):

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
call is slow with probability $p$, independently of the others, all $S$ of them are fast with
probability $(1 - p)^S$. So a query over $S$ shards is slow with probability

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

![Scatter-gather tail latency](images/scatter_gather_tail.svg)

**What to look at:** left, p99 jumps to the hiccup level at 2 shards, and at 128–256 shards
even the **median** query hits a hiccup: $0.99^{69} = 0.5$, so from 69 shards on more than half of all
queries contain a slow call. Hedging (re-send to another replica after 20 ms, take
the first reply) cuts p99 from ~156 to ~35 ms at 16 shards for 1.3% extra requests, because both
copies are slow with probability only $p^2 = 10^{-4}$, as long as the two are slow for unrelated
reasons (in an overload they are not: see interview question 13). At 256 shards still about
$256 \cdot 10^{-4} = 0.026$, or 2.6%, of queries see a double hiccup, more than p99 tolerates. (At 1
shard 1% of the calls are slow, so p99 sits between the slowest fast call and the fastest slow
one and jumps from run to run: 74 ms in the table, 24 ms in the figure.) Right, formula vs
simulation. See Dean & Barroso's "The Tail at Scale", and
[`../estimation/`](../estimation/) and [`../reliability/`](../reliability/).

**Replicas** give read throughput, availability, and the second copy that hedging needs.
**Shard sizing:** many small shards multiply fan-out; a few huge ones make recovery slow
(Elastic's guidance is on the order of tens of GB per shard). Naturally scoped queries (one
tenant, one mailbox, one city) should route to one shard instead of fanning out.

### 7.1 Replicating an index: primaries, in-sync copies and failover

**The problem.** A shard is one machine's piece of the index. When that machine dies, its
documents silently vanish from every result list (a recall loss, not an error), and one copy
caps the shard's QPS. Replication fixes both, but a search index replicates differently from
a database: every write goes through analysis and a refresh before anyone can see it.

**The write path** (Elasticsearch's data replication model, a primary-backup design based on
Microsoft's PacificA paper):

```mermaid
sequenceDiagram
    participant C as Client
    participant N as Coordinating node
    participant P as Primary of shard 3
    participant R1 as Replica 1 in-sync
    participant R2 as Replica 2 in-sync
    participant M as Master
    C->>N: index doc 42
    N->>P: route by hash of doc id
    P->>P: validate, analyze, index, assign sequence number
    par forward in parallel
        P->>R1: same operation with primary term and seq no
        P->>R2: same operation with primary term and seq no
    end
    R1-->>P: ok
    R2--xP: timeout
    P->>M: remove replica 2 from the in-sync set
    M-->>P: removed, start rebuilding a copy elsewhere
    P-->>N: ack
    N-->>C: 201 created
```

- **In-sync copies, not a quorum.** The master keeps, per shard, the set of copies guaranteed
  to hold every acknowledged operation. The primary acknowledges only after *every* in-sync
  copy has applied the write; a failed replica is first removed from the set (by the master),
  then the write is acknowledged. `wait_for_active_shards` (default 1) is a pre-check before
  the write, not a quorum on the acknowledgement.
- **Failover.** The master promotes an in-sync replica and bumps the shard's **primary term**;
  replicas reject operations carrying a stale term, which fences a partitioned old primary (the
  fencing token of [`../consensus/`](../consensus/)), and copies realign by sequence number.
  In-flight writes wait (up to 1 minute by default). Case study 16.7 is how this design came
  to be.
- **Reads.** Any in-sync copy can serve a search, so replicas multiply read throughput; but
  copies refresh independently and hold different deleted documents, so they can disagree by a
  refresh interval and score differently (section 6): pin a user with `preference`.

**Document vs segment replication**, the statement-vs-physical choice of
[`../replication/`](../replication/):

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Document (logical)** | every replica re-analyzes and re-indexes each operation | replicas independent and promotable at once; little network | indexing CPU x (1 + replicas) | the default in Elasticsearch and OpenSearch |
| **Segment (physical)** | only the primary indexes; replicas copy new segment files after each refresh or merge | indexing CPU paid once (OpenSearch reported up to 25% higher ingest throughput with 1 replica) | replicas lag by refresh + copy; merges re-ship big files; the primary is the bottleneck as replicas grow | heavy ingest, 1–2 replicas (OpenSearch 2.7+, Lucene NRT replication) |

**When not to add replicas:** they add read capacity and availability, never write capacity
or a cure for fan-out latency. For an initial bulk load, Elastic's indexing-speed guide
recommends 0 replicas, then add them.

### 7.2 Facets and aggregations: doc values and the shard_size error

**The problem.** A product search shows "Brand: Acme (1,204) · Zen (998) · ..." next to the
results: counts per value over the *matching* documents. The inverted index points the wrong
way (value → documents).

**Doc values** are the column kept next to the inverted index: document → ordinal into the
field's sorted dictionary, written per segment and read through the page cache (on by default
for Elasticsearch `keyword` and numeric fields; analyzed `text` needs on-heap `fielddata`,
off by default). A facet is one pass over the matching doc ids:

```cpp
// aggregations.hpp, DocValues::facet_counts
std::vector<i64> count(terms.size());
for (const int doc : matching) ++count[ords[doc]];  // small integers, no strings
Counts out;
for (std::size_t o = 0; o < terms.size(); ++o)
    if (count[o]) out[terms[o]] = count[o];
```

`./run search_geo/aggregations`: 200,000 products and 4,998 distinct brands cost **13 bits
per document** (370 KB, dictionary included) instead of 1,800 KB of raw strings. The same
column serves sorting by a field and returning field values for the top hits.

**The distributed terms aggregation is approximate.** On a sharded index, each shard returns
only its top `shard_size` (term, count) pairs; the coordinator sums them and returns the top
`size`. A brand that is big overall but just below the cut on some shards is undercounted, and
a brand that is huge on one shard can displace it. Elasticsearch's default is
`shard_size = size x 1.5 + 10` (25 for the top 10). Measured on 30 catalogs of 40,000 products,
500 brands, 8 topic-routed shards (each market has its own favourite brands):

| shard_size | top 10 identical to brute force | worst undercount | true count within the reported bound |
|---|---|---|---|
| 10 (= size) | **0/30** | 369 | 30/30 |
| 25 (default) | 23/30 | 42 | 30/30 |
| 50 | 26/30 | 42 | 30/30 |
| 100 | 28/30 | 42 | 30/30 |
| 500 (every brand) | 30/30 | 0 | 30/30 |

In catalog 0 with `shard_size = 10`, three brands that are each a local favourite on a single
shard took places 8–10 and pushed out the true 8th–10th brands. The coordinator knows how
wrong it might be: a shard that did not return term $t$ has $\text{count}(t) \le$ the smallest
count it did return, so the true count is at most the reported count plus the sum of those
(`doc_count_error_upper_bound`; `brand0419` was reported at 333 with bound +445, true 344).
The check verifies reported ≤ true ≤ reported + bound for every bucket, and that
`shard_size = size` gets the top 10 wrong on every catalog (the negative control).

**Exact options**, when counts are shown as facts: route documents by the aggregated field;
ask every shard for exact counts of the candidate terms in a second round; or page through all
buckets (`composite` aggregation). Distinct counts and percentiles are approximate anyway (HLL
and t-digest sketches, [`../probabilistic/`](../probabilistic/)). **When not to aggregate
here:** billing and anything audited belong in the database or OLAP warehouse; search facet
counts are a navigation aid.

## 8. Ranking pipelines, vector search and the indexing pipeline

### 8.1 Multi-stage ranking

BM25 is a cheap first stage. Production search runs a funnel, where each stage sees ~10x fewer
documents but may spend 100x more on each, so the last stage usually sets the bill (design
[`29`](../interviews/29-recommendation-system.md) works one funnel through: 2,000x the cost per item
on 10x fewer items):

```mermaid
flowchart LR
    Q["Query + user context"] --> R1["Retrieval<br/>BM25 over inverted index<br/>and/or ANN over embeddings<br/>~1,000s of candidates"]
    R1 --> R2["Light ranker<br/>features + GBDT or<br/>learning-to-rank<br/>~100s"]
    R2 --> R3["Heavy ranker<br/>neural cross-encoder or<br/>large model<br/>~10s"]
    R3 --> B["Business rules<br/>dedup, diversity,<br/>ads, filters"]
    B --> U["Top 10 to the user"]
```

- **Lexical retrieval** (this module) matches words; **semantic retrieval** embeds queries and
  documents with a *two-tower* model (query and document towers trained so relevant pairs have a
  high dot product: multiply number by number and add, (1, 2) · (3, 4) = 3 + 8 = 11; YouTube's 2016
  recommender paper is the classic candidate generation + ranking split) and finds nearest vectors
  with an approximate nearest-neighbour index (HNSW, IVF-PQ). Many systems run both and fuse the
  lists (reciprocal rank fusion: a document's score is the sum of 1/(60 + its rank) over the
  lists).
- **Features** for later stages (per-field BM25, freshness, popularity, CTR, distance,
  personalization) are often the real latency cost, hence the shrinking candidate counts.

### 8.2 Vector search: why exact k-NN does not scale

**The problem.** Semantic retrieval, image search, recommendations and RAG all ask "the $k$ vectors
closest to this one". A *vector* here is a list of numbers that a model computes from a text or an
image (its *embedding*), such that similar things get nearby lists; its *dimension* is how many
numbers it has. Distance is Pythagoras: from (0, 0) to (3, 4) it is $\sqrt{3^2 + 4^2} = 5$, and in
768 dimensions you add 768 squared differences instead of two. A 768-dimension float32 embedding is
3 KB, so 100 million documents are ~300 GB of raw vectors; an exact scan reads all of it per query,
about 3 s at a server's ~100 GB/s of memory bandwidth, and in high dimensions space partitioning
(k-d trees) degrades to a scan: a box half as wide in each of 32 dimensions holds only $2^{-32}$ of
the space, so a neighbourhood with enough points in it touches almost every cell. **Approximate
nearest-neighbour (ANN)** indexes trade a little *recall* (the fraction of the true $k$ nearest
returned) for orders of magnitude fewer distance computations. `vector_search.hpp` builds the two
dominant families, graphs (HNSW) and clustering (IVF), on 3,000 vectors of 32 dimensions from 24
overlapping Gaussian clusters, and counts cost in distance computations (deterministic; wall-clock
is proportional).

### 8.3 HNSW: a navigable small-world graph with a skip-list hierarchy

**The idea** (Malkov & Yashunin, arXiv 2016, IEEE TPAMI 2018). Greedy routing on a proximity
graph: hop to whichever neighbour is closest to the query until none is closer. On one flat
graph (NSW) that wastes hops crossing the space in short steps, so HNSW adds a skip-list-like
hierarchy: every node is on layer 0, and its top layer is drawn once at insert time as

```math
l = \left\lfloor -\ln(U) \cdot m_L \right\rfloor, \quad U \sim \text{Uniform}(0, 1], \quad m_L = \frac{1}{\ln M}
\quad\Longrightarrow\quad P(\text{level} \ge l) = e^{-l/m_L} = M^{-l}
```

The last step in words: a level of $l$ or more needs $-\ln(U) \cdot m_L \ge l$, that is
$U \le e^{-l/m_L}$, and a uniform number is below $x$ with probability $x$. So each layer holds
~1/M of the one below: sparse upper layers with long links cross the space in a few hops, dense
lower layers refine. Measured with $M = 8$ on 3,000 vectors: **2,624 / 333 / 38 / 5** nodes have
top layer 0 / 1 / 2 / 3, against 2,625 / 328 / 41 / 5 expected ($3000 \cdot (8^{-l} - 8^{-(l+1)})$:
those that reach layer $l$ but not the next).

```mermaid
flowchart TD
    Q["query q starts at the entry point on the top layer"] --> L2["Layer 2: about n/M^2 nodes, long links<br/>greedy, ef = 1"]
    L2 -->|"closest node = entry point below"| L1["Layer 1: about n/M nodes<br/>greedy, ef = 1"]
    L1 -->|"entry point"| L0["Layer 0: all n nodes, up to 2M links each<br/>beam search keeping the ef closest"]
    L0 --> K["return the k closest of the ef found"]
```

**Search on one layer** (Algorithm 2) keeps a min-heap of candidates to expand and a max-heap
of the best `ef` found, and stops when the closest unexpanded candidate is farther than the
worst of those `ef`. That is a bet, not a proof: a farther node can still lead to a closer one. That
is why recall can stay below 1, and why a larger `ef` raises it (table below).

```cpp
// vector_search.hpp, HNSW::search_layer
while (!candidates.empty()) {
    const Near c = candidates.top();  // the closest node not expanded yet
    candidates.pop();
    if (std::ssize(found) >= ef && c.distance > found.top().distance) break;  // top(): the worst kept
    for (const int e : links[c.id][layer]) {
        if (visited[e]) continue;
        visited[e] = true;
        const Near next{dist(q, vectors[e]), e};
        if (std::ssize(found) < ef || next.distance < found.top().distance) {
            candidates.push(next);
            if (allowed && !allowed(e)) continue;  // with a filter: only allowed nodes
            found.push(next);
            if (std::ssize(found) > ef) found.pop();
        }
    }
}
```

**Insert** (Algorithm 1): draw $l$; descend greedily (ef = 1) through the layers above $l$; on
each layer from $\min(l, \text{top})$ down to 0, beam-search with `ef_construction`, keep $M$
neighbours, link **both ways**, and re-select the links of any neighbour that now exceeds
$M_{max}$ ($M$ above layer 0, $M_{max0} = 2M$ on it, the paper's recommendation). The $M$ are
not simply the closest (Algorithm 3) but chosen by the **heuristic** of Algorithm 4: closest
first, keeping a candidate only if it is closer to the new node than to every neighbour kept:

```cpp
// vector_search.hpp, HNSW::select_neighbors (heuristic)
for (const Near& c : work) {  // closest first
    if (std::ssize(kept) == m) break;
    const bool new_direction = std::all_of(kept.begin(), kept.end(), [&](const Near& r) {
        return c.distance < dist(vectors[c.id], vectors[r.id]);
    });
    (new_direction ? kept : discarded).push_back(c);  // discarded: reachable through a kept neighbour
}
```

Without it, a node at the edge of a dense cluster spends all $M$ links inside it and the graph
breaks into islands. (The paper's optional `extend_candidates` and `keep_pruned` flags are
implemented, both off, as in hnswlib; shrinking node $i$ with `extend_candidates` must pass
$i$ as `exclude`, since $i$ is its neighbours' neighbour: without it the check counts 218 self-loops
on 500 vectors.) Measured by
`./run search_geo/vector_search` (200 queries; brute force costs 3,000 distances):

| `ef` (search beam) | 10 | 20 | 40 | 80 | 160 |
|---|---|---|---|---|---|
| recall@10 | 0.740 | 0.862 | 0.946 | 0.983 | 0.998 |
| distance computations per query | 164 | 237 | 370 | 607 | 1,008 |
| vs brute force | 5.5% | 7.9% | 12.3% | 20.2% | 33.6% |

| Variant (ef = 40) | recall@10 | distances | index size, build cost |
|---|---|---|---|
| $M = 4$ / 8 / 16 | 0.836 / 0.946 / 0.986 | 219 / 370 / 557 | 468 / 525 / 593 KB; 372 / 650 / 810 distances per insert |
| $M = 8$, "M closest" instead of the heuristic | 0.926 | 332 | |
| same, on 50 *tight* clusters: heuristic vs M closest | **1.000 vs 0.778** | 182 vs 135 | |
| $M = 8$, links in one direction only (negative control) | **0.000** | 3 | |

The heuristic matters most on clustered data, exactly the paper's claim. One-directional links are
useless: every link points to an *earlier-inserted* node, so **every node inserted after the entry
point is unreachable**. The entry point is the highest-level node, not necessarily an old one (here
node 33, top layer 3), and the 33 older nodes were linked by equally crippled inserts: 2 nodes are
reachable on layer 0, hence ~3 distance computations and recall 0. Vectors are 384 KB of the 525
KB; at 768 dimensions and $M = 16$ the links are ~128 bytes next to a 3 KB vector: **HNSW's memory
is the vectors**, all in RAM.

![ANN recall vs cost, and filtered search](images/vector_search.svg)

**What to look at:** left, every point is (cost, recall) for one knob setting; up and to the
left is better, and the dotted line is brute force at 3,000. HNSW with $M = 8$ reaches 0.95
recall at ~370 distance computations (12% of brute force) and 0.998 at ~1,000; $M = 16$ is
better per query at high recall, $M = 4$ caps out lower. IVF (red, section 8.4) needs roughly
twice the distance computations of HNSW for the same recall here (887 for 0.962, where HNSW
needs ~470). The other two panels are section 8.5.

**Operating HNSW.** `ef` is per query (recall vs latency, ≥ $k$); $M$ and `ef_construction`
are fixed at build (recall ceiling, memory, build time); pgvector defaults to $m = 16$,
`ef_construction = 64`, `hnsw.ef_search = 40`. Deletes are tombstones that still route
searches until a rebuild, and Lucene builds one graph *per segment* (section 6), so queries
visit every segment's graph and merges rebuild graphs in CPU. Measure recall against brute
force on sampled real queries and alarm on it like any SLO. **When not to use HNSW:** vectors
that do not fit in RAM (IVF-PQ or a disk graph such as DiskANN), small corpora (10^5 vectors
scan in milliseconds, exactly), or mostly highly selective filters (section 8.5).

### 8.4 IVF and product quantization

**IVF** (inverted file) is the clustering alternative, the geohash idea of section 11 in high
dimensions. **k-means** finds `nlist` centres (centroids) by repeating two steps: give each vector
to its nearest centre, then move each centre to the average of its vectors. Each vector is stored
in its nearest centroid's list, and a query scans only the `nprobe` closest lists. Neighbours
across a cell border are missed at `nprobe = 1`, exactly like a single-cell geohash search:

| nprobe (of nlist = 54 ≈ √n) | 1 | 2 | 4 | 8 | 16 | 54 |
|---|---|---|---|---|---|---|
| recall@10 | 0.506 | 0.682 | 0.807 | 0.898 | 0.962 | **1.000** |
| distance computations | 125 | 171 | 266 | 472 | 887 | 3,054 |

`nprobe = nlist` equals brute force exactly (the check verifies it). Why nlist ≈ √n: a query computes
one distance per centroid and then scans nprobe lists of about n/nlist vectors, together
nlist + nprobe · n/nlist (54 + 56 = 110 for nprobe = 1; 125 measured, because big lists also attract
more queries). That sum is smallest at nlist = √(nprobe · n). The FAISS guidelines size
`nlist` around $C\sqrt{n}$ (4√n to 16√n below a million vectors). IVF costs more distance
computations than HNSW at equal recall, but builds fast, deletes easily and composes with
**product quantization**: cut each vector into, say, 64 sub-vectors, store each as the one-byte
id of its nearest of 256 sub-centroids (3 KB becomes 64 B), score with lookup tables and
re-rank a shortlist with full vectors (Jégou, Douze, Schmid, 2011). IVF-PQ is how
billion-vector indexes fit in RAM (case study 16.8).

### 8.5 Filtered vector search: pre-filter, post-filter or filter during traversal

**The problem.** Real queries carry filters ("similar products *in stock in my country*",
"documents *this user may read*"), and the obvious way to combine them with ANN is wrong:

| Strategy | How | Recall | Cost |
|---|---|---|---|
| **Post-filter** | ANN top `ef`, then drop what fails the filter | collapses as the filter narrows: fewer than $k$ hits | one unfiltered search |
| **Filter during traversal** | walk every node, but only allowed ones enter the result beam | high | grows as the filter narrows (~ef/selectivity nodes: to collect 40 allowed ones when 1 in 10 is allowed you walk past about 400) |
| **Pre-filter + exact scan** | allowed ids from an inverted index or bitmap, exact distances | exact | selectivity x n distances |

Measured (`filtered_comparison`, filter `tag < s`, $k = 10$, ef = 40, 3,000 vectors):

| selectivity | post-filter: hits returned, recall | in-traversal: recall, distances | pre-filter: distances |
|---|---|---|---|
| 50% | 10.0, 0.933 | 0.983, 609 | 1,493 |
| 10% | **3.8**, 0.380 | 1.000, 1,890 | 277 |
| 2% | **0.5**, 0.049 | 1.000, 3,005 | 56 |

At 10% post-filtering returns 3.8 hits for a `LIMIT 10`, exactly pgvector's documented arithmetic
(10% of `ef_search = 40` is 4 rows; pgvector 0.8 added iterative index scans for it). Filtering
during traversal keeps recall at 1.0 but at 2% visits the whole graph: 3,005 distances, more than
brute force and ~54x more than scanning the 56 allowed vectors. In the figure's middle panel
post-filter recall and hits (orange) fall with selectivity while in-traversal recall (blue) stays
flat; in the right panel the two cost curves cross near 30% at this tiny $n$. Traversal cost grows
roughly like $a/s$ (here $a \approx 300$) and the scan like $s \cdot n$. The two are equal at
$s = \sqrt{a/n}$: 0.32 for $n = 3000$, but 0.0017 for $n = 10^8$. So the crossover moves to far
smaller selectivities, but it always exists. Engines therefore *plan* per query: Lucene's filtered
kNN query searches exactly when the filter matches fewer than $k$ documents or the graph search
visits too many vectors; Weaviate switches to a flat search below a configurable filter size. Two
more traps: a filter **correlated** with the query (allowed vectors far away) makes the traversal
wander, which ACORN (Patel et al., SIGMOD 2024) addresses with denser graphs whose filtered
subgraphs stay navigable; and **multi-tenant** filters are usually better served by a partition or
index per tenant than by a filter at all.

### 8.6 The indexing pipeline

The source of truth is usually a database; the index is a derived,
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

**The mechanism: a trie where every node caches its top-k.** `trie.hpp`:

```cpp
// trie.hpp, TopKTrie::_recompute
std::vector<Suggestion> candidates;
for (const auto& [letter, child] : node.children)
    candidates.insert(candidates.end(), child->top.begin(), child->top.end());
if (node.count > 0) candidates.push_back({prefix, node.count});
node.top = best_of(std::move(candidates), k);  // sort by popularity, keep the first k
```

A node's top-k is the best $k$ of its own term plus its children's cached top-k lists: any term in
the subtree's top $k$ must be in its child subtree's top $k$, because fewer than $k$ terms beat it
anywhere (the same argument as for shards in
[section 7](#7-distributed-search-sharding-scatter-gather-global-idf-and-the-tail)). So
`suggest(prefix)` walks `len(prefix)` nodes and returns a precomputed list; `set_count` repairs the
lists only on the path from the changed term to the root,
$O(\text{depth} \cdot \text{fanout} \cdot k)$.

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

![Typeahead cost](images/typeahead_cost.svg)

**What to look at:** left, nodes visited per keystroke for 400 queries from a 300,000-query
Zipf log (18,380 distinct, a 48,172-node trie). Uncached: the empty prefix walks all 48,172
nodes, one letter ~3,700, two ~750, three ~65: **the shortest prefixes, typed first and most
often, cost the most**. Cached: the prefix length (1–6 nodes). Right, memory: top 10 at every
node is 72,701 entries (1.5x the nodes); a prefix table for lengths 1–4 is ~28k entries, with
longer prefixes falling back to the trie (`PrefixHashTable::suggest` returns `std::nullopt`).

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

**When not to use a trie.** For prefix search over a field of an existing search index (product
names), an edge-n-gram analyzer or Lucene's completion suggester (an FST in memory) is less to
operate. For fuzzy typo-tolerant matching, you need edit-distance automata or n-gram similarity,
not an exact-prefix trie. See [`../interviews/08-typeahead.md`](../interviews/08-typeahead.md).

## 10. Why "near me" needs its own index

**The problem.** "Restaurants within 1 km of (48.8584, 2.2945)." The obvious schema is a
table with `lat` and `lng` columns and a B-tree on each (or on `(lat, lng)`):

```sql
SELECT id FROM places
WHERE lat BETWEEN 48.8494 AND 48.8674 AND lng BETWEEN 2.2808 AND 2.3082;
```

A B-tree orders by one key. The `lat` range selects a **band 2 km tall around the entire
planet**; the `lng` condition is only a filter on that band (in a composite `(lat, lng)`
index the second column helps only among rows with *equal* `lat`). The band is 0.018 degrees tall (one
degree of latitude is 111 km, so 2 km). With, say, 200 million
places spread evenly over ~120 degrees of populated latitude, it holds about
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
`./run search_geo/geo_visual` does it for the Eiffel Tower step by step:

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
(`./run search_geo/geohash`):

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

Width shrinks with $\cos(\text{lat})$, because the circle of latitude $\varphi$ is $\cos\varphi$
times as long as the equator and is still cut into the same number of cells: at Paris (48.86° N) a
length-5 cell is 3.2 km x 4.9 km and a length-6 cell 805 m x 611 m. Near the poles cells become
slivers; that distortion is the main geometric weakness of any lat/lng grid.

**The edge problem.** A shared prefix means "close", but close does not mean a shared prefix.
Two points 1.4 m apart on either side of the Greenwich meridian (51.4779, ∓0.00001) encode as
`gcpuzgrb` and `u10hb520`: **common prefix length 0**. The same happens at the equator and
along every cell edge at every level, so a geohash query always reads the cell **and its 8
neighbours**. `neighbors()` steps one cell from the centre in each direction, wraps longitude
across ±180° (Fiji's neighbours have unrelated prefixes) and returns `std::nullopt` beyond a pole.

**The 3x3 query.** Pick the finest precision whose cell is at least as tall *and* wide (in
degrees at this latitude) as the circle's half-extent; then a circle around any point of the
centre cell stays inside the 3x3 block:

```cpp
// geohash.hpp, choose_precision (reach.dlat, reach.dlng: the circle's half-height and half-width)
for (int p = 1; p <= max_precision; ++p) {
    const CellSize cell = cell_size_deg(p);
    if (cell.height >= reach.dlat && cell.width >= reach.dlng) best = p;
}
```

For 500 m at the Eiffel Tower that is precision 6; for 1 km precision 5 (a precision-6 cell
is only 611 m tall). Each cell is one key range (`GeohashIndex::prefix_scan` binary-searches a sorted
list of 12-character keys, like a B-tree range scan); candidates are then filtered by exact
**haversine** distance, the distance along the surface of a sphere of radius $R = 6371$ km:

```math
d = 2R \arcsin \sqrt{\sin^2 \frac{\Delta\varphi}{2} + \cos\varphi_1 \cos\varphi_2 \sin^2 \frac{\Delta\lambda}{2}}
\qquad \varphi = \text{latitude},\ \lambda = \text{longitude}
```

Over a few km the Earth is flat enough for Pythagoras: 111.32 km per degree of latitude, and
$111.32 \cdot \cos\varphi$ km per degree of longitude.

![Geohash cells around the query](images/geohash_grid.svg)

**What to look at:** 1,500 synthetic points around the Eiffel Tower and the precision-6 grid. The
orange 3x3 block holds all **138 hits** within 500 m (red) but also 583 candidates that are farther
(blue): the 3x3 block is ~2.4 km x 1.8 km to cover a 1 km-wide circle. The centre cell `u09tun`
alone holds only **67 of the 138**: the query point sits near the cell's east edge, and the 1
km-wide circle is also taller than the 611 m cell, so half the circle spills into the neighbours.
The check measures the same thing over 140 random queries: a single-cell search has **recall 0.61**
(2,204 points missed), the 3x3 search and the exact cover both match brute force exactly.

**Exact covers trade seeks for reads.** `cover_circle` lists every cell at a chosen
precision that intersects the circle: finer cells waste fewer candidates but each is a seek.

![Geohash query cost vs precision](images/geo_query_cost.svg)

**What to look at:** 60,000 points around Paris; radius 1 km (blue) and 5 km (orange). Left: seeks
grow toward 32x per character once cells are smaller than the circle, because one more character
cuts every cell into 32 (1 km: 3 cells at precision 5, 16 at 6, 238 at 7, 6,766 at 8). Right:
candidates read fall toward the true hit count (813 for 1 km): 10,934 at precision 5, 2,068 at 6,
938 at 7. The stars are the 3x3 method: 9 seeks but **26,499 candidates** for the 1 km query (33x
the hits). The sweet spot is where the circle spans a few cells (precision 6–7 here: 16–238 seeks,
1.15–2.5x the hits). Real libraries pick it the same way: S2's `RegionCoverer` takes `max_cells`
(default 8) and a level range. In the check, a cover one precision finer than the 3x3 choice reads
3.3x fewer candidates (8,803 vs 29,169 over 140 queries).

**When not to use geohash:** polygons need real geometry (R-trees, S2 coverings); high
latitudes suffer from distortion; a native spatial index (PostGIS, Elasticsearch `geo_point`,
MongoDB `2dsphere`) is simpler when you have one. Geohash shines on a plain sorted KV store,
or as a cell id to shard, cache or aggregate by.

## 12. Quadtrees: cells that adapt to density

**The problem.** A fixed grid has one cell size for Manhattan and for the Sahara. Pick it small
and the desert is millions of empty cells; pick it large and a downtown cell holds thousands of
points that every query must scan.

**The mechanism.** Start with one square; when a leaf holds more than `capacity` points,
split it into four quadrants and push its points down (`QuadTree::split`). Dense areas get deep,
small leaves; sparse areas stay as one big leaf. Queries descend only into children whose
rectangle intersects the query.

![Quadtree vs fixed grid](images/quadtree.svg)

**What to look at:** 6,000 points in a 100 x 100 km "city" with downtowns (80% of points) and
suburbs. With capacity 16 the quadtree has 919 leaves, depth 8, **no leaf over 16 points**; a fixed
32 x 32 grid (1,024 cells) has a fullest cell of **291 points** and a long overloaded tail (right,
log scale). On 20,000 points (`./run search_geo/quadtree`): 2,830 leaves, depth 9 (smallest cell
195 m), while a 64 x 64 grid has 1,152 empty cells and a fullest cell of 253.

**k-nearest neighbours, best-first.** Put the root in a priority queue keyed by the minimum
possible distance from the query to its rectangle: along each axis the gap is
$\max(x_0 - x, 0, x - x_1)$, which is 0 between the two sides, and Pythagoras joins the two gaps.
Pop: a node pushes its children (keyed by their rectangle distance) or its points (keyed by true
distance); a *point* that pops is provably the next nearest, because nothing left in the queue can
be closer.

```cpp
// quadtree.hpp, QuadTree::knn (core)
const auto [distance, is_point, id, node] = queue.top();
queue.pop();
if (is_point) {
    r.hits.push_back({id, distance});  // the next nearest, guaranteed
} else if (!node->is_leaf()) {
    for (const Node& child : node->children)
        queue.push({min_dist_to_rect(q, child.rect), 0, nodes++, &child});
}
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

![Z-order vs Hilbert](images/space_curves.svg)

**What to look at:** left and middle, the two curves on an 8 x 8 grid (green start, red end); the
red 3x3 query needs 5 key ranges on Z-order and 4 on Hilbert. On a 64 x 64 grid, **2,047 of 4,095**
Z-order steps land on a non-adjacent cell (up to 63 columns back and 1 row up, 64 cells along the
two axes), Hilbert **none** (`./run search_geo/space_curves`). The 2,047 is no accident: from an
even position only the last bit changes, which is one cell to the right, and every step from an odd
position jumps. Right, mean ranges per random square query: 2.6 vs 1.9 (side 2), 6.1 vs 3.9 (4),
13.8 vs 7.7 (8), 29.0 vs 15.5 (16). A square of side $q$ needs about $q$ ranges on Hilbert and
nearly $2q$ on Z-order: Hilbert needs about half the seeks.

**Google S2** projects the sphere onto a cube, puts a quadtree on each of the 6 faces and orders
cells along a Hilbert curve. A cell id is a 64-bit integer (3 face bits, then 2 bits per level,
levels 0–30), so containment and ranges are integer comparisons. Average area = Earth's surface
($5.1 \times 10^{8}$ km²) $/ (6 \cdot 4^{L})$: level 12 ≈ 5 km², level 30 ≈ 0.74 cm². The cube is
far less distorted near the poles than a lat/lng grid.

**Uber H3** tiles the sphere with hexagons on an icosahedron: 16 resolutions; resolution 0 has 122
cells (110 hexagons + 12 unavoidable pentagons: Euler's formula, corners − edges + faces = 2,
forces exactly 12 when three cells meet at every corner) and each finer one ~7x more, so area
$\approx 5.1 \times 10^{8} / (122 \cdot 7^{r})$ km²: ≈ 5 km² at resolution 7, ≈ 0.1 km² at 9.
Hexagons have **6 neighbours at equal centre distance** (a square grid has 4 at 1 and 4 at
$\sqrt 2$), so rings, smoothing and flows are uniform: ideal for supply/demand aggregation (case
study 16.5). The price: 7 hexagons don't exactly tile their parent, so the hierarchy is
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

**Radius search:** choose a cell level from $r$ (section 11), cover, range-scan each cell, filter
by exact distance (haversine; the ellipsoid only below 0.5% error), sort by distance or a ranking
score. **k-nearest:** the radius is unknown, so **expand** (double the radius until $k$ results,
1–3 rounds in practice), **ring-search** a grid (`GridIndex::knn`, section 15) or go **best-first**
on a tree (section 12). Two subtleties interviewers probe: a point in ring 1 can be farther than
one in ring 2, so "found $k$" is not a stopping rule (from the middle of your cell, the corners of
ring 1 are 2.1 cell widths away, but ring 2 starts at 1.5); and "nearest" usually means *travel
time*, so production re-ranks geometric candidates with a routing engine.

| Store | Geo index | Notes |
|---|---|---|
| Redis | `GEOADD`/`GEOSEARCH`: a sorted set scored by a 52-bit geohash | in memory; one key = one shard, shard by region yourself |
| PostgreSQL + PostGIS | GiST (R-tree), `ST_DWithin` | polygons, joins, transactions |
| Elasticsearch / OpenSearch | `geo_point` on Lucene BKD trees | geo filter + text + ranking in one query |
| DynamoDB / Bigtable / Cassandra | none: key = geohash or S2 prefix + id | you implement the covering (AWS published a geohash library for DynamoDB) |

**Read-mostly places**
([`../interviews/13-proximity-service.md`](../interviews/13-proximity-service.md)) change rarely:
build the index offline, replicate it to every read node, cache per (cell, filters). 200 million
places x ~100 bytes = 20 GB: one replicated in-memory dataset.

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
every $\Delta t$ moves $s = v \Delta t$. Take a uniformly random position in a $c \times c$
cell and a random heading $\theta$, with $s \le c$:

- The step moves $s\lvert\cos\theta\rvert$ sideways. It crosses a vertical edge if it starts within
  that distance of the edge, and that strip is a share $s\lvert\cos\theta\rvert/c$ of the cell. In
  the same way it crosses a horizontal edge with probability $s\lvert\sin\theta\rvert/c$.
- A step across a corner crosses both and would be counted twice, so subtract the product of the two
  once.
- Average over all headings. The area under $\lvert\cos\theta\rvert$ over a full turn is 4 and the
  turn is $2\pi$ long, so its average is $2/\pi = 0.64$. The same holds for
  $\lvert\sin\theta\rvert$, and the average of $\lvert\sin\theta\cos\theta\rvert$ is $1/\pi$.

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

![Driver grid churn and query cost](images/driver_grid.svg)

**What to look at:** left, formula vs simulation over two decades of cell size: churn falls as
$1/c$. Right, 20,000 drivers in 50 x 50 km: smaller cells mean fewer drivers examined (5-NN: ~8 at
50 m, ~400 at 3 km) but far more **cells probed** (~1,700 for a 1 km radius at 50 m); the curves
cross around 300–1,000 m. With 500 m cells (`./run search_geo/driver_index`) a 1 km query examined
40 drivers to return 28, and the 5 nearest took 2 rings.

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
  weights "taper off" with repetition (tf saturation, section 5) combined with PageRank (the share of
  time that a surfer who clicks links at random spends on the page).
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

### 16.7 Elasticsearch under Jepsen: lost writes and the replication redesign (failure)

- **Context:** Elasticsearch replicates each shard from a primary to replicas (section 7.1);
  in 2014 master election used its own "Zen" discovery protocol.
- **Problem:** Kyle Kingsbury's Jepsen analyses (2014, 2015) showed that during network
  partitions a cluster could run two primaries for a shard and lose acknowledged writes.
- **What they did:** the model of section 7.1: an in-sync copy set kept by the master, primary
  terms and sequence numbers on every operation (shipped in 6.0, 2017) so replicas reject a
  stale primary and copies realign by replay, and a quorum-based cluster coordination layer in
  7.0 (2019) that removed the error-prone `minimum_master_nodes` setting.
- **Trade-off / what it cost:** writes wait for every in-sync copy (or its removal), and a
  cluster that loses a majority of master-eligible nodes stops rather than risk data loss.
- **Lesson for your interviews:** "A search index is a replicated database too: name the ack
  rule and how a stale primary is fenced, or keep the truth elsewhere and make it rebuildable."
- **Source:** K. Kingsbury, *Jepsen: Elasticsearch* (aphyr.com, 2014); Elastic,
  *Reading and writing documents* (data replication model), *Sequence IDs: Coming Soon to an
  Elasticsearch Cluster Near You* (2017) and *A new era for cluster coordination in
  Elasticsearch* (2019).

### 16.8 Meta FAISS: billion-scale vector search on GPUs

- **Context:** Facebook AI Research needed similarity search over image and video
  descriptors at the scale of a billion vectors.
- **Problem:** exact k-NN scans every vector per query (section 8.2), and earlier GPU
  implementations were bottlenecked on selecting the $k$ smallest distances.
- **What they did:** FAISS (open-sourced 2017): brute-force, IVF and IVF-PQ indexes
  (section 8.4) and a GPU k-selection at up to 55% of peak; the paper reports 8.5x the prior GPU
  state of the art and a k-NN graph over 1 billion vectors in under 12 hours on 4 GPUs.
- **Trade-off / what it cost:** quantization loses precision (re-rank a shortlist with full
  vectors), and IVF needs k-means training on a representative sample.
- **Lesson for your interviews:** "At a billion vectors the constraint is memory: compress with
  PQ, probe a few cells, re-rank exactly, and measure recall against brute force."
- **Source:** Johnson, Douze, Jégou, *Billion-scale similarity search with GPUs*, arXiv
  1702.08734, 2017 (IEEE Transactions on Big Data, 2019); Jégou, Douze, Schmid, *Product
  quantization for nearest neighbor search*, IEEE TPAMI, 2011.

## 17. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing the engine | "Use Elasticsearch" | sizes shards and replicas from data size, QPS and recovery time | asks whether search is core: a managed service or the DB's full-text index may beat owning a cluster |
| Relevance | tunes BM25 boosts | multi-stage ranking with offline metrics (NDCG: relevant results earn more the higher they are ranked) and A/B tests | owns the loop: query logs, labels, launch criteria, relevance regressions treated as incidents |
| Freshness and consistency | "index on write" | CDC + versioned upserts, freshness SLO measured with canaries | decides which paths need read-your-writes and pays only there |
| Geo | geohash 3x3 | precision from radius and density, exact covers, hot-cell handling | picks the cell system (S2/H3) as a company-wide shared id for sharding, caching and analytics |
| Vector retrieval | "add a vector database" | measures recall@k against brute force, tunes `ef` and $M$, plans filtered queries | decides whether vectors live in the existing engine (Lucene, pgvector) or a new system, prices the RAM, and plans re-embedding migrations |
| Operability | dashboards for latency | per-shard p99, merge and refresh metrics, slow-query logs | zero-downtime reindex and analyzer migrations, capacity model for 10x |

- **The question behind the question:** "Design Yelp" is about the read/write ratio (places
  rarely change: precompute and replicate) and about ranking and freshness, not quadtree math.
- **Fan-out is a compounding tax:** before adding shards, consider replicas, routing (a fan-out
  of 1) or tiering (search the best documents first).
- **Reindexing is the migration you run every quarter:** design aliases, dual indexing and
  verification from day one.
- **Cost at scale.** 1 TB of source documents typically becomes on the order of 1–2 TB of
  index per copy (postings, stored fields, doc values); with 1 primary + 2 replicas on SSD
  instances at an assumed \$0.10 per GB-month, 6 TB is ~\$600/month in storage before
  compute; most of the bill is RAM to keep postings in page cache. The levers: fewer
  replicas off-peak, fewer stored fields, and hot-warm tiers for old data.
- **Vector search is a RAM bill.** 100M 768-dimension float32 vectors are 307 GB, plus ~13 GB
  of HNSW links ($2M = 32$ ids x 4 B per node on layer 0 at $M = 16$), per copy; with one
  primary and 2 replicas that is ~960 GB of RAM, ~\$5,800/month at an assumed ~\$6 per GB-month
  for self-run memory-optimized VMs. int8 scalar quantization cuts it ~4x, PQ to 64 B per vector
  (~7 GB per copy) ~45x, with re-ranking from full vectors on SSD. Re-embedding with a new model
  is a full reindex of every vector: budget it like an analyzer change.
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
- **"Vector search returns 3 results for LIMIT 10":** a filter applied after the ANN scan
  (section 8.5). Raise `ef`, filter during traversal, or pre-filter and scan exactly.
- **"Recall dropped after we added data":** the graph was built with a small `ef_construction`
  or $M$, many tombstones from deletes, or a new embedding model mixed with old vectors.
  Re-measure recall@k against brute force on sampled queries; keep that job running.
- **Facet counts differ from a filtered count of the same value:** the terms aggregation is
  approximate across shards (section 7.2); show `doc_count_error_upper_bound` or raise
  `shard_size`.
- **Interview mistakes:** `LIKE '%term%'` or a lat/lng B-tree as the plan; forgetting
  neighbours; "store all driver locations in Postgres and query it every second"; ignoring
  update rates (250k writes/s is the real constraint for drivers); quoting Elasticsearch as if
  it were strongly consistent; deep pagination with offsets.

## 19. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] What is an inverted index and why is it faster than scanning?
   <details><summary>Answer</summary>

   A term → sorted doc ids (+ positions) map built at write time. A query reads only its
   terms' postings: cost scales with the result (100k postings, ~200 KB), not the corpus
   (a 100 GB scan).

   **Follow-up:** The query is "to be or not to be" and you kept stop words. Does the cost still
   scale with the answer? — No: those postings are close to N long, so intersecting them is a
   scan. Index common word pairs as terms (shingles), skip with block-max WAND, and cache
   frequent queries.

   </details>
2. [Senior] Why must the same analyzer run at index and query time? What happens when you change it?
   <details><summary>Answer</summary>

   Matching is exact on analyzed terms: `Servers` indexed as `serv` only matches a query
   analyzed to `serv`. Changing the analyzer changes the terms, so all documents must be
   reindexed (new index + alias swap).

   **Follow-up:** Change the analyzer on a 2 TB live index with zero downtime. Plan? — Build v2
   from the live CDC stream plus a backfill (external versions, so the backfill cannot overwrite
   newer updates), diff v1 and v2 on sampled queries, flip the alias, keep v1 for rollback.
   Budget 2x indexing and storage meanwhile.

   </details>
3. [Senior] How does delta + varint compression work, and where does it stop helping?
   <details><summary>Answer</summary>

   Store gaps between sorted doc ids, each in 7-bit groups with a continuation bit. Small
   gaps take one byte (3.37x smaller here), but never less than 8 bits; block bit-packing
   (128 gaps at the block's max bit width) reaches 1.75 bits for the most frequent term.

   **Follow-up:** Block packing is smaller, so why do engines still write varints? — Most terms
   are rare (Zipf), so most lists are shorter than one 128-entry block and every list ends in a
   partial block; those tails are written as variable-length integers.

   </details>
4. [Senior] Intersect a 148-entry list with a 9,918-entry list. Which algorithm and why?
   <details><summary>Answer</summary>

   Galloping (exponential + binary search from the short list): $O(m \log(n/m))$, 1,714 steps
   here vs 9,977 for a linear merge and 5,763 with skip pointers. Always intersect rarest
   first.

   **Follow-up:** Now it is `A AND (B OR C)` with B and C both common. In what order? — Lead
   with A's 148 ids and `advance()` B's and C's cursors to each (match if either has it): about
   |A| log steps, never materializing B OR C. Lucene's conjunctions work this way.

   </details>
5. [Senior] How do you answer a phrase query?
   <details><summary>Answer</summary>

   AND the terms' postings, then for each candidate check positions: some $p$ for term 0
   with $p+i$ for term $i$. Costs position reads; common phrases are sped up with shingles.

   **Follow-up:** Support `"new york"~1` (one extra word allowed between them). — Same
   candidates, looser position test: $0 < p_{york} - p_{new} \le 2$. Lucene's sloppy phrase
   query does this and scores closer matches higher.

   </details>
6. [Senior] Write BM25 and explain $k_1$ and $b$.
   <details><summary>Answer</summary>

   $\sum_t \text{idf}(t) \cdot tf (k_1+1) / (tf + k_1 (1 - b + b \cdot dl/avgdl))$. $k_1$ (1.2)
   sets tf saturation (contribution caps at $(k_1+1)$ times idf); $b$ (0.75) sets length normalization
   (0 = none, 1 = full). idf $= \ln(1 + (N-df+0.5)/(df+0.5))$.

   **Follow-up:** Documents have a title and a body. How do you combine BM25 across fields? —
   Per-field BM25 (small $b$ for titles) with field weights, or BM25F, which merges weighted
   term frequencies before saturation (Elasticsearch's `combined_fields`). Tune weights on
   judged queries.

   </details>
7. [Staff] Why use a size-k heap for top-k, and what does WAND add?
   <details><summary>Answer</summary>

   Heap: $O(M \log k)$ time and $O(k)$ memory instead of sorting all $M$ matches. WAND uses
   per-term score upper bounds to skip documents that cannot beat the current $k$-th score:
   13.4% of matches fully scored in our 2-term test. It requires not counting total hits
   exactly.

   **Follow-up:** Product wants "About 1,234,567 results" exactly. What does it cost? — Visiting
   every match on every query, which disables WAND skipping. Show "10,000+" (Elasticsearch's
   `track_total_hits` default) or an estimate.

   </details>
8. [Senior] How does Lucene make new documents searchable in ~1 s without updating segments?
   <details><summary>Answer</summary>

   Buffer in memory; refresh writes a new small immutable segment and opens it (no fsync);
   the translog provides durability; background merges combine segments. Deletes are
   bitmaps; update = delete + add.

   **Follow-up:** A node crashes 0.5 s after acknowledging a refreshed but unflushed write.
   Lost? — Not by default: the translog is fsynced before the ack (`index.translog.durability:
   request`) and replayed on restart, and replicas hold it. With `async` durability (fsync every
   5 s) the last seconds can be lost.

   </details>
9. [Staff] Why can relevance scores change after a merge with no data change?
   <details><summary>Answer</summary>

   Deleted documents still count in $df$ and $N$ until a merge physically removes them; the
   merge changes the statistics and hence BM25 scores (60/60 queries differed in the check
   before force_merge).

   **Follow-up:** Users see the same result on page 1 and page 2. Related? — Yes: the pages hit
   different replicas or straddled a refresh or merge, so the order shifted. Pin the session
   with `preference`, or page with a point-in-time plus `search_after`.

   </details>
10. [Staff] Document-partitioned vs term-partitioned: which and why?
    <details><summary>Answer</summary>

    Document-partitioned almost always: shards answer independently, only $k$ hits per
    shard travel, and writes are local. Term-partitioning needs posting lists shipped for
    AND, has hot-term shards, and spreads each document's update over many shards.

    **Follow-up:** You term-partition anyway over 100 machines. A 2-term AND query pairs a rare
    term with one in 10M documents. What crosses the network, and when does this design still
    win? — The intersection needs both lists on one machine: ship the *rare* list to the common
    term's machine (a few KB), never the common one (10M doc ids are ~5-10 MB even block-packed,
    section 3; at 1,000 QPS that is 5-10 GB/s). Two common terms force a multi-MB transfer per
    query, and the common terms' machines are hot for every query that uses them. It wins only
    for huge corpora with short queries of rare terms, where touching 2 machines instead of 100
    is the throughput limit; document partitioning wins almost everywhere else.

    </details>
11. [Senior] Prove that each shard only needs to return its local top $k$.
    <details><summary>Answer</summary>

    A document in the global top $k$ has at most $k-1$ better documents overall, hence at most
    $k-1$ on its own shard, so it is in its shard's top $k$ (with a consistent tie-break).

    **Follow-up:** Does the proof hold with local IDF on each shard? — No: it assumes one
    scoring function. With local statistics the merge sorts incomparable numbers (31/200 top-10
    lists matched under topic routing).

    </details>
12. [Staff] What is the difference between query_then_fetch and dfs_query_then_fetch?
    <details><summary>Answer</summary>

    The DFS variant first collects term statistics from all shards so scores use global
    idf; the default uses local statistics. Global stats reproduce the single-index ranking
    exactly (200/200 here); local stats on topic-routed shards matched in only 31/200.

    **Follow-up:** DFS adds a round trip per query. When is it worth it, and what is cheaper? —
    Small or custom-routed indexes. Cheaper: push periodically computed global statistics to the
    shards, or rely on random routing with large shards, where local stats converge.

    </details>
13. [Staff] 1% of shard calls take 100 ms. What fraction of 100-shard queries is slow? Fix?
    <details><summary>Answer</summary>

    $1 - 0.99^{100} = 0.63$, so 63%. Fixes: hedged requests (p99 156 → 35 ms at 16 shards for 1.3%
    extra load), routing to fewer shards, partial results at a deadline, removing hiccups.

    **Follow-up:** In an incident every shard is slow and hedging doubles the load. Prevent a
    hedging storm? — Cap hedges with a token bucket (a few % of requests), hedge only past ~p95,
    cancel the loser, and stop hedging when backend latency or errors rise; at huge fan-out, cut
    fan-out.

    </details>
14. [Senior] Why is deep pagination expensive and what do you use instead?
    <details><summary>Answer</summary>

    Page at offset $o$ makes every shard return $o+k$ hits; 20 shards at offset 10,000 sort
    200,200 hits for 10. Use `search_after` cursors (sort key of the last hit), cap the
    window.

    **Follow-up:** A customer needs a consistent export of all 50M matching documents. —
    Point-in-time plus `search_after` on a unique sort key, streamed in batches, or export from
    the source of truth; rate-limit exports as their own tier.

    </details>
15. [Staff] How do you keep a search index in sync with the database?
    <details><summary>Answer</summary>

    CDC from the WAL/binlog into a log partitioned by document id; indexers upsert in bulk
    with the source version (external versioning) so replays and reordering are harmless;
    backfills through the same path; measure freshness with canary documents.

    **Follow-up:** A connector bug silently dropped 3 hours of CDC events. Detect and repair? —
    Canaries plus periodic reconciliation (counts and hashes per id range, database vs index);
    replay the log if retained, else re-index the differing ranges with external versions so the
    repair cannot overwrite newer documents.

    </details>
16. [Staff] How does a write reach a search shard's replicas, and what happens when the primary dies?
    <details><summary>Answer</summary>

    The coordinating node routes by document id to the primary, which indexes, assigns a
    sequence number, forwards to every **in-sync** replica in parallel and acknowledges only
    when all have applied it (a failed replica is first removed from the set by the master).
    On primary failure the master promotes an in-sync replica and bumps the primary term;
    replicas reject stale-term operations, fencing the old primary (section 7.1).

    **Follow-up:** Why not a majority quorum per write, as in Raft? — Every acknowledged write
    is on every in-sync copy, so any of them can become primary: N copies survive N - 1
    failures. The price is latency set by the slowest copy and a consensus-backed master to
    remove laggards (PacificA's split of configuration from data).

    </details>
17. [Staff] A terms aggregation over 8 shards shows a top 10 that is wrong. How, and how would you
    know?
    <details><summary>Answer</summary>

    Each shard returns only its top `shard_size` terms, so a term just below the cut on some
    shards is undercounted and one huge on a single shard can displace it: with
    `shard_size = 10` the top 10 was wrong on 30/30 topic-routed catalogs, with the default 25
    on 7/30. `doc_count_error_upper_bound` (each silent shard's smallest returned count,
    summed) says how wrong it might be (section 7.2).

    **Follow-up:** Product wants exact top-10 brand counts on 200 shards at 2,000 QPS. — Two
    phases: candidates with a generous `shard_size`, then exact counts of ~50 candidates from
    every shard (one more round trip). Bigger `shard_size` alone grows network and coordinator
    memory; for fixed filters precompute in OLAP.

    </details>
18. [Senior] Explain how HNSW finds nearest neighbours, and what `ef` and $M$ control.
    <details><summary>Answer</summary>

    Each node's top layer is $\lfloor -\ln U / \ln M \rfloor$, so each layer has ~1/M of the one
    below. A query descends greedily from the top, then beam-searches layer 0 keeping the `ef`
    best and returns $k$. `ef` is the per-query recall/latency knob (recall@10 0.740 → 0.998
    from ef 10 to 160, at 164 → 1,008 distances); $M$, the degree, sets the recall ceiling,
    memory and build cost.

    **Follow-up:** The corpus doubles every quarter. Latency and capacity? — Search cost grows
    roughly as log n, but RAM and build cost grow linearly and recall at a fixed `ef` drifts
    down: re-tune `ef` against a measured recall SLO, plan on RAM, and shard with scatter-gather
    when one node cannot hold the graph.

    </details>
19. [Staff] Your RAG search must return 10 chunks "this user may read", and it returns 3. Why, and
    what do you do?
    <details><summary>Answer</summary>

    The ACL filter runs *after* the ANN search: of `ef = 40` candidates only those the user may
    read survive (3.8 of 10 at 10% selectivity in section 8.5). Filter during the traversal
    (recall 1.0 here, at 5x the cost), or, for very selective filters, pre-filter the allowed
    ids and scan them exactly; let a planner choose per query from the filter's cardinality.

    **Follow-up:** The filter is a tenant id; 50,000 tenants range from 10 to 10^8 vectors. —
    Partition by tenant instead: flat indexes for small tenants packed together, an HNSW per
    large one, so selectivity is never tiny and isolation is structural
    ([`../interviews/33-vector-search-rag.md`](../interviews/33-vector-search-rag.md)).

    </details>
20. [Senior] Design the data structure for typeahead. Cost per keystroke?
    <details><summary>Answer</summary>

    A trie whose nodes cache their subtree's top-k (or a prefix → top-k table): a keystroke
    walks len(prefix) nodes; uncached, one letter walked ~3,700 nodes here.

    **Follow-up:** Memory for top-10 lists at every node of a 50M-node trie? — 50M x 10 x ~12 B
    (term id + count) is ~6 GB before strings. Cache only short or trafficked prefixes, store
    ids, or use an FST like Lucene's completion suggester.

    </details>
21. [Staff] A query's count drops. How do you update cached top-k correctly?
    <details><summary>Answer</summary>

    Recompute each ancestor's list from its children's cached lists plus its own term,
    bottom-up. Only patching the existing list goes stale (47 wrong answers in the check),
    because the rightful replacement was never cached.

    **Follow-up:** Counts change 100,000 times a second; per-update recomputation is too slow. —
    Aggregate counts per minute in a stream, rebuild per-prefix top-k offline every few minutes
    and swap immutable snapshots; patch only the hottest prefixes in between.

    </details>
22. [Staff] How do you make typeahead reflect trending queries within minutes?
    <details><summary>Answer</summary>

    Stream the query log, count per query over sliding windows with time decay, rebuild the
    per-prefix top-k (or patch hot prefixes) every few minutes, publish snapshots to the
    serving tier; merge a trending list at request time.

    **Follow-up:** A coordinated campaign pushes an offensive query into trending in 5 minutes.
    Defences? — Count distinct users (HLL) not searches, rate-limit accounts and IPs, require
    regional breadth, gate new entries through a denylist and classifier, and keep a kill switch
    that purges a suggestion from every snapshot.

    </details>
23. [Senior] Why does a B-tree on (lat, lng) fail for radius queries?
    <details><summary>Answer</summary>

    It orders by lat first: the lat range selects a band around the planet and lng only
    filters it (~30,000 rows read for a few dozen results in our estimate). You need a
    locality-preserving 1-D key (geohash/S2) or a multi-dimensional index (R-tree, BKD).

    **Follow-up:** PostGIS with GiST is already in your stack. When would you still not use it?
    — When writes dominate: 250,000 driver positions/s means MVCC churn and vacuum on one
    primary. Places are fine in PostGIS; moving drivers belong in an in-memory grid.

    </details>
24. [Senior] How is a geohash built, and what are lengths 5 and 6 in size?
    <details><summary>Answer</summary>

    Alternate lng/lat halvings, one bit each, interleaved (lng first), 5 bits per base-32
    char. Length 5 ≈ 4.9 x 4.9 km, length 6 ≈ 1.2 x 0.61 km at the equator (width shrinks
    with cos(lat)).

    **Follow-up:** Why do cells become slivers near the poles, and what then? — Width shrinks
    with cos(latitude): a length-6 cell is 1.22 km wide at the equator, 0.42 km at 70° and 0.11
    km at 85°, still 0.61 km tall. S2's cube projection and H3 stay near-uniform.

    </details>
25. [Senior] Why query the 8 neighbours, and how do you pick the precision?
    <details><summary>Answer</summary>

    Close points can share no prefix (1.4 m apart across Greenwich: prefix 0). Pick the
    finest precision whose cell height and width exceed the radius; then the 3x3 block
    contains the circle. A single cell had recall 0.61 in the check.

    **Follow-up:** The radius is 20 km in the countryside and 200 m downtown. One precision? —
    No: pick it per query from the radius, or use an adaptive cover (S2 `RegionCoverer` with
    `max_cells`, or a quadtree); for k-nearest, expand rings until k is provably found.

    </details>
26. [Staff] Geohash vs quadtree vs S2 vs H3: when each?
    <details><summary>Answer</summary>

    Geohash: simple string keys in any sorted store. Quadtree: very uneven, read-mostly
    point data in memory. S2: low distortion, region coverings, Hilbert locality. H3:
    analytics and smoothing with equidistant hexagon neighbours.

    **Follow-up:** Answer "which delivery zone contains this point" at 50k QPS. — Cover each
    polygon with S2/H3 cells: interior cells map to the zone, boundary cells keep candidates for
    an exact point-in-polygon test. One hash probe per lookup; an R-tree suffices at lower QPS.

    </details>
27. [Staff] Find the 10 nearest drivers among 1M moving drivers. Design the index.
    <details><summary>Answer</summary>

    In-memory grid (or H3/S2 cells) sharded by region: cell → driver set, driver → position,
    TTL for stale drivers. Ring search until the 10th distance is below the next ring's
    bound; re-rank by road ETA. 250k updates/s at 4 s; ~10% change cell at 500 m.

    **Follow-up:** A stadium empties: 30,000 riders and 3,000 drivers in one 500 m cell. What
    breaks? — One shard takes every query and update, and greedy matching offers the same
    drivers to many riders. Split or replicate hot cells, match in batches per tick, queue
    riders with an ETA, let pricing shift demand, and pre-plan known events.

    </details>
28. [Staff] Derive the cell-change rate for a driver moving $s$ per update in cells of size $c$.
    <details><summary>Answer</summary>

    With heading $\theta$ the step crosses a vertical edge with probability
    $s\lvert\cos\theta\rvert/c$ and a horizontal one with $s\lvert\sin\theta\rvert/c$; subtract
    $s^2\lvert\cos\theta\sin\theta\rvert/c^2$ for steps that cross both. Averaged over all headings
    the three trigonometric factors are $2/\pi$, $2/\pi$ and $1/\pi$, so
    $P = 4s/(\pi c) - s^2/(\pi c^2)$: 0.100 for 40 m in 500 m cells (simulated 0.101).

    **Follow-up:** What does the formula say about the cell size for 1M drivers? — Churn falls
    as 1/c (25,000 set moves/s at 500 m) while drivers examined grow as c squared: pick c near
    the query radius so a query probes ~9 cells. The 250,000 position overwrites per second are
    the real load.

    </details>
29. [Principal] Pricing uses H3, dispatch uses geohash and analytics uses zip codes. What do
    you do?
    <details><summary>Answer</summary>

    Pick one cell system as the shared id (usually H3 or S2), publish conversion functions and a
    mapping table, migrate the consumer with the most joins first, dual-write cell ids during
    the transition, and set a deprecation date. The value is cross-team joins and one cache key.

    **Follow-up:** Analytics will not migrate for 18 months. How do you make progress? — Ship
    the bridge: a shared library and a zip-to-H3 mapping with area weights so joins work now;
    make new datasets H3-native; prove value on one joint use case; tie deprecation to a planned
    rewrite.

    </details>
30. [Principal] Your search cluster's p99 is creeping up month over month. How do you lead it?
    <details><summary>Answer</summary>

    Decompose: per-shard latency vs fan-out vs merge/refresh load vs query mix (new expensive
    queries, deep pages). Capacity model (docs per shard, QPS per replica), SLO with error
    budget, then structural fixes: routing, hedging, tiering, shard resizing via reindex,
    and query guardrails.

    **Follow-up:** The cause is one tenant running 50,000-bucket aggregations. Now what? —
    Per-tenant cost limits (`search.max_buckets`, timeouts, admission control), then isolation
    on its own index or nodes, and analytics moved to an OLAP path; write the tiers down so the
    next tenant hits a limit, not your p99.

    </details>
31. [Principal] Should your company run its own search cluster?
    <details><summary>Answer</summary>

    Depends on whether search quality is a differentiator, data size, freshness and team
    capacity. Start with the database's full-text index or a managed service; own the
    cluster when relevance tuning, scale or cost demand it, and staff it as a product.

    **Follow-up:** Two years in, 50 TB on a managed service and the bill hurts. Exit plan? —
    Possible only if the source of truth and CDC pipeline are engine-independent and queries sit
    behind your API: build a shadow cluster from the same log, compare on mirrored traffic,
    shift gradually, and price the 2-3 engineers it needs.

    </details>

## 20. Exercises

1. **Break it (WAND).** In `top_k_wand`, change `sum >= theta - 1e-9` to `sum > theta + 1.0`.
   Predict which check fails and why, then run `./run search_geo/search_check`.
   <details><summary>Observed</summary>

   Only "WAND top-10 == exhaustive top-10" fails. WAND now fully scores 8,604 of 25,932
   matching documents (33%, down from 57%): it skips documents whose upper bounds still exceed
   the $k$-th score by less than 1.0, and some of them belonged in the top 10.

   </details>
2. **Break it (trie).** In `TopKTrie::set_count`, call `_recompute` only for `path.back()` (the term's
   own node) instead of the whole path. Predict which checks fail.
   <details><summary>Observed</summary>

   "cached top-5 trie == brute force" and "uncached subtree walk == cached answer" both fail:
   the ancestors' caches go stale exactly like `StaleTrie`'s (the negative control itself still
   passes, since it never used `set_count`'s repair).

   </details>
3. **Break it (geo).** In `cover_circle`, set `margin = 0` and use `reach.dlat` instead of
   `reach.dlng` for the columns. Predict which queries now miss points, then run the check.
   <details><summary>Observed</summary>

   Only "radius search via exact cover one level finer == brute force" fails: `nearby_3x3`
   never calls `cover_circle`. 29 of 140 queries miss 623 points, all far from the equator:
   Tromsø (69.6° N), Paris (48.9° N), Greenwich (51.5° N). A degree of longitude is
   $\cos\varphi$ of a degree of latitude (0.35 at Tromsø, 0.66 in Paris), so `dlat` in place of `dlng`
   covers only that fraction of the width. `margin = 0` alone fails nothing here: it guards
   rounding at cell edges, which random queries rarely hit.

   </details>
4. **Extend: PForDelta.** Add exceptions to `block_packed_bytes` (store the top 10% of gaps of a
   block separately) and measure bits per posting for rank 1,000 terms; add a round-trip check.
   Success: decode(encode(postings)) is exact for every term of the 20,000-document corpus, and
   the sizes beat plain frame-of-reference. Reference (per block: one byte for the width of the
   90th-percentile gap and one for the number of exceptions; a wider gap keeps its slot and adds a
   1-byte position + its varint): rank 1 1.75 → 1.28, rank 1,000
   9.84 → 9.57 bits per doc id; all doc ids 0.92 → 0.90 MB (random documents give few
   outlier gaps; real, clustered postings gain more).
5. **Extend: block-max WAND.** Store an upper bound per block of 64 postings and skip whole
   blocks; report the fraction of documents scored vs plain WAND on the same 50 queries.
   Success: top-10 identical to the exhaustive top-10 on all 50 queries (reuse the WAND check),
   and strictly fewer documents fully scored than plain WAND's reference of 45,782 of 341,553
   matching (13.4%, `./run search_geo/inverted_index` step 4); report blocks skipped.
6. **Extend: fuzzy typeahead.** Return completions within edit distance 1 of the prefix by
   walking the trie with a Levenshtein row; check against brute force over all terms.
   Success: identical to brute force (every term whose prefix of the same length is within
   distance 1) for all prefixes of length 1-4 of 200 sampled queries; for prefixes of length
   ≥ 3 the walk must visit far fewer than the 14,636 trie nodes of the 4,994-term trie in
   `./run search_geo/trie` (report the mean).
7. **Extend: geohash kNN.** Implement k-nearest with expanding geohash rings and compare
   candidates read against `QuadTree::knn` on `clustered_points`; check equality with brute force.
   Success: equal to brute force for k = 1, 5, 20 on 200 random queries over the 20,000
   clustered points (ties by id); stop a ring only when its inner edge is farther than the k-th
   best. Reference: `QuadTree::knn` needs 14 heap pops for the 5 nearest to point 0; report your
   candidates read in a downtown and in an empty suburb (expect many more in the suburb).
8. **Extend: H3-like hex grid.** Implement axial hexagon coordinates on the plane, `cell_of`,
   and k-ring; repeat the cell-change churn experiment of `driver_index.cpp` and derive the
   formula for hexagons. Success: for short steps the crossing probability is
   $s \cdot P / (\pi A)$ (perimeter $P$, area $A$; for the square it gives the $4s/(\pi c)$ of
   `p_cross_formula`). Why: two cells share each edge, so there are $P/(2A)$ metres of edge per square
   metre, and a step of length $s$ in a random direction crosses $2s/\pi$ edges per unit of that. Your
   simulation must match it within 5% for cells with the area of a 250 m square or more (at 100 m a
   40 m step is no longer short: steps across a corner count twice and the formula is 7% too high).
   Reference: a hexagon of the same area as a 500 m square has $P = 3.72\sqrt{A}$ instead of
   $4\sqrt{A}$, and churn falls from 0.100 to 0.094 cell changes per update (6% fewer).
9. **Extend: hot-spot sharding.** Shard `GridIndex` by coarse cell across 8 "machines", put 30%
   of drivers in one stadium cell, and implement splitting a hot shard; measure the max/mean
   load before and after. Reference: before splitting, the stadium's machine holds at least
   $0.30 + 0.70/8 \approx 0.39$ of the drivers, max/mean ≈ 3.1; success is max/mean ≤ 1.25
   after splitting, with radius queries still equal to brute force (reuse the check).
10. **Break it (HNSW).** In the constructor of `HNSW`, set `mL(1.0)` instead of
    `mL(1.0 / std::log(options.M))`. Predict which check in `./run search_geo/vector_check` fails, and
    what happens to the number of layers, the build cost and the recall.
    <details><summary>Observed</summary>

    Only the layer-assignment check fails: 566 nodes on layer ≥ 1 instead of ~188 (30 sigma) and
    208 on layer ≥ 2 instead of ~23 (38 sigma); 8 layers instead of 4. Recall barely moves (0.997
    vs 0.998 at ef = 80), but each insert costs 676 distance computations instead of 536 (+26%): a
    wrong $m_L$ costs build time and RAM, not correctness, so only a structural check catches it.

    </details>
11. **Extend: IVF-PQ.** Add product quantization to `IVF` (split the 32 dimensions into 8
    sub-vectors, 256 centroids each, distances from lookup tables, re-rank the best 50 with
    exact distances). Add checks that recall@10 after re-ranking stays within 0.02 of plain IVF
    at the same `nprobe`, and report bytes per vector (8 instead of 128).
12. **Design:** a product search for a 50M-item marketplace with 2 s freshness, typo tolerance
    and personalized ranking. Write a one-page design doc using the templates in
    [`../principal/`](../principal/) (sections 1, 7, 8, 9 of this module).
    Success criteria:
    - Shard count, replica count and RAM derived from the index size with the arithmetic shown,
      and the fan-out p99 consequence stated (section 7). Reference (assumptions: ~1 KB of
      index per item, 5,000 peak QPS, ~500 QPS per shard copy): ~50 GB of index → 2-4 primary
      shards of 12-25 GB (Elastic's "tens of GB per shard"), ~10 copies of each for QPS + one
      AZ lost, and a 4-way fan-out whose p99 is roughly each shard's p99.75, because
      $0.99^{1/4} = 0.9975$ (section 7). Your
      answer may differ if your assumptions do; state them.
    - The freshness budget adds up to ≤ 2 s (CDC lag + queue + bulk batch + refresh interval).
    - Names the trade-offs: refresh interval vs segment count, typo tolerance vs precision,
      exact vs approximate facet counts (section 7.2).
    - A reindex plan (alias swap) with a rollback path and its cost in \$/month during the
      migration.
    - Scores ≥ 3 on each signal of
      [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).
13. **Design:** "friends nearby" for a 500M-user social app with privacy guarantees (opt-in,
    no exact distances). Cover the index, update rates, sharding and the anti-trilateration
    rules from case study 16.6.
    Success criteria:
    - Update rate derived from opted-in users and the update interval, and the cell-change rate
      from section 15's formula for your cell size. Reference (assumptions: 10% opt in, 10% of
      those active at peak, one update per 30 s): 5M active users → ~170k updates/s; walking 1.4
      m/s × 30 s = 42 m steps in 1 km cells → $4s/(\pi c) \approx 0.053$ (5.3%) → ~9k cell moves/s.
    - Memory per shard and shard count with arithmetic; hot-spot handling (a stadium) named.
      Reference: 5M × ~64 B ≈ 320 MB, so one machine per region holds it all; shard by cell
      for query and update throughput, not for memory.
    - Concrete anti-trilateration rules: distance buckets, snapping to cells, rate limits on
      repeated queries, and a minimum count per cell before anything is shown.
    - Blast radius of a location-data leak and the retention policy (raw positions TTL).
    - States which trade-off you accept (freshness vs battery vs precision) and why.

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
  graphs* (arXiv 1603.09320), IEEE TPAMI 2018.
- Jégou, Douze & Schmid, *Product Quantization for Nearest Neighbor Search*, IEEE TPAMI, 2011;
  Johnson, Douze & Jégou, *Billion-scale similarity search with GPUs* (arXiv 1702.08734), 2017.
- Patel et al., *ACORN: Performant and Predicate-Agnostic Search Over Vector Embeddings and
  Structured Data*, SIGMOD 2024 (arXiv 2403.04871).
- Lin, Yang, Zhang & Zhou, *PacificA: Replication in Log-Based Distributed Storage Systems*,
  Microsoft Research technical report, 2008; Elastic, *Reading and writing documents* (the data
  replication model).
- Gormley & Tong, *Elasticsearch: The Definitive Guide*, O'Reilly, 2015.
- Guttman, *R-Trees: A Dynamic Index Structure for Spatial Searching*, SIGMOD 1984; Samet,
  *Foundations of Multidimensional and Metric Data Structures*, 2006.
- G. Niemeyer, geohash (2008); Google S2 documentation (s2geometry.io); Uber H3 documentation
  (h3geo.org) and *H3: Uber's Hexagonal Hierarchical Spatial Index*, Uber Engineering, 2018.
