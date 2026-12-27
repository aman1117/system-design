# Probabilistic data structures: answer big questions with tiny memory

"Have we crawled this URL before?" "How many distinct users visited today?" "Which 100
hashtags are trending this minute?" "Which of these billion pages are near-copies of each
other?" Exact answers need memory proportional to the data: gigabytes to terabytes. Sketches
answer the same questions in kilobytes to megabytes, with an error you choose in advance and
can prove. In this folder you build every one of them from scratch: Bloom, counting and
scalable Bloom filters, a cuckoo filter, Count-Min and Count sketches, Misra-Gries and
Space-Saving, HyperLogLog with Ertl's estimator, reservoir and weighted sampling, MinHash
with LSH banding, and SimHash. No Redis, no DataSketches, no library: you see every line, and
a check proves each error bound on real runs.

> **Prerequisite:** [`../estimation/`](../estimation/) (the back-of-the-envelope habits
> every sizing in this module uses), [`../storage_engines/`](../storage_engines/) (where
> Bloom filters sit in an LSM read path), [`../caching/`](../caching/) (TinyLFU admission
> uses the Count-Min sketch of section 6).
> **Used by:** [`../interviews/09-web-crawler.md`](../interviews/09-web-crawler.md) (URL
> dedupe, near-duplicate pages), [`../interviews/18-ad-click-aggregator.md`](../interviews/18-ad-click-aggregator.md)
> (unique users, top ads), [`../interviews/08-typeahead.md`](../interviews/08-typeahead.md)
> (trending queries), [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md)
> (cardinality, quantiles), [`../interviews/22-search-engine.md`](../interviews/22-search-engine.md)
> (near-duplicate detection), [`../interviews/25-distributed-cache.md`](../interviews/25-distributed-cache.md)
> (admission and hot keys), [`../interviews/03-key-value-store.md`](../interviews/03-key-value-store.md)
> (Bloom filter per SSTable).

<!-- maths -->
> **Maths for this module:** [Hashing as fair throwing](https://github.com/aman1117/math/blob/main/sketches/README.md#hashing-as-fair-throwing) (what a good hash does) · [Bloom filters](https://github.com/aman1117/math/blob/main/sketches/README.md#bloom-filters) (is it in the set?) · [Counting frequencies: Count-Min and heavy hitters](https://github.com/aman1117/math/blob/main/sketches/README.md#counting-frequencies-count-min-and-heavy-hitters) (how often?) · [Counting distinct things: HyperLogLog](https://github.com/aman1117/math/blob/main/sketches/README.md#counting-distinct-things-hyperloglog) (how many different?) · [Quantile sketches](https://github.com/aman1117/math/blob/main/sketches/README.md#quantile-sketches) (which percentile?) · [Similar sets and vectors: MinHash and LSH](https://github.com/aman1117/math/blob/main/sketches/README.md#similar-sets-and-vectors-minhash-and-lsh) (how similar?) · [The standard error](https://github.com/aman1117/math/blob/main/averages_tails/README.md#the-standard-error) (how large the error is) · [Guarantees without knowing the shape](https://github.com/aman1117/math/blob/main/averages_tails/README.md#guarantees-without-knowing-the-shape) (promises that always hold). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#probabilistic).
<!-- /maths -->

## Files

Each header holds all the logic and is meant to be read; the program of the same name measures it.

| File | What it teaches |
|------|-----------------|
| `hashing.hpp`, `hashing.cpp` | `splitmix64`, `hash64` (BLAKE2b for text; the same on every run and machine, unlike `std::hash`), `hash_pair` + `kirsch_mitzenmacher` (k positions from two hashes), birthday bound, chi-square tests. |
| `bloom.hpp`, `bloom.cpp` | `BloomFilter` (sizing, `expected_fpr`, `estimated_count`, `union_with`), `CountingBloomFilter`, `ScalableBloomFilter`, and `BrokenBloomFilter`, the negative control. |
| `cuckoo.hpp`, `cuckoo.cpp` | `CuckooFilter`: 4-slot buckets, partial-key cuckoo hashing, eviction with a victim slot, deletes. |
| `streams.hpp`, `streams.cpp` | Zipf and adversarial streams plus exact counts: the ground truth for frequency sketches. |
| `cms.hpp`, `cms.cpp` | `CountMinSketch` (eps/delta sizing, conservative update, `merge`), `CountSketch`, multiply-shift rows, `CorrelatedRowsCMS` (the double-hashing pitfall). |
| `heavy_hitters.hpp`, `heavy_hitters.cpp` | `MisraGries` (mergeable), `SpaceSaving` (O(1) stream-summary, per-item error bounds), `CountMinTopK`. |
| `hll.hpp`, `hll.cpp` | `HyperLogLog`: registers, raw / classic / Ertl estimators, merge, sparse mode, intersection. |
| `sampling.hpp`, `sampling.cpp` | Algorithm R, Algorithm L (skips), A-Res weighted sampling, `merge_weighted`, `biased_sample` (negative control). |
| `minhash.hpp`, `minhash.cpp` | `shingles`, `jaccard`, `MinHash`, `LSHIndex`, `candidate_probability`, `simhash`, `hamming`, synthetic near-duplicates. |
| `sizing.hpp`, `sizing.cpp` | The interview calculator: bits per item, HLL precision, CMS dimensions, the 10^9-item memory table. |
| `probabilistic_check.cpp` | 37 checks in under a second against brute force, formulas and guarantees, with negative controls (one hash for all k, identity hashing, arithmetic-mean HLL, biased reservoir, cuckoo delete hazard). |
| `hll_visual.cpp` | A 16-register HyperLogLog step by step: hash bits, register, rho, estimate, duplicate, merge. |
| `make_figures.cpp` → `images/` | Draws the nine figures from the module's own code. |

### Suggested order

1. Read sections 1–2. Run `./run probabilistic/hashing`: identity hashing on structured keys is
   a disaster that a test with sequential keys never catches.
2. Read sections 3–4, run `./run probabilistic/bloom`, then read `BloomFilter`.
3. Read section 5 and run `./run probabilistic/cuckoo`.
4. Read sections 6–7; run `./run probabilistic/cms` and `./run probabilistic/heavy_hitters`.
5. Run `./run probabilistic/hll_visual` (press Enter through a 16-register HLL), then read
   section 8 and run `./run probabilistic/hll`.
6. Read sections 9–10; run `./run probabilistic/sampling` and `./run probabilistic/minhash`.
7. Run `./run probabilistic/probabilistic_check`: every claim so far, checked.
8. Read sections 11–12 with `./run probabilistic/sizing` open, then the case studies, the
   principal lens, the interview questions (out loud) and the exercises.

To redraw the pictures: `./run probabilistic/make_figures`. Run everything from the repo root.
The first run of a program compiles it; after that each one takes about a second or less.
Everything is deterministic: the numbers quoted below are what you will see.

---

## 1. Why approximate: the memory/accuracy trade

**The problem.** A web crawler has fetched 10 billion URLs and must decide, for each newly
discovered link, whether it has seen it before. An exact set of 10^10 URLs at ~80 bytes each is
~800 GB; even a half-full hash table of 64-bit fingerprints is ~150 GiB (10^10 × 8 bytes / 0.5 =
160 GB). A Bloom filter with a 1% false-positive rate needs 9.6 bits per URL, 11.2 GiB, and fits
in one machine's RAM. The price: 1 in 100 genuinely new URLs is wrongly skipped as "seen", which
for a crawler means a slightly lower coverage, a trade almost every crawler happily makes.

That is the whole module in one example. Sketches give up **exactness** to gain **memory**
(and with it speed, mergeability and the ability to run in a single pass over a stream).
Four families cover nearly every interview question. In the table, N is the number of events in
the stream, and ε (epsilon) and δ (delta) are two small numbers that you choose: with ε = 0.1%
and δ = 1%, an estimate is too high by at most 0.1% of all events, 99 times in 100. m and k count
the counters or hashes that a sketch keeps. J is the similarity of two sets, from 0 to 1.

| Question | Exact structure | Sketch | Error you accept |
|---|---|---|---|
| Is x in the set? (membership) | hash set | Bloom / cuckoo / XOR filter | false positives at rate p; never false negatives |
| How many times did x occur? (frequency) | hash map of counters | Count-Min / Count sketch | too high by at most εN, with probability 1 − δ |
| Which items occur most? (heavy hitters) | hash map + sort | Misra-Gries / Space-Saving | items above N/k always found; counts ± N/k |
| How many distinct items? (cardinality) | hash set | HyperLogLog | relative std error 1.04/√m |
| A fair sample of the stream | the whole stream | reservoir / A-Res | none (exact distribution), only sampling noise |
| How similar are A and B? | the full sets | MinHash / SimHash (+ LSH) | ±√(J(1−J)/k) |
| What is the p99? (quantiles) | all values, sorted | t-digest / DDSketch / KLL | rank or relative error ε ([`../observability/`](../observability/)) |

Computed by `./run probabilistic/sizing` for 10^9 items:

![Memory for 10^9 items: exact vs sketch](images/memory.svg)

**What to look at:** the x-axis is logarithmic. Counting distinct items exactly costs
14.9 GiB (64-bit hashes in a hash table at 50% load); a HyperLogLog with 0.81% error costs
12.0 KiB, about **1.3 million** times less. Membership compresses far less: a 1% Bloom filter
is 1.1 GiB, ~13× smaller than the fingerprint table, and nothing can beat the floor of
$\log_2(1/p)$ bits per item (1.2 GiB at 0.1%). The reason, roughly: one more bit per item can at
best halve the chance that a stranger is mistaken for a member, so reaching 1 in 1,000 takes
$\log_2 1000 \approx 10$ halvings, 10 bits. A Count-Min sketch with error ≤ 1,000 events out
of 10^9 is 72.6 MiB vs 3.0 GiB for an exact map of 10^8 keys. MinHash still needs 477 GiB for
a billion documents, which is why SimHash (7.5 GiB) exists.

Three properties make sketches more than "small hash tables", and interviewers probe all three:

1. **Fixed size, chosen by the error, not the data.** An HLL is 12 KiB after a thousand or a
   trillion items: capacity planning is trivial and memory blow-ups impossible.
2. **Single pass, O(1) per item**, so a sketch keeps up with a stream at line rate.
3. **Mergeable.** Sketches from different machines or windows combine into the sketch of
   the union (Bloom by OR, HLL by max, Count-Min by sum): count unique users per minute on
   1,000 shards, answer "per day, all shards" without revisiting raw events (section 12).

**When not to use a sketch.** When the answer must be exact (billing, balances, quota
enforcement that has legal weight, deduplication of payments), when the data is small enough
that an exact set fits comfortably (a million 64-bit IDs is 8 MB: just use a set), or when you
need to *enumerate* the members (a Bloom filter can't list what it contains). A sketch is a
tool for the cases where exact costs 1,000× more and nobody would notice the difference.

## 2. Hashing: the raw material

Every structure in this module assumes a hash that behaves like a random function: each key
maps to a uniform 64-bit number, independent of every other key's. All the error bounds in
sections 3–10 are derived under that assumption, so a weak hash silently voids all of them.

**Three rules, each learned the hard way:**

1. **Never use the language's built-in hash.** The C++ standard only promises that `std::hash`
   gives equal keys equal values during one run of one program. Every library computes it
   differently, and some languages even salt theirs anew at every start. So a Bloom filter
   written by one program can be garbage when another one reads it. And for integers `std::hash`
   is usually the *identity* (GCC and Clang). `hashing.hpp` uses BLAKE2b for text and
   SplitMix64's finalizer for integers, both the same everywhere.
2. **Uniform on *your* keys, not on random keys.** Real keys are structured: sequential IDs,
   multiples of a page size, URLs sharing a prefix. `./run probabilistic/hashing` puts 100,000
   keys into 256 buckets and computes the chi-square statistic: the sum of
   (count − expected)² / expected over all buckets. A fair hash gives about 255, and more than
   331 only once in 1,000 runs:

   | Hash | Keys | chi-square |
   |---|---|---|
   | identity (`std::hash<int>` in GCC and Clang) | 0, 1, 2, ... | **0** (perfect, by luck of the keys) |
   | identity | 0, 256, 512, ... | **25,500,000** (every key in bucket 0) |
   | `splitmix64` | 0, 256, 512, ... | 283 |
   | `hash64` (BLAKE2b) | "user-0", "user-1", ... | 253 |

   The identity hash passes a test with sequential keys and collapses on keys that share low
   bits. The check's negative control (`check_hashing`) keeps exactly this failure in view.
3. **Version the hash function and its seed with the data.** A sketch is only meaningful
   with the exact hash that built it; two HLLs built with different seeds cannot be merged.
   Changing the hash library in a deploy invalidates every persisted sketch (section 14).

**SplitMix64**, the integer mixer used here, is two xor-shift-multiply rounds and a last
xor-shift. Each step is invertible, so it is a bijection on 64-bit integers (distinct keys never
collide before the final `mod m`), and every output bit depends on every input bit.

**k hashes from two: Kirsch–Mitzenmacher.** A Bloom filter needs k independent positions.
Computing k cryptographic hashes is slow; Kirsch and Mitzenmacher (2006) proved that
$g_i(x) = (h_1(x) + i \cdot h_2(x)) \bmod m$ for $i = 0..k-1$ gives the same asymptotic
false-positive rate. Here mod $m$ means the remainder after dividing by $m$: with $m = 10$,
$h_1 = 3$ and $h_2 = 4$ the positions are 3, 7, 1 (from 11) and 5 (from 15). `hash_pair` gets both
halves from one 128-bit BLAKE2b call (text) or two SplitMix rounds (integers). Three subtleties:

- $h_2$ must be independent of $h_1$ *modulo m*. An earlier version of `hash_pair` derived
  $h_2$ by rotating $h_1$ by 32 bits (one mix instead of two). On an 11,028-bit filter the
  measured FPR rose from the 0.46% its fill ratio predicted to 0.62%, because $h_1 \bmod m$
  and $h_2 \bmod m$ became linear functions of the same two 32-bit halves. The comment above
  `hash_pair` records it.
- The trick is fine for Bloom filters but **wrong for Count-Min rows** (section 6): two items
  that agree on $(h_1 \bmod w, h_2 \bmod w)$, probability about $1/w^2$, collide in every row,
  and the min over rows stops protecting them.
- $h_1 + i \cdot h_2$ does not fit in 64 bits. The sum wraps around at $2^{64}$, which leaves
  another remainder than the formula, and than a reader written in a language with big integers:
  it would probe other bits and miss keys that are there. `nth_position` reduces both hashes
  modulo $m$ before it adds them.

**The birthday bound.** Replace keys by $b$-bit fingerprints: how likely is it that two of the $n$
keys collide? There are about $n^2/2$ pairs of keys, and each pair collides with probability
$2^{-b}$. The chance that no pair collides is about $e^{-(n^2/2) \cdot 2^{-b}}$, so a collision has
probability about $1 - e^{-n^2/2^{b+1}}$. The classic example: 23 people make 253 pairs, and
$1 - e^{-253/365} = 0.50$, so two of them share a birthday half of the time. From
`./run probabilistic/hashing`: with 32-bit fingerprints, 100,000 keys already collide with
probability 0.688; with 64-bit fingerprints, a billion keys collide with probability 0.0267. So
"store 64-bit hashes instead of URLs" is an almost exact dedupe. Up to ~10^9 items you probably
see no collision at all. At 10^10 expect about $n^2/2^{65} \approx 2.7$ of them: three URLs in ten
billion are wrongly skipped, which is fine for a crawler and not for payments.

**Adversarial keys.** If users choose the keys (URLs, headers), a fast hash with a public
seed invites hash flooding: crafted keys that all hit the same bits or cells. Use a keyed
hash (SipHash, or BLAKE2b with a secret key); SplitMix64 is for trusted keys.

## 3. Bloom filters

**The problem.** An LSM-tree ([`../storage_engines/`](../storage_engines/)) keeps data in
many immutable SSTable files. A read for a key that does not exist would have to check every
file, one disk read each. A crawler asks "seen this URL?" a billion times a day against a set
too big for RAM. A CDN wants to avoid caching objects that will only ever be requested once.
All three need a cheap, in-memory "definitely not here" test.

**The mechanism** (Bloom 1970). Keep an array of $m$ bits, all 0. To add $x$, set the $k$ bits
at positions $g_1(x), \dots, g_k(x)$. To query $x$, check those $k$ bits: if any is 0, $x$
was **definitely never added**; if all are 1, $x$ was **probably** added.

```cpp
// bloom.hpp, class BloomFilter; nth_position(h, i, m) is (h1 + i*h2) mod m
bool might_contain(Key item) const {
    const HashPair h = hash_pair(item, seed);
    for (int i = 0; i < k; ++i)
        if (!bit(nth_position(h, i, m))) return false;  // one clear bit is proof of absence
    return true;
}
```

There are never false negatives: an added item set its own bits, and bits are never cleared.
False positives happen when *other* items happened to set all $k$ of your bits.

**Deriving the false-positive rate.** After $n$ insertions ($kn$ bit-sets), a particular bit is
still 0 with probability

```math
\left(1 - \frac{1}{m}\right)^{kn} \approx e^{-kn/m}
```

For example, after 1,000 bit-sets in 1,000 bits: $0.999^{1000} = 0.3677$ and $e^{-1} = 0.3679$.
(It works because $\ln(1 - x) \approx -x$ for a small $x$.) A query for a new item checks $k$
(approximately independent) bits; all are 1 with probability

```math
p = \left(1 - e^{-kn/m}\right)^{k}
```

**The optimal k.** Too few hashes and each query checks too few bits; too many and the array
fills up. To find the best point, call $u = e^{-kn/m}$ the share of bits that are still 0. Then
$k = -\frac{m}{n} \ln u$, and

```math
\ln p = k \ln(1 - u) = -\frac{m}{n} \cdot \ln u \cdot \ln(1 - u)
```

Swapping $u$ and $1 - u$ changes nothing, and the product $\ln u \cdot \ln(1 - u)$ has only one peak
([proof](https://github.com/aman1117/math/blob/main/sketches/README.md#bloom-filters)). So it is largest,
and $p$ smallest, in the middle: $u = 1/2$. The best filter is **half full**, with

```math
k^{*} = \frac{m}{n}\ln 2, \qquad p = 2^{-k^{*}} = 0.6185^{\,m/n}, \qquad \frac{m}{n} = \frac{-\ln p}{(\ln 2)^2} = 1.44 \log_2\frac{1}{p}
```

(The numbers are $0.6185 = 2^{-\ln 2}$, $1.44 = 1/\ln 2$ and, below, $0.4805 = (\ln 2)^2$.)

**Sizing, worked.** 10^9 URLs at $p = 0.01$: $m/n = -\ln(0.01)/0.4805 = 9.59$ bits per item,
$k = 9.59 \times 0.693 = 6.6 \to 7$ hashes, $m = 9.59 \times 10^9$ bits = 1.12 GiB. Each
additional 4.8 bits per item divides the FPR by 10. The item size does not matter: a Bloom
filter of 2 KB documents costs the same as one of 8-byte IDs. Measured by
`./run probabilistic/bloom` (20,000 keys inserted, 100,000 never-inserted keys queried):

| target | m (bits) | k | predicted FPR | measured FPR | n estimated from fill ratio |
|---|---|---|---|---|---|
| 10% | 95,851 | 3 | 10.07% | 10.02% | 19,930 |
| 1% | 191,702 | 7 | 1.004% | 0.952% | 19,993 |
| 0.1% | 287,552 | 10 | 0.100% | 0.099% | 19,987 |

The last column is a bonus: since the expected number of set bits is $X = m(1 - e^{-kn/m})$,
you can invert it, $n \approx -\frac{m}{k}\ln(1 - X/m)$, and estimate how many distinct items a
filter holds (`estimated_count`). Monitoring that number, or the fill ratio itself, tells
you when a filter is overfull long before users notice false positives.

![Bloom filter false-positive rate](images/bloom_fpr.svg)

**What to look at:** on the left, measured points (dots) sit on the formula (line) from 40%
FPR at 2 bits per item down to 0.005% at 20 bits per item: a straight line on a log axis,
the exponential decay $0.6185^{m/n}$. The red squares are the negative control,
`BrokenBloomFilter`, whose loop forgot to vary the hash so all $k$ positions coincide: at 10
bits per item it measures 9.65% instead of 0.88%, because it is really a $k = 1$ filter
($1 - e^{-n/m} = 0.095$), and it still has zero false negatives, so every functional test
passes. On the right, at a fixed 10 bits per item, the FPR is 9.65% with $k = 1$, bottoms out
at 0.85–0.93% for $k = 6$–8 (formula optimum $k = 6.9$) and climbs back to 2.29% at $k = 15$
as the array fills up. The minimum is flat: by the formula $k = 5$ gives 0.94% and $k = 9$ gives
0.91%, against 0.82% at $k = 7$. So round $k$ down if hashing is expensive.

**Where it sits in a system.** The pattern is always the same: a small in-memory filter in
front of an expensive lookup, answering "no" for free and passing "maybe" through.

```mermaid
flowchart LR
    Q["get(key)"] --> MT{"in memtable?"}
    MT -- yes --> R1["return value"]
    MT -- no --> BF1{"SSTable 1<br/>Bloom says maybe?"}
    BF1 -- "no (free, in RAM)" --> BF2{"SSTable 2<br/>Bloom says maybe?"}
    BF1 -- maybe --> D1["read SSTable 1 block<br/>(1 disk I/O)"]
    D1 -- found --> R1
    D1 -- "not found (false positive)" --> BF2
    BF2 -- no --> BF3{"SSTable 3<br/>Bloom says maybe?"}
    BF2 -- maybe --> D2["read SSTable 2 block"]
    D2 -- found --> R1
    D2 -- not found --> BF3
    BF3 -- no --> NF["return not found<br/>(zero disk reads)"]
    BF3 -- maybe --> D3["read SSTable 3 block"]
```

With 10 SSTables and 1% filters, a lookup for a missing key costs on average
$10 \times 0.01 = 0.1$ disk reads instead of 10. That 100× saving is why Bigtable, Cassandra, HBase, LevelDB and
RocksDB all support a Bloom filter per SSTable (case study 13.1).

**Trade-offs.** A query costs up to $k$ random memory accesses; you cannot delete, enumerate
or resize; and the FPR degrades without limit past the planned $n$ (a 1% filter at $2n$ is at
~16%). **When not to use it:** when most queries are for present keys (it then saves nothing),
when you need deletes (section 5), when an exact set is small enough, and whenever a false
positive is a correctness bug rather than a wasted lookup ("this payment was already
processed").

## 4. Counting, scalable and other Bloom variants

**Counting Bloom filter: deletes.** Replace each bit by a 4-bit counter (Fan, Cao, Almeida,
Broder, "Summary Cache", 2000): add increments $k$ counters, remove decrements them, query
checks all $k$ are non-zero. `CountingBloomFilter` makes a counter that reaches 15 *sticky*,
since decrementing a saturated counter could later cause a false negative. It costs 4× the
memory, and **removing an item that was never added corrupts the filter**, so `remove`
refuses when the filter says "absent". In the check, adding 10,000 keys and removing 5,000
leaves no false negatives among the survivors.

**Scalable Bloom filter: unknown n.** If you can't predict $n$, chain filters (Almeida,
Baquero, Preguiça, Hutchison 2007): when the current filter reaches its capacity, add a new
one with twice the capacity and a tighter FPR $p_i = p_0 r^i$. A query checks every filter,
so the chain's **expected** FPR is at most

```math
1 - \prod_i (1 - p_i) \;\le\; \sum_{i \ge 0} p_0 r^i = \frac{p_0}{1 - r}
```

This uses two facts. The chance that at least one filter errs is at most the sum of their
chances. And $1 + r + r^2 + \dots = 1/(1 - r)$; for $r = 1/2$ that is $1 + 1/2 + 1/4 + \dots = 2$.

With $r = 1/2$ and $p_0 = p/2$, the *expected* FPR never exceeds the target $p$, and the number
of filters grows only logarithmically. Two details make that bound honest. First, the
textbook sizing assumes the real-valued $k^{\ast} = (m/n)\ln 2$; rounding it (6.64 → 7) puts each
sub-filter slightly above its target, so `parameters_meeting` grows $m$ until
`expected_fpr(capacity, {m, k})` with the *integer* $k$ is at most $p_i$, and `fpr_bound`
combines those at-capacity values as $1 - \prod_i(1 - p_i)$. Second, it bounds an
expectation, not a measurement: one set of hashes can fill a small sub-filter more than
average, and a finite query set adds sampling noise: the average of $q$ yes/no answers spreads by
$\sqrt{p(1 - p)/q} \approx \sqrt{p/q}$ (the classic formula itself slightly
*underestimates* the FPR of small filters; Bose et al. 2008). Measured by
`./run probabilistic/bloom`: starting at capacity 1,000 with $p = 0.01$, 50,000 adds produce
6 filters ($k = 8 \dots 13$), 130.4 KiB, an expected-FPR bound of 0.978% and a measured FPR
of 0.950% over 30,000 queries. The check (capacity 125, 5,000 adds) measures **1.085%**
against the same 0.978% bound: its 1,380-bit first filter happened to fill to an implied
0.63% instead of 0.50%. So the check asserts measured ≤ bound + $4\sqrt{\text{bound}/q}$
(1.258% here), not measured ≤ bound. The cost: a query probes up to $\log_2(n/n_0)$ filters,
and the memory is larger than one right-sized filter because the later filters use more
bits per item.

Other variants worth naming: *blocked* Bloom (all k bits in one cache line: one cache miss,
slightly higher FPR), *partitioned* Bloom (k sub-arrays, one hash each), and *stable* Bloom
(Deng & Rafiei 2006: randomly decrement cells to track duplicates over an unbounded stream,
at the price of possible false negatives).

## 5. Cuckoo filters (and the rest of the filter family)

**The problem.** You need a membership filter that supports deletes (a set of active
sessions, revoked tokens, items currently in a cache) without paying 4× for a counting Bloom
filter, and ideally with fewer memory accesses per query.

**The mechanism** (Fan, Andersen, Kaminsky, Mitzenmacher, CoNEXT 2014). Store a short
**fingerprint** of each item (f bits, e.g. 12) in a hash table of $B$ buckets with 4 slots
each. Each item has two candidate buckets:

```math
i_1 = h(x) \bmod B, \qquad i_2 = \left(i_1 \oplus h(\text{fp}(x))\right) \bmod B
```

The XOR is the clever part (*partial-key cuckoo hashing*). Doing it twice brings you back:
0101 ⊕ 0011 = 0110, and 0110 ⊕ 0011 = 0101 again. So $i_1 = i_2 \oplus h(\text{fp})$ as well ($B$ is
a power of two), and you can compute the *other* bucket of any stored fingerprint without
knowing the original item. That is what makes eviction possible:

```cpp
// cuckoo.hpp, CuckooFilter::insert (after both buckets turned out to be full)
u64 i = rng.choice(std::array{i1, i2});
for (int kick = 0; kick < max_kicks; ++kick) {
    std::swap(fp, buckets[i][rng.randrange(b)]);  // evict a resident
    i = other_bucket(i, fp);                      // it moves to its other bucket
    if (put(i, fp)) return true;
}
victim = Victim{i, fp};  // still findable by lookups, so no false negative
return false;
```

A lookup reads exactly two buckets (two cache lines) whatever the FPR; a delete removes one
copy of the fingerprint from either bucket. The `victim` slot matters: when an insert fails
after 500 kicks, the last evicted fingerprint has nowhere to go, and dropping it would create
a false negative for an item that was successfully inserted earlier.

**FPR.** A query compares its fingerprint with at most $2b$ stored ones, each matching with
probability $2^{-f}$. With 12-bit fingerprints and $b = 4$ that is 8 chances of 1 in 4,096, which
add up to about 8 in 4,096 = 0.195%. In general:

```math
p \le 1 - (1 - 2^{-f})^{2b} \approx \frac{2b}{2^f}, \qquad f \ge \log_2\frac{2b}{p}, \qquad \text{bits per item} = \frac{f}{\text{load}}
```

where the load is the share of slots in use. From `./run probabilistic/cuckoo` (16,384 buckets × 4
slots × 12-bit fingerprints = 96 KiB): the first failed insert came after 63,381 items, a
**load factor of 96.7%**; the measured FPR was 0.174% against the bound 0.195%; that is 12.41
bits per item. Bucket size is what makes high load possible: the first failure came at
53.3% load with 1 slot per bucket, 87.9% with 2, 96.2% with 4 and 99.5% with 8. Four slots is
the sweet spot: 8 load fuller but double the fingerprints compared per query, costing one
more bit of $f$.

![Bits per item vs target FPR](images/space_per_item.svg)

**What to look at:** the black line is the floor, $\log_2(1/p)$ bits per item, below which no
approximate-membership structure can go. Bloom (blue) is a constant 44% above it
($1/\ln 2 = 1.44$). Cuckoo (green) pays a constant ~3 bits for its $2b = 8$ comparisons, plus its
95.5% load, and it climbs in steps because a fingerprint is a whole number of bits. So it is worse
than Bloom for loose filters (7.33 vs 4.79 bits at 10%) and better for tight ones (13.61 vs 14.38
bits at 0.1%; 24.08 vs 28.76 at 0.0001%). Where do they cross? Without the rounding,
$(\log_2(1/p) + 3)/0.955 = 1.4427 \log_2(1/p)$ gives
$\log_2(1/p) = 3/(1.4427 \cdot 0.955 - 1) = 7.9$, so $p$ is about 0.4%. With whole-bit
fingerprints the two take turns from there down to 0.09% (shaded; at 0.3% Bloom is still smaller,
12.09 vs 12.57 bits), and below 0.09% cuckoo always wins.

The paper's often-quoted "cuckoo beats Bloom below 3%" assumes **semi-sorted buckets**: sort the
four fingerprints of a bucket and encode their 4-bit prefixes together. Four *sorted* 4-bit
numbers have only 3,876 possible combinations, which is less than $2^{12}$, so 12 bits replace 16.
That saves one bit per item, at a cost in insert speed. Then
$(\log_2(1/p) + 2)/0.955 < 1.4427 \log_2(1/p)$ holds below 2.5%. This module's plain buckets cross
about six times lower.

The measured squares (f = 6, 8, 10, 12, 14 at 95% load) sit at
11.5%, 2.9%, 0.78%, 0.19% and 0.038% FPR, slightly *better* than the formula, because the
bound assumes both buckets are full.

**The deletion hazard** (`check_cuckoo` demonstrates it): fingerprints are not unique, so
deleting an item you never inserted that happens to match a stored fingerprint (a false
positive) removes *someone else's* fingerprint. In the check, deleting the never-inserted key
1000000018 from an 8-bit-fingerprint filter made the inserted key 652 disappear. Rule: only
delete items you know you added, and keep the source of truth elsewhere.

**The rest of the family.** *Quotient filters* (Bender et al., VLDB 2012) keep fingerprint
remainders in a linearly probed table with 3 metadata bits per slot, and support deletes,
resizing and merging. *XOR and binary fuse filters* (Graf & Lemire 2020, 2022) and *ribbon
filters* (Dillinger & Walzer 2021, an option in RocksDB) are static: built once from a known
set, near the floor, ideal for immutable SSTables or shipped blocklists.

| Filter | Deletes | Dynamic inserts | Bits/item at 0.1% | Memory accesses/query | Use when |
|---|---|---|---|---|---|
| Bloom | no | yes | 14.4 | k = 10 | default, simplest, any FPR |
| Counting Bloom | yes | yes | ~58 (4-bit counters) | k | rarely: cuckoo is better |
| Cuckoo (b = 4) | yes | yes, until ~95% full | 13.6 | 2 | deletes, tight FPR |
| Quotient | yes | yes, resizable | ~13–15 | 1–2 (linear probe) | deletes plus resize/merge |
| XOR / binary fuse | no | no (static) | ~12.3 / ~11.3 (1.23 or 1.13 times $\log_2(1/p)$ bits) | 3 | immutable sets |

## 6. Count-Min sketch and Count sketch

**The problem.** "How many times was this ad clicked in the last minute?" for 10^8 ads at
10^6 events per second. An exact hash map of counters is gigabytes and must be sharded; what
you usually need is accurate counts for the *frequent* items and "small" for the rest.

**The mechanism** (Cormode & Muthukrishnan 2005). A table of $d$ rows × $w$ counters, one
hash function per row. Update $x$: add 1 to one counter in each row. Query $x$: the **minimum**
of its $d$ counters. Each counter holds $f(x)$ plus whatever else collided with $x$ in that
row, so every row overestimates, and the least-polluted row is the best estimate:

```cpp
// cms.hpp, CountMinSketch::update of a conservative sketch
const std::vector<int> col = columns(item);  // one counter per row
const i64 target = lowest(col) + count;      // new lower bound on f(item)
for (int r = 0; r < d; ++r) table[r][col[r]] = std::max(table[r][col[r]], target);
```

That snippet is **conservative update** (Estan & Varghese 2002): instead of adding to all $d$
counters, raise each only as far as the new lower bound requires. It never underestimates,
is never worse than plain Count-Min (the check verifies both on every item), and usually
halves the error. Its one cost: two CU sketches can't be merged exactly by adding them.

**The guarantee.** Let $N$ be the total count. In one row, the expected mass colliding with $x$
is at most $N/w$ (each other item lands in $x$'s cell with probability $1/w$). An average limits
how often large values can occur: if errors are never negative and average $A$, then at most one
in $c$ can be larger than $c \cdot A$, or the average would be higher (*Markov's inequality*). With
$c = e$: $P(\text{row error} > eN/w) \le 1/e$. The $d$ rows are independent, so the min exceeds it
only if all do, which has probability at most $e^{-d}$:

```math
w = \left\lceil \frac{e}{\varepsilon} \right\rceil, \quad d = \left\lceil \ln \frac{1}{\delta} \right\rceil
\quad\Longrightarrow\quad
f(x) \;\le\; \hat f(x) \;\le\; f(x) + \varepsilon N \quad \text{with probability} \ge 1 - \delta
```

Worked: $\varepsilon = 0.001$ and $\delta = 0.01$ give $w = 2{,}719$, $d = 5$: 13,595 counters, 53
KiB at 4 bytes each, for *any* number of distinct items. (Why the factor $e$? Any $c > 1$ works,
with $w = c/\varepsilon$ and $d = \ln(1/\delta)/\ln c$. The number of counters $w \cdot d$ is
smallest where $c/\ln c$ is, at $c = e$.) The error is **additive**, $\varepsilon N$, and never
negative: with $N = 10^9$ events it is at most $+10^6$, perfect for an ad with 10^7 clicks and
meaningless for one with 50. Count-Min answers questions about heavy items.

**Count sketch** (Charikar, Chen, Farach-Colton 2002) adds a random sign $s_r(x) = \pm 1$ per row:
update adds $s_r(x)$, the estimate is the **median** of $s_r(x) \cdot C[r][h_r(x)]$, where $C$ is
the table of counters. Colliding items now cancel on average, so the estimate is unbiased (it can
go below the truth). The error scales with $\lVert f \rVert_2 = \sqrt{\sum_y f(y)^2}$ instead of
$N = \lVert f \rVert_1 = \sum_y f(y)$: the typical (root-mean-square) error of one row is
$\lVert f \rVert_2 / \sqrt{w}$. Two items with counts 3 and 4 have $\lVert f \rVert_1 = 7$ and
$\lVert f \rVert_2 = \sqrt{9 + 16} = 5$. If one item has all the events, both are $N$. If $D$
items share them evenly, $\lVert f \rVert_2 = \sqrt{D \cdot (N/D)^2} = N/\sqrt{D}$. So
$\lVert f \rVert_2 \ll N$, and Count sketch gains most, when there are many distinct items and
none dominates.

**Row hashes must be independent.** `cms.hpp` uses multiply-shift hashing per row,
$((a_r h + b_r) \bmod 2^{64}) \gg 32$ (that is, the top 32 of the 64 bits), on one 64-bit base
hash $h$. `CorrelatedRowsCMS` uses the Bloom-filter trick $h_1 + r h_2$ instead; on the Zipf
stream below, with $w = 272$, its max error was 1,032 vs 565 (seed 1) and 4,434 vs 420 (seed 2):
items colliding with a heavy hitter in *every* row. With seed 3 no such collision happened (486
vs 518), so a test with one seed can miss this bug.

Measured by `./run probabilistic/cms` on a Zipf(1.0) stream of $N = 100{,}000$ events over
19,552 distinct items ($\lVert f \rVert_2 = 11{,}309$), $d = 5$:

| sketch | counters | mean abs error | max abs error | min signed error |
|---|---|---|---|---|
| CMS, ε = 1% (w = 272) | 1,360 | 154.0 | 565 | +74 |
| CU, ε = 1% (w = 272) | 1,360 | 85.4 | 218 | 0 |
| Count sketch, w = 272 | 1,360 | 37.1 | 896 | −896 |
| CMS, ε = 0.1% (w = 2,719) | 13,595 | 7.4 | 32 | 0 |
| CU, ε = 0.1% (w = 2,719) | 13,595 | 3.5 | 17 | 0 |
| Count sketch, w = 2,719 | 13,595 | 3.9 | 144 | −74 |

The worst CMS error, 565, is well inside the guarantee $\varepsilon N = 1{,}000$: the bound is
loose because Zipf mass is concentrated in a few items that rarely collide with yours.

![Count-Min, conservative update and Count sketch error](images/cms_error.svg)

**What to look at:** left, every error falls with width (log-log, $d = 4$, $N = 50{,}000$): CMS
mean error from 561 at $w = 50$ to 2.5 at $w = 3{,}200$, always under the dashed $eN/w$ bound,
even for the max. Conservative update (orange) is 1.7–2.3× better at every width for the same
memory. Count sketch (green) has the smallest *mean* error at small widths (132 vs 561 at
$w = 50$) but the worst *max* error (3,358 at $w = 50$): when a heavy item collides with you in
half the rows, the median inherits it, with either sign. Right, the per-item view at $w = 272$:
items seen once are estimated at 35–250× their true count, items above 1,000 events are at most 9%
too high. Conservative update brings every item above 100 events within 1%. A Count-Min sketch is
a **heavy-item** instrument.

**Operating it.** Sketches with the same $(w, d, \text{seed})$ merge by cell-wise sum (the
check verifies merge == sketch of the concatenated stream). For a sliding window keep a ring
of per-minute sketches; for decay (TinyLFU, case study 13.5) halve every counter periodically.
**When not to use it:** for low-frequency items (εN swamps them), when you need the *list* of
heavy items (pair it with a heap, or use section 7), or for counts that must never over-count.

## 7. Heavy hitters: Misra-Gries, Space-Saving and CMS + heap

**The problem.** "Top 100 trending hashtags", "IPs sending the most requests", "the 10 most
clicked ads this minute". You can't keep a counter per item, but you can keep $k$ counters
and still catch every item above $N/k$.

**Misra-Gries** (1982) keeps $k-1$ (item, count) pairs. A monitored item increments its counter;
a new item takes a free slot; when no slot is free, **every counter is decremented** (zeros
are dropped) and the new item is discarded. Each decrement step cancels $k$ distinct
occurrences (the new one plus $k-1$ counters), and there are only $N$ occurrences, so there are
at most $N/k$ decrement steps. Try it on the stream a b a c a b with $k = 3$, so two counters: c
finds both taken, so a drops from 2 to 1 and b from 1 to 0 (out). The summary ends with a = 2 and
b = 1. The true counts are 3 and 2, so each is too low by 1, and $N/k = 6/3 = 2$ allows 2.

```math
f(x) - \frac{N}{k} \;\le\; \hat f(x) \;\le\; f(x)
```

Any item with $f(x) > N/k$ therefore has a positive counter at the end: **no false negatives
above N/k**. MG summaries are mergeable (add counters, subtract the $k$-th largest, keep the
positive ones; Agarwal et al. 2012), which the check verifies.

**Space-Saving** (Metwally, Agrawal, El Abbadi 2005) keeps $k$ counters and, when full,
**replaces the minimum**: the newcomer inherits count $m + 1$ and records $m$ as its maximum
overestimation. Because the $k$ counters always sum to $N$, $m \le N/k$:

```math
f(x) \;\le\; \hat f(x) \;\le\; f(x) + \text{err}(x), \qquad \text{err}(x) \le \min\text{count} \le \frac{N}{k}
```

`SpaceSaving` keeps the classic *stream-summary* structure (buckets of items with equal counts
plus a pointer to the minimum), so every update is O(1). The two algorithms are really the same:
subtract the minimum from every Space-Saving counter and you get the Misra-Gries counters, so each
decrement step raises that minimum by 1 ([question 13](#16-interview-check)). On the Zipf stream
below, Misra-Gries made 825 decrement steps and Space-Saving ended with a minimum count of exactly
825.

Measured by `./run probabilistic/heavy_hitters` ($N = 100{,}000$, $k = 100$, $N/k = 1{,}000$):
on Zipf(1.0) the 9 items above $N/k$ were all found by both, with a max error of 825; on an
adversarial stream (one heavy item hidden among many items just below $N/k$) the heavy item
was found by both, error 836/835. The check asserts both bounds for **every** item on Zipf,
uniform and adversarial streams.

**Top-k is harder than heavy hitters.** The guarantee is about items above $N/k$; the top 20
may be far below that. Here the 20th item had 445 occurrences (0.45% of the stream):

| summary | counters | top-20 recall |
|---|---|---|
| Space-Saving | 20 | 35% |
| Space-Saving | 100 | 85% |
| Space-Saving | 1,000 | 100% |
| CMS (CU) 136 × 4 + top-20 heap | 544 | 90% |
| CMS (CU) 544 × 4 + top-20 heap | 2,176 | 100% |

![Heavy hitters: recall and Space-Saving bounds](images/heavy_hitters.svg)

**What to look at:** left, recall of the true top 20 on a 50,000-event Zipf stream as the
counter budget grows. Space-Saving (squares) and Misra-Gries (circles) lie on top of each other:
30% at 40 counters, 95% at 160, 100% from 320. They keep the same items above the minimum; at 20
and 80 counters, one of the items *at* Space-Saving's minimum happens to be in the true top 20,
which adds 5 points. A Count-Min sketch of the same
number of counters plus a 20-entry heap reaches only 55% at 160 and needs 640. Rule of
thumb: to get the top $K$ reliably, use $k$ well above $N / f_K$ counters, here
$50{,}000/225 \approx 220$ (the 20th item has 225 occurrences), and in practice 5–10× $K$ on
Zipf data. Right, the 60 largest of 200 Space-Saving counters: the true count (dot) always
lies inside the reported interval [count − err, count]; above $N/k = 250$ the errors are at
most 6 (those items were rarely evicted), below it the intervals stretch down from 185 (the
minimum count) to almost 1.

**Per byte, not per counter.** A Space-Saving entry (key, two counts, pointers) costs tens
of bytes, a CMS counter 4: with long keys CMS + heap can win per byte.

**When not to use them.** When you need exact counts for the reported items (do a second
exact pass, or count the candidates exactly in a second stage); when "trending" means
*growth*, not volume (compare a short-window sketch against a long-window baseline); when the
stream is uniform (nothing is above $N/k$ and the summary is noise).

## 8. HyperLogLog

**The problem.** "How many distinct users visited each of our 10^5 pages today?" An exact
set per page holds every user ID; summing across pages, regions and days multiplies it.
Distinct counting is also not additive: per-hour uniques don't sum to per-day uniques, so you
can't pre-aggregate counts, only *sets*, or sketches of sets that merge like sets.

**The intuition** (Flajolet & Martin 1985). Hash every item to a uniform bit string. A hash
starting with $r - 1$ zeros then a 1 has probability $2^{-r}$; if the longest such run you
have seen is $r$, you have probably seen about $2^r$ distinct items (as with coins: ten heads in
a row turn up about once in 1,024 tries, so whoever has seen them has tried often). Duplicates hash
identically, so they change nothing: distinctness is free. One such observation is extremely
noisy (it is off by a factor of 2 at the drop of a coin), so **stochastic averaging**
splits the stream into $m = 2^p$ substreams by the first $p$ bits of the hash and keeps the
maximum per substream in a *register*:

```cpp
// hll.hpp, HyperLogLog::add_hash; q = 64 - p
const int idx = static_cast<int>(h >> q);                       // the first p bits: which register
const int rho = q - std::bit_width(h & ((1ULL << q) - 1)) + 1;  // position of the first 1 in the rest
if (rho <= value(idx)) return;
registers[idx] = static_cast<u8>(rho);
```

Run `./run probabilistic/hll_visual` to watch eight items land in 16 registers.

**The estimate** combines the per-register estimates $2^{M_j}$ with a **harmonic mean**
(Flajolet, Fusy, Gandouet, Meunier 2007):

```math
E = \alpha_m \, m^2 \left( \sum_{j=1}^{m} 2^{-M_j} \right)^{-1}, \qquad \alpha_m \approx \frac{0.7213}{1 + 1.079/m}, \qquad \text{standard error} \approx \frac{1.04}{\sqrt{m}}
```

Read it in three parts. $M_j$ is the value of register $j$, and $m / \sum_j 2^{-M_j}$ is the
harmonic mean of the $2^{M_j}$: the estimated number of items *per register*. There are $m$
registers, which gives the second factor $m$. The constant $\alpha_m \approx 0.72$ removes a known
bias: without it the estimate would be about 39% too high. The error falls like $1/\sqrt{m}$
because the estimate averages $m$ independent registers; 1.04 is a constant computed in the paper.

**The harmonic mean matters** because register values have a heavy upper tail: one lucky
register with $M = 20$ adds $2^{20}$ to an arithmetic mean but only $2^{-20}$ to the harmonic
sum. The check's negative control measures it over 30 sketches of 10,000 items with 1,024
registers: relative standard deviation **106.4%** for an arithmetic mean, **3.5%** for the
harmonic one (theory 3.25%). LogLog (Durand & Flajolet 2003) averaged the register values
(a geometric mean of $2^{M_j}$) for $1.30/\sqrt{m}$; the harmonic mean brings it to $1.04/\sqrt{m}$.

**Sizing, worked.** With a 64-bit hash and $p = 14$: $m = 16{,}384$ registers, $\rho \le 51$
fits in 6 bits, $16{,}384 \times 6 / 8$ = **12 KiB**, standard error $1.04/128 = 0.0081$, or 0.81%
(1.96 × 0.81% = ±1.6% at 95% confidence), for 10^3 or 10^12 items alike: Redis's `PFCOUNT` (case
study 13.3). Four times the memory halves the error: $p = 16$ is 48 KiB for 0.41%.

![HyperLogLog standard error vs number of registers](images/hll_error.svg)

**What to look at:** each dot is the standard deviation of the relative error over 24–40
sketches of $n = 20m$ items; the line is $1.04/\sqrt{m}$. The dots follow it over three orders
of magnitude: 31% at $p = 4$ (12 bytes), 2.9% at $p = 10$ (768 bytes), 0.83% at $p = 14$
(12 KiB). The scatter is sampling noise of the standard deviation itself, about
$1/\sqrt{2 \cdot 29} = 0.13$ of its value with 30 trials; the check measures 6.46% vs 6.50% with 80
trials at $m = 256$.

**Small cardinalities and bias.** With $n \ll m$ most registers are still 0 and the raw
formula is wildly wrong, because even an empty sketch reports $\alpha_m m \approx 11{,}800$ items:
`./run probabilistic/hll` measures **+118,124%** at $n = 10$ and +73% at $n = 10{,}000$ ($p = 14$).
The 2007 paper switches to **linear counting** whenever the raw estimate is below $2.5m$. Throw
$n$ balls into $m$ bins: about $V = m e^{-n/m}$ bins stay empty. Solve for $n$ and the number $V$ of
empty registers gives $n \approx m \ln(m/V)$. That repairs small $n$ but leaves a bias bump just
above the switch. Google's
HyperLogLog++ (case study 13.4) patched it with empirically measured bias tables and a
per-precision threshold. **Ertl's improved estimator** (2017), implemented in
`HyperLogLog::estimate`, removes the need for both: it uses the whole histogram of register
values, with two closed-form corrections, $\sigma$ for empty registers and $\tau$ for saturated
ones (two short sums: `ertl_sigma` and `ertl_tau` in `hll.hpp`), and is accurate from 0 to
$2^{64}$ with no thresholds and no tables.

![HyperLogLog estimators across the cardinality range](images/hll_bias.svg)

**What to look at:** mean relative error (line) ± one standard deviation (band) of 20 sketches
with $m = 1{,}024$ as $n$ grows from 10 to 61,000. The raw estimator (blue) is off the chart
below ~1,000 items (+1,200% at $n = 59$) and only converges above about $3m$. The classic estimator
(orange) follows linear counting, then jumps to the raw estimate at $2.5m = 2{,}560$: its mean
error peaks at **+1.9%** at $n = 2{,}575$, a bias of more than half a standard error, right
where many real keys live. Ertl's estimator (green) has no bump; the check measures, at
$n = 2.6m$ over 30 sketches, +1.77% mean error for the classic rule and −0.16% for Ertl.

**Merge, union and intersection.** Two HLLs with the same $p$ and hash merge by
**register-wise max**, and the result is *identical* to the sketch of the union (the check
compares registers byte for byte): per-minute sketches roll up to days, shards to the globe.
Max is idempotent, commutative and associative, so an HLL is a state-based CRDT
([`../replication/`](../replication/)): replicas can gossip sketches in any order, any number
of times. Intersections are not native: inclusion-exclusion, $|A| + |B| - |A \cup B|$,
measured 195,204 for a true 200,000 (−2.4%), because the absolute errors of three estimates
of 600,000–1,000,000 items land on a result 5× smaller. For small overlaps of large sets the
relative error explodes; use MinHash (section 10) or theta sketches (section 11).

**Sparse representation.** With 1,000 items at most 1,000 of 16,384 registers are non-zero.
`HyperLogLog(14, seed, true)` starts sparse: it keeps the non-zero registers in a map until more
than $m/4$ are set, 3,880 bytes instead of 12,288. Redis and HLL++ do the same (HLL++ also raises
the precision to $p' = 25$ while sparse). It matters for one HLL *per key*: 10^8 pages × 12 KiB
dense is 1.1 TiB.

**When not to use it.** When counts must be exact (billing on unique users, legal reporting);
for tiny cardinalities on many keys without a sparse mode (an exact set of 100 IDs is 800
bytes); when you need intersections of small subsets; when you need to know *which* items
(HLL can't list or delete them: GDPR erasure of one user from an HLL is impossible, so
store HLLs only for aggregates that tolerate that).

## 9. Sampling a stream

**The problem.** Keep a uniform sample of 1,000 log lines (or requests, or traces) from a stream
of unknown length, in one pass and O(k) memory, so that dashboards, debugging and model
training can look at "typical" traffic without storing it all.

**Algorithm R** (attributed by Vitter 1985 to Waterman): keep the first $k$ items; item number
$i + 1$ (for $i \ge k$) replaces a uniformly random slot with probability $k/(i+1)$:

```cpp
// sampling.hpp, reservoir_sample; i counts the items seen so far
for (const auto& x : stream) {
    if (i < k) {
        reservoir.push_back(x);
    } else {
        const i64 j = rng.randrange(i + 1);  // uniform in [0, i]: keep x with probability k / (i + 1)
        if (j < k) reservoir[j] = x;
    }
    ++i;
}
```

**Proof by induction.** After $i = k$ items all $k$ are in: probability $k/k = 1$, as it should
be. Now suppose that after $i$ items each is in the reservoir with probability $k/i$. Item $i+1$
enters with probability $k/(i+1)$. An item already inside is evicted only if item $i+1$ enters
*and* picks its slot: probability $\frac{k}{i+1} \cdot \frac{1}{k} = \frac{1}{i+1}$. So it is
still inside with probability $\frac{k}{i} \cdot \frac{i}{i+1} = \frac{k}{i+1}$. ∎

**Algorithm L** (Li 1994) skips ahead: it draws how many items to *skip* before the next
replacement, from the right geometric-like distribution. It needs random numbers only for the
items that enter: item $i$ enters with probability $k/i$, and
$\frac{k}{k+1} + \frac{k}{k+2} + \dots + \frac{k}{n} \approx k \ln(n/k)$. So $O(k(1 + \log(n/k)))$
random numbers are enough instead of $n$; a large win when $n \gg k$. **A-Res** (Efraimidis &
Spirakis 2006) samples with weights: give item $i$ the key $u_i^{1/w_i}$ with $u_i$ uniform in (0,
1) and keep the $k$ largest keys. Why that power? $P(u^{1/w} \le t) = P(u \le t^w) = t^w$, which
is also the probability that the best of $w$ ordinary draws is at most $t$: an item of weight 3
holds three lottery tickets. Because the sample is "the $k$ largest keys", per-shard samples
**merge exactly**: take the $k$ largest keys of the union of shard samples (`merge_weighted`; the
check compares merged and single-stream inclusion frequencies).

Measured by `./run probabilistic/sampling` ($k = 5$ of $n = 20$, 20,000 trials, fair =
5,000 per item): Algorithm R ranges 4,891–5,155 and Algorithm L 4,892–5,116, while "replace a
random slot with probability 1/2" keeps the last item 10,118 times and some middle items only
2,175 times (the check's chi-square: 14.0 and 13.3 vs 18,086, critical value 43.9). A-Res with
weights 1..10 and $k = 1$ picks item 10 with frequency 0.185 vs $10/55 = 0.182$. (A detail: the 5
picks of one trial are always different, so a fair sampler averages a chi-square of
$n - k = 15$ here, not the usual $n - 1 = 19$. The test is a little too lenient, never too strict.)

**When not to use it.** When you must keep *every* rare event (errors, slow requests): a 1%
uniform sample keeps 1% of them. Use stratified or tail-based sampling instead (keep all
errors, sample the successes), as in trace sampling ([`../observability/`](../observability/)).

## 10. Similarity: MinHash, LSH and SimHash

**The problem.** A crawler fetches billions of pages and a large share are near-copies: mirrors,
syndicated articles, the same page with a different ad or date. Comparing all pairs of $n = 10^9$
documents is $n(n - 1)/2 = 5 \times 10^{17}$ comparisons. You need (1) a compact signature from
which similarity can be estimated, and (2) a way to find similar pairs without comparing all of
them.

**MinHash** (Broder 1997). Represent a document by its set of *shingles* (here, all 4-word
windows, hashed to 64 bits) and similarity by the Jaccard index $J(A, B) = |A \cap B| / |A \cup B|$.
Apply a random hash $h$ to every shingle and keep the minimum. The minimum of $A \cup B$ is
equally likely to be any of its elements, and $\min h(A) = \min h(B)$ exactly when that
element is in $A \cap B$:

```math
P\left[\min h(A) = \min h(B)\right] = \frac{|A \cap B|}{|A \cup B|} = J(A, B)
```

With $k$ independent hashes, each slot is a coin that lands "equal" with probability $J$. So the
fraction of equal slots estimates $J$ with standard error $\sqrt{J(1-J)/k}$, as for any share of $k$
coin flips: ±0.044 at $J = 0.5$ with $k = 128$. Measured by `./run probabilistic/minhash`
on near-duplicates of a 200-word document: 2 words changed → exact $J = 0.950$, MinHash
0.945; 10 words → 0.698 vs 0.719; 50 words → 0.205 vs 0.195.

**LSH banding: finding the pairs.** Cut each $k = b \cdot r$ signature into $b$ bands of $r$ rows
and hash each band into a bucket. Two documents become *candidates* if they share a bucket in
**any** band. A band matches with probability $s^r$ (all $r$ rows equal), so

```math
P(\text{candidate}) = 1 - \left(1 - s^{r}\right)^{b}, \qquad \text{threshold} \approx \left(\frac{1}{b}\right)^{1/r}
```

an S-curve: pairs well below the threshold almost never meet, pairs well above almost always do.
The threshold is the similarity where one matching band is expected, $b \cdot s^r = 1$; there the
probability is about 64%, not 50% (that point is a little lower, 0.509 instead of 0.549 for the
numbers below). With $b = 20, r = 5$: $s = 0.4 \to 0.186$, $0.5 \to 0.470$, $0.6 \to 0.802$,
$0.8 \to 1.000$, threshold 0.549. Only candidates are compared exactly, so the work is
proportional to the number of near-duplicates, not to $n^2$. In the check, an index of 60
documents (30 with a mutated copy) returned exactly the 30 true pairs with $J \ge 0.8$ and no
other candidate out of 1,770 possible pairs.

![LSH S-curves with measured MinHash points](images/lsh_scurve.svg)

**What to look at:** four ways to spend the same 100 MinHash values. Many short bands
($b = 50, r = 2$, blue) flag almost everything above $s \approx 0.15$: high recall, many false
candidates. Few long bands ($b = 5, r = 20$, red) only flag pairs above ~0.9. You pick $(b, r)$
to put the steep part of the curve at your duplicate threshold (open circles: the approximate
threshold, where the probability is about 64%). The black dots are measured
candidate rates for $b = 20, r = 5$ (120 MinHash pairs per point) and follow the orange curve:
0.158 vs 0.186 at $s = 0.4$, 0.617 vs 0.644 at $s = 0.55$, 0.942 vs 0.915 at $s = 0.65$. The
largest gap is at $s = 0.5$: **0.583 measured vs 0.470 predicted**, 2.5 standard errors
($\sqrt{0.47 \cdot 0.53/120} = 0.046$). A single point is that far off with probability 1.3%, so
among 12 points it happens with probability $1 - 0.987^{12} = 0.15$, about one run in seven; the
check (`check_similarity`, 200 pairs per point) keeps every point within 4σ.

**SimHash** (Charikar 2002) is the cosine cousin with an 8-byte fingerprint: each feature
votes ±its weight on each of 64 bits according to its own hash; the fingerprint is the sign of
each total. Each bit differs with probability about $\theta/\pi$ ($\theta$ = angle between feature
vectors): each bit asks on which side of a random plane through the origin a vector lies, and such
a plane separates two arrows that are $\theta$ apart in $\theta/\pi$ of all directions. (The ±1 votes
only behave like evenly spread directions when a page has many features, as real pages do.) So
near-duplicates differ in a few bits; Google used Hamming distance ≤ 3 (case study 13.7). It is 64× smaller than a 128 × 4-byte MinHash.

![MinHash accuracy and SimHash distances](images/similarity.svg)

**What to look at:** left, 250 random set pairs: 236 of the MinHash estimates ($k = 128$) lie in
the ±2σ band $2\sqrt{J(1-J)/k}$, which is 94% (two standard errors promise about 95%). The band is
widest at $J = 0.5$ and closes at 0 and 1: unbiased, with error you dial with $k$. Right, SimHash
distances: near-duplicates (1–5 of 300 words changed) are at most 7 bits apart, 97% within 3;
unrelated documents average 12.6 bits, not 32, because text over the same vocabulary shares common
words (their mean cosine is 0.80, for which the angle rule expects 12.9 bits). Your features
decide what "similar" means: TF-IDF weights or shingles separate topics from stop words.

**When not to use them.** For exact duplicates (a content hash such as SHA-256 is exact and
smaller); for semantic similarity ("same meaning, different words": use embeddings and an
approximate nearest-neighbour index, [`../search_geo/`](../search_geo/)); for very short
texts, where a few shingles make the Jaccard estimate meaningless.

## 11. Quantiles and the rest of the sketch zoo

Quantile sketches ("what is the p99 latency?") live in [`../observability/`](../observability/),
which builds DDSketch from scratch: percentiles can't be averaged across hosts, so you merge
*sketches*; **t-digest** (Dunning) has accurate tails with mergeable centroids; **DDSketch**
(Masson, Rim, Lee, VLDB 2019) guarantees relative error α per quantile; **KLL** (Karnin, Lang,
Liberty 2016) is the optimal rank-error sketch. Also worth recognizing: **theta / KMV
sketches** (keep the k smallest hashes; union, *intersection* and difference with known
error, which HLL can't do), **dyadic Count-Min** (one sketch per prefix length for heavy
subnets or range queries) and **Morris counters** (approximate counting in $\log \log n$ bits).

## 12. Choosing a sketch in an interview

Start from the question, then the error you can tolerate and whether you need deletes or merges:

```mermaid
flowchart TD
    Q["What do you need to know?"] --> M{"Is x in the set?"}
    Q --> F{"How often does x occur?"}
    Q --> T{"Which items are most frequent?"}
    Q --> C{"How many distinct items?"}
    Q --> S{"Which items are similar?"}
    M -- "static set" --> XF["XOR / binary fuse filter"]
    M -- "inserts only" --> BL["Bloom filter"]
    M -- "inserts and deletes" --> CU["Cuckoo filter"]
    F -- "heavy items, mergeable" --> CMS["Count-Min sketch"]
    F -- "unbiased, many distinct items" --> CS["Count sketch"]
    T --> SS["Space-Saving or Misra-Gries<br/>k = 5-10x the K you need"]
    C -- "unions" --> HLL["HyperLogLog"]
    C -- "intersections too" --> TH["Theta sketch"]
    S -- "Jaccard, tunable" --> MH["MinHash + LSH bands"]
    S -- "cosine, 8 bytes" --> SH["SimHash"]
```

**The distributed pattern.** Each ingest shard keeps a sketch per key and time bucket, ships
it (not the raw events) downstream, and queries merge the sketches they need:

```mermaid
flowchart LR
    E1["events shard 1"] --> A1["sketch per minute<br/>HLL, CMS, Space-Saving"]
    E2["events shard 2"] --> A2["sketch per minute"]
    E3["events shard N"] --> A3["sketch per minute"]
    A1 --> ST["sketch store<br/>key and minute to bytes"]
    A2 --> ST
    A3 --> ST
    ST --> RU["rollup job<br/>60 minutes into 1 hour<br/>24 hours into 1 day"]
    RU --> ST
    ST --> QS["query: merge the sketches<br/>for the range and shards asked"]
```

Merge rules you must know: Bloom → bitwise OR (same $m, k$, seed); HLL → register-wise max
(same $p$, hash); Count-Min → cell-wise sum (same $w, d$, seeds; plain update only); Misra-Gries
→ add then subtract the $k$-th largest; A-Res → keep the $k$ largest keys. Max and OR are
idempotent (re-delivering a sketch is harmless); sums are not, so CMS rollups need
exactly-once delivery or deduplication by (shard, minute) ([`../stream_processing/`](../stream_processing/),
[`../messaging/`](../messaging/)).

**Where each appears in the interview designs:**

| Design | Sketch | Why |
|---|---|---|
| [Web crawler](../interviews/09-web-crawler.md) | Bloom filter (seen URLs), SimHash/MinHash (near-dup pages) | 10^10 URLs don't fit in RAM; a false positive skips one page |
| [Ad click aggregator](../interviews/18-ad-click-aggregator.md) | HLL (unique users per ad), CMS + heap / Space-Saving (top ads) | per-minute sketches merge into any window; billing stays exact |
| [Typeahead](../interviews/08-typeahead.md) | Count-Min + heap / Space-Saving over a sliding window | trending without a counter per query |
| [Metrics and monitoring](../interviews/16-metrics-monitoring.md) | HLL for series cardinality, DDSketch/t-digest for latency | mergeable across hosts and time |
| [Search engine](../interviews/22-search-engine.md) | SimHash / MinHash | drop near-duplicates before indexing |
| [Distributed cache](../interviews/25-distributed-cache.md) | Count-Min (TinyLFU admission), Bloom (one-hit-wonder filter) | keep one-off keys out of RAM |
| [Key-value store](../interviews/03-key-value-store.md) | Bloom per SSTable | skip disk reads for absent keys |

**Phrases that score.** "We accept 1% false positives: the cost is one skipped page, and it
saves ~140 GiB of RAM." "Per-minute HLLs merge by max into daily uniques without
reprocessing." "Exact counts stay in the batch pipeline for billing; sketches power the
real-time dashboard."

## 13. Case studies

### 13.1 Google Bigtable, Cassandra, RocksDB: a Bloom filter per SSTable

- **Context:** Bigtable stores each tablet as a memtable plus immutable SSTables; HBase,
  Cassandra, LevelDB and RocksDB inherited the layout ([`../storage_engines/`](../storage_engines/)).
- **Problem:** A read must consult every SSTable that might hold the key; a read for an
  absent row would touch all of them on disk.
- **What they did:** Bigtable lets clients enable a Bloom filter per SSTable; the paper notes
  that a small amount of memory drastically reduces disk seeks and that most lookups for
  non-existent rows or columns no longer touch disk. Cassandra exposes the target FPR per table
  (`bloom_filter_fp_chance`); RocksDB setups commonly use 10 bits per key (~1%). Section 3.
- **Trade-off:** ~1.2 bytes of RAM per key at 1%, rebuilt on every compaction; no help for
  range scans (RocksDB adds prefix filters for those).
- **Lesson for your interviews:** "Point reads for absent keys cost no I/O: each SSTable has
  a Bloom filter, 10 bits per key, 1% wasted reads."
- **Source:** Chang et al., "Bigtable: A Distributed Storage System for Structured Data",
  OSDI 2006; Apache Cassandra and RocksDB documentation.

### 13.2 Akamai: keeping one-hit wonders out of the CDN cache

- **Context:** Akamai's CDN serves a large share of web traffic from edge disk caches.
- **Problem:** Maggs and Sitaraman report that about three-quarters of the objects requested
  at an edge in their measurements were requested only once ("one-hit wonders"); caching them
  wastes disk writes and evicts objects that would have been hit again.
- **What they did:** Cache an object only on its *second* request, using a Bloom filter to
  remember URLs seen once (section 3, and the admission idea of [`../caching/`](../caching/)).
- **Trade-off:** Every object's second request is still a miss; false positives admit a few
  one-hit wonders.
- **Lesson for your interviews:** "Admission matters as much as eviction: a 'seen before?'
  Bloom filter keeps one-off keys out of the cache."
- **Source:** Maggs and Sitaraman, "Algorithmic Nuggets in Content Delivery", ACM SIGCOMM
  Computer Communication Review, 2015.

### 13.3 Redis: HyperLogLog as a 12 KB data type

- **Context:** Redis added `PFADD`, `PFCOUNT` and `PFMERGE` in 2014 for unique visitors,
  searches or IPs per key.
- **Problem:** A Redis set per key costs memory proportional to its cardinality.
- **What they did:** 16,384 six-bit registers (12 KB), standard error 0.81%, stored as an
  ordinary string so it replicates and persists like any key; a sparse encoding while few
  registers are set; `PFCOUNT` on several keys merges them on the fly. Later versions adopted
  Ertl's estimator (`hllSigma`/`hllTau`), i.e. `HyperLogLog::estimate` in section 8.
- **Trade-off:** No membership, no deletes, ±1.6% at 95% confidence; the sparse/dense
  encodings added complexity (memory-safety bugs in the HyperLogLog code were patched in 2019).
- **Lesson for your interviews:** "One HLL per page per day, `PFMERGE` for the week: 12 KB
  each, 0.81% error."
- **Source:** Salvatore Sanfilippo, "Redis new data structure: the HyperLogLog",
  antirez.com, 2014; Redis `PFCOUNT` documentation.

### 13.4 Google: HyperLogLog++ for analytics at scale

- **Context:** Google computes distinct counts over enormous datasets; BigQuery exposes
  `APPROX_COUNT_DISTINCT` and mergeable `HLL_COUNT` sketches based on HLL++.
- **Problem:** The original HLL's 32-bit hash collides near 10^9 items, its mid-range estimate
  is biased (section 8), and small sketches waste memory.
- **What they did:** A 64-bit hash; empirical bias correction (measured bias tables,
  nearest-neighbour interpolation) up to about 5m; a sparse representation with higher
  precision ($p' = 25$) and a compact encoding.
- **Trade-off:** Per-precision bias tables to ship and maintain; Ertl later showed a
  closed-form estimator does as well without them.
- **Lesson for your interviews:** "64-bit hash and a sparse mode: most keys are small, and
  that is where naive HLL is both wrong and wasteful."
- **Source:** Heule, Nunkesser, Hall, "HyperLogLog in Practice: Algorithmic Engineering of a
  State of The Art Cardinality Estimation Algorithm", EDBT 2013.

### 13.5 Caffeine and TinyLFU: a Count-Min sketch as a cache bouncer

- **Context:** Caffeine, a widely used Java cache, evicts with W-TinyLFU ([`../caching/`](../caching/)).
- **Problem:** LRU admits every key, so scans and one-off keys flush the hot set; admission
  needs the recent frequency of keys *not* in the cache, cheaply.
- **What they did:** Caffeine's `FrequencySketch` is a depth-4 Count-Min sketch with 4-bit
  counters (max 15), sized to the cache's maximum entry count; a newcomer is admitted only if
  it looks more frequent than the eviction victim; all counters are halved after a sample of
  updates so history decays. For speed, one key's four counters sit in one 64-byte block (one
  cache line) instead of four independent rows. The TinyLFU *paper* also puts a Bloom-filter
  "doorkeeper" in front so keys seen once never reach the sketch; Caffeine's sketch has no
  doorkeeper. Sections 3 and 6.
- **Trade-off:** Collisions occasionally admit the wrong key; the reset period is a knob;
  the cache-line layout trades some independence between rows for one memory access.
- **Lesson for your interviews:** "Admission frequency comes from a few-bytes-per-entry
  Count-Min sketch, not a counter per key ever seen."
- **Source:** Einziger, Friedman, Manes, "TinyLFU: A Highly Efficient Cache Admission
  Policy", ACM Transactions on Storage, 2017.

### 13.6 AltaVista: MinHash for near-duplicate web pages

- **Context:** AltaVista was one of the largest web search engines of the mid-1990s.
- **Problem:** Many crawled pages were near-copies; pairwise comparison was impossible.
- **What they did:** Shingle each document, estimate resemblance (Jaccard) with min-wise
  hashing sketches, and cluster documents whose sketches agree; "Syntactic Clustering of the
  Web" applied it to a crawl of tens of millions of pages. Section 10, `MinHash`.
- **Trade-off:** A sketch per document and a clustering pass; syntactic similarity only.
- **Lesson for your interviews:** "Shingle, MinHash, LSH bands; compare only candidates."
- **Source:** Broder, "On the resemblance and containment of documents", 1997; Broder,
  Glassman, Manasse, Zweig, "Syntactic Clustering of the Web", WWW 1997.

### 13.7 Google's crawler: SimHash at billions of pages

- **Context:** A crawler must decide whether each new page near-duplicates one of billions.
- **Problem:** MinHash signatures for every page are too large to store and probe.
- **What they did:** One 64-bit SimHash per page; near-duplicates differ in at most 3 bits,
  which the paper finds reasonable for 8 billion pages. To find fingerprints within distance
  3, they cut the 64 bits into blocks and keep copies of the table sorted on different blocks
  first. With 4 blocks, 3 differing bits can spoil at most 3 of them, so at least one block
  matches exactly (the pigeonhole principle). Section 10, `simhash`.
- **Trade-off:** 64 bits capture coarse similarity only; table copies cost memory.
- **Lesson for your interviews:** "8 bytes per page, Hamming ≤ 3, permuted sorted tables."
- **Source:** Manku, Jain, Das Sarma, "Detecting Near-Duplicates for Web Crawling", WWW 2007.

### 13.8 Bitcoin BIP37: a Bloom filter that leaked what it was meant to hide (failure)

- **Context:** BIP37 (2012) let lightweight wallets send full nodes a Bloom filter of their
  addresses; false positives were meant to provide plausible deniability.
- **Problem:** Gervais et al. (2014) showed the filters leak a large part of a wallet's
  addresses, especially when several filters from one wallet are observed; serving filters
  also made full nodes do per-peer work an attacker could abuse.
- **What they did:** Bitcoin Core stopped serving BIP37 filters by default (2019); the
  ecosystem moved to compact block filters (BIP157/158): one filter per block, tested by the
  *client*, so the server learns nothing.
- **Trade-off:** Clients download a filter per block, and whole blocks on a match.
- **Lesson for your interviews:** "A false-positive rate is not a privacy guarantee; don't
  hand a sketch of a user's secrets to the server."
- **Source:** BIP 37 (Hearn, Corallo, 2012); Gervais, Capkun, Karame, Gruber, "On the Privacy
  Provisions of Bloom Filters in Lightweight Bitcoin Clients", ACSAC 2014; BIP 157/158.

## 14. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing a sketch | names Bloom/HLL/CMS correctly | sizes it from the error budget and shows the arithmetic | asks whether approximation is acceptable to the *consumers* (finance, legal, product) and keeps an exact path where it is not |
| Distribution | one sketch on one box | per-shard sketches merged by OR/max/sum | designs the sketch as the unit of storage and exchange: versioned (hash, seed, params), mergeable, idempotent rollups |
| Accuracy | quotes the formula | measures the error on real traffic and alerts on fill ratio | defines an accuracy SLO ("unique counts within 2% at p99") and backfills from exact batch jobs to verify it |
| Cost | "it's small" | compares per-key sketch vs exact sets at the real key distribution | knows when sketches cost *more* (12 KiB per tiny key) and picks sparse modes or tiers |
| Evolution | ships it | plans for growth (scalable filters, resizing) | plans hash/parameter migrations: dual-write old and new sketches, cut over when windows age out |

- **The question behind the question** is usually "can you trade correctness for cost
  deliberately?". Say what the error *means* for the user ("1 in 100 new URLs skipped"), not
  just the number.
- **Sketch parameters are a schema.** Hash function, seed, $p$, $w$, $d$, $m$, $k$ are part of
  the data format; changing any one makes old and new sketches unmergeable. Persist them next
  to the bytes and version them.
- **Know when the sketch loses.** 10^8 keys with a mean of 50 members cost 1.1 TiB as dense
  HLLs vs ~40 GB as exact 64-bit sets: use sparse modes, smaller $p$, or exact sets below a
  threshold. (Take the mean, not the median: a few huge keys can hold most of the members.)
- **Rollups must be idempotent or deduplicated.** OR and max tolerate replays; sums
  (Count-Min) double-count on redelivery. Key rollups by (shard, window) and overwrite.
- **Monitor the sketch itself:** Bloom fill ratio (alert past 50%), HLL vs an exact daily
  batch count on sampled keys. Silent accuracy drift is the failure mode.
- **Privacy is a property of the data, not of the error.** Sketches of user IDs are still
  personal data (case study 13.8); you also can't delete one user from an HLL or CMS, so
  keep retention windows short.

## 15. Practical tips, debugging and common interview mistakes

- **FPR far above the formula:** overfilled filter ($n$ larger than planned: check
  `estimated_count`), correlated positions (`BrokenBloomFilter`, the rotated $h_2$ story in
  section 2), or a weak hash on structured keys. Measure with never-inserted keys.
- **HLL off by 2×–10× on small keys:** you are using the raw estimator without linear
  counting; use Ertl's estimator or HLL++.
- **Two sketches merge into garbage:** different seeds, hash libraries, or parameters.
- **Count-Min "too accurate" in tests, useless in production:** your test stream had few
  distinct items; the error is $\varepsilon N$, so it grows with traffic.
- **Mistakes that sink interview answers:** saying a Bloom filter can have false negatives
  or supports deletes; HLL intersections without the error; Count-Min for the long tail;
  averaging sketch *results* instead of merging sketches; a sketch where a few-MB exact set
  would do; not stating the error rate and what it means for users.

## 16. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] Why can't a Bloom filter have false negatives, and why can it have false positives?
   <details><summary>Answer</summary>

   Adding an item sets its k bits and bits are never cleared, so an added item always finds
   its bits set. A never-added item can find all k bits set by *other* items, with
   probability $(1 - e^{-kn/m})^k$.

   **Follow-up:** A replica of the filter lags the inserts by a few seconds; does "no false
   negatives" survive? — Only for items the replica has seen. A key inserted after its snapshot
   gets a definite "no", a false negative against the real set. Either OR the new bits into
   every replica before the write counts as visible, or tag the filter with the last sequence
   number it covers and bypass it for reads that must see newer writes.

   </details>
2. [Senior] Size a Bloom filter for 1 billion items at 1% FPR.
   <details><summary>Answer</summary>

   $m/n = -\ln 0.01 / (\ln 2)^2 = 9.59$ bits per item: 1.12 GiB, $k = 9.59 \ln 2 \approx 7$.
   At 0.1%: 14.4 bits, 1.67 GiB, $k = 10$.

   **Follow-up:** The forecast is uncertain by 3x: what if 3 billion items arrive? — With
   $k = 7$ and 9.59 bits per *planned* item, $(1 - e^{-7 \cdot 3/9.59})^7 \approx 0.44$: the
   filter is useless, silently. Size for the top of the forecast (3.4 GiB), or use
   time-partitioned or scalable filters (section 4), and alert when the fill ratio passes 50%.

   </details>
3. [Senior] Derive the optimal number of hash functions.
   <details><summary>Answer</summary>

   Minimise $p = (1 - e^{-kn/m})^k$ over $k$. With $u = e^{-kn/m}$, the share of clear bits,
   $\ln p = -\frac{m}{n} \ln u \cdot \ln(1 - u)$. That is symmetric in $u$ and $1 - u$ and has a
   single lowest point, so the optimum is $u = 1/2$ (half the bits set): $k = (m/n)\ln 2$ and $p = 2^{-k} = 0.6185^{m/n}$.
   Measured at 10 bits per item: 0.85–0.93% for k = 6–8, 9.65% for k = 1.

   **Follow-up:** $k^{\ast} = 6.64$ must be an integer; what does rounding cost? — Little for one
   filter: at 9.59 bits per item, $k = 7$ gives 1.004% and $k = 6$ 1.014% instead of 1.000% (the
   optimum is flat). It matters when FPRs are summed as a budget, as in a scalable filter: size
   each sub-filter from the FPR of the integer $k$ (`parameters_meeting`).

   </details>
4. [Staff] How do you get k hash functions cheaply, and when is that trick wrong?
   <details><summary>Answer</summary>

   Kirsch–Mitzenmacher: $g_i = (h_1 + i h_2) \bmod m$ from one 128-bit hash, no asymptotic FPR loss
   for Bloom. Wrong for Count-Min rows: items colliding on $(h_1, h_2) \bmod w$ collide in every
   row (max error 4,434 vs 420 in `cms.cpp`). $h_2$ must be independent of $h_1$ too.

   **Follow-up:** Attackers choose the keys (URLs, user names). What breaks? — With a public,
   unkeyed hash they can precompute keys whose $(h_1, h_2) \bmod m$ hit chosen bits: they fill
   the filter or force false positives on targeted keys. Use a keyed hash (SipHash, keyed
   blake2b) with a secret seed; rotating the seed means rebuilding the filter from the source of
   truth.

   </details>
5. [Staff] Your Bloom filter's FPR is 10× the design value. What do you check?
   <details><summary>Answer</summary>

   The fill ratio / estimated count (overfilled: a 1% filter at 2n is ~16%); whether the k
   positions are really distinct (a loop bug turns k = 7 into k = 1: 9.65% vs 0.88%); hash
   uniformity on real keys; a seed or hash mismatch between writer and reader.

   **Follow-up:** The fill ratio is a healthy 50% but the FPR is still 10x; now what? — The bits
   are fine on average, so suspect the measurement or the readers: a reader using a different
   $k$, seed or hash version than the writer; a "ground truth" of absent keys that is stale
   (they were really inserted); or structured keys colliding under a weak hash. Re-measure on a
   fresh held-out set of known-absent keys and compare reader and writer parameters byte for
   byte.

   </details>
6. [Senior] How do you delete from a Bloom filter?
   <details><summary>Answer</summary>

   Not from a plain one. Use a counting Bloom filter (4× memory; deleting a never-added item
   corrupts it), a cuckoo or quotient filter, or rebuild from the source of truth.

   **Follow-up:** 10^9 items, 0.1% FPR, with deletes: counting Bloom or cuckoo, and how much
   memory? — Counting Bloom: 4 x 14.4 = 57.6 bits per item, 6.7 GiB. Cuckoo with 4-slot buckets:
   about 13.6 bits, 1.6 GiB, two cache lines per lookup. Cuckoo wins, but plan the headroom:
   inserts start failing near 95% load and it cannot grow in place.

   </details>
7. [Senior] Explain partial-key cuckoo hashing and why the cuckoo filter needs it.
   <details><summary>Answer</summary>

   Only fingerprints are stored, so an evicted fingerprint's other bucket must be computable
   without the key: $i_2 = i_1 \oplus h(\text{fp})$ is symmetric. With 4-slot buckets the table
   reaches ~95% load (measured 96.2%) and a lookup reads two buckets.

   **Follow-up:** In production, inserts start failing at 95% load. What do you do? — You cannot
   rehash in place: only fingerprints are stored, not keys. Either chain a second filter (query
   both; their FPRs add), rebuild from the source of truth into a 2x table, or provision for
   $n / 0.9$ up front. Reject the insert loudly after the single victim slot is used; dropping a
   fingerprint silently would create a false negative.

   </details>
8. [Staff] When is a cuckoo filter smaller than a Bloom filter?
   <details><summary>Answer</summary>

   Bloom: $1.44\log_2(1/p)$ bits. Cuckoo: about $(\log_2(1/p) + 3)/0.955$: more at 10% (7.3 vs
   4.8 bits), less at 0.1% (13.6 vs 14.4). The formulas cross at about 0.4%. A fingerprint has a
   whole number of bits, so near the crossing the two take turns, and cuckoo wins for good below
   0.09%. The paper's "below 3%" is for semi-sorted buckets, which save one bit per item
   (section 5).

   **Follow-up:** The set is static: a 10^7-URL blocklist shipped to every client at 0.1%. — Use
   an XOR or binary fuse filter: about $1.13 \log_2(1000) = 11.3$ bits per item, 14 MB, vs 18 MB
   for Bloom and ~17 MB for cuckoo, and three memory reads per query. It cannot take inserts, so
   ship a new filter per release plus a small Bloom delta for urgent additions.

   </details>
9. [Senior] State the Count-Min guarantee and derive w and d.
   <details><summary>Answer</summary>

   $f \le \hat f \le f + \varepsilon N$ with probability $1 - \delta$. A row's expected collision
   mass is $\le N/w$; Markov gives $P(\text{error} > eN/w) \le 1/e$; with $w = e/\varepsilon$, all
   $d$ independent rows exceed $\varepsilon N$ with probability $\le e^{-d}$, so
   $d = \ln(1/\delta)$.

   **Follow-up:** Traffic doubles every month but the sketch size is fixed; what happens to the
   guarantee? — $\varepsilon N$ is absolute, so the error per item doubles with $N$ while light
   items' counts do not. Bound $N$ per sketch with time windows (a ring of per-minute sketches)
   or grow $w$ with the forecast; relative accuracy on the heavy items, which is what Count-Min
   is for, holds.

   </details>
10. [Staff] Why the minimum over rows, and what is conservative update?
    <details><summary>Answer</summary>

    Every row overestimates, so the least-polluted row is closest. Conservative update raises
    counters only to $\min + c$: never an underestimate, never worse, here 1.7–2.3× lower error,
    but not exactly mergeable by addition.

    **Follow-up:** Why can't two conservative-update sketches be merged by adding them? — The
    sum still never underestimates (every one of $x$'s counters is at least its true count in
    each part), but it is not the CU sketch of the combined stream and loses CU's extra
    accuracy: its error is up to the sum of both parts' errors. Keep plain CMS on the merge path
    and use CU only where the sketch is never merged.

    </details>
11. [Staff] Count-Min vs Count sketch?
    <details><summary>Answer</summary>

    CMS: one-sided, error $\varepsilon \lVert f \rVert_1$, mergeable by sum. Count sketch: random
    signs, median, unbiased, error $\propto \lVert f \rVert_2$ (much smaller than
    $\lVert f \rVert_1 = N$ when there are many items and none dominates). At $w = 272$: mean
    error 154 vs 37, but max error 565 vs 896.

    **Follow-up:** The Count sketch returned -12 for an item; is it broken? — No: it is
    unbiased, so its error is two-sided and light items can go negative. Clamp at 0 for display
    (which adds a small upward bias), and never use it where an underestimate is unsafe, such as
    rate limiting or quota enforcement: use Count-Min there.

    </details>
12. [Senior] Find every item that appears in more than 1% of a stream, in one pass.
    <details><summary>Answer</summary>

    Misra-Gries with 99 counters or Space-Saving with 100: every item above $N/k$ is in the
    summary, counts within $N/k$. False positives are possible, so recount candidates
    exactly if needed.

    **Follow-up:** Now "in the last 5 minutes, sliding by minute, across 20 servers". — Each
    server keeps one Misra-Gries summary per minute; a query merges the 5 x 20 = 100 summaries
    (add counters, subtract the $k$-th largest, keep the positive ones). The bound stays $N/k$
    for the window's total $N$, and expiring a minute is dropping its summaries.

    </details>
13. [Staff] Why is Space-Saving's error at most N/k?
    <details><summary>Answer</summary>

    Its $k$ counters always sum to $N$, so the minimum is at most $N/k$, and an item's
    overestimate is at most the minimum it inherited when it replaced another item.

    **Follow-up:** Does the bound survive merging Space-Saving summaries from 50 servers? — Not
    with "add the counts and keep the top $k$": items evicted on some servers lose mass that is
    not accounted for. Agarwal et al. (2012) show Space-Saving and Misra-Gries are isomorphic
    (subtract the minimum count), so convert to MG form and use the MG merge, which keeps the
    error within $N/k$ of the combined stream.

    </details>
14. [Principal] Top 100 trending hashtags per minute across 50 ingest servers?
    <details><summary>Answer</summary>

    Per server and minute, Space-Saving (or CMS + heap) with a few thousand counters; merge
    centrally; define "trending" as growth against a baseline window, not raw volume;
    recount the final candidates exactly if the numbers are shown to users.

    **Follow-up:** One celebrity hashtag carries 40% of all events and is routed to one ingest
    server. — The sketch is fine; the routing is wrong. Sketches merge, so shard ingest by event
    (round robin), pre-aggregate locally, and merge per minute; never shard by hashtag.
    Normalize "trending" by the baseline so the celebrity tag does not hold the list forever,
    and cap any single tag's share of the list if product agrees.

    </details>
15. [Senior] Explain HyperLogLog in one minute.
    <details><summary>Answer</summary>

    Hash each item; $p$ bits choose one of $m = 2^p$ registers, which keeps the max position of
    the first 1-bit in the rest. Value $r$ suggests about $2^r$ items in that substream; the
    estimate is $\alpha_m m^2 / \sum 2^{-M_j}$ (harmonic mean), error $1.04/\sqrt{m}$; duplicates
    change nothing.

    **Follow-up:** Why must the hash be 64-bit at 10^9 items? — With 32 bits, $10^9$ items map to
    only about $2^{32}(1 - e^{-10^9/2^{32}}) = 0.89 \times 10^9$ distinct hash values (the balls
    in bins of section 8: this is the number of non-empty bins), an 11% undercount no estimator
    can fix, and $\rho$ saturates at $32 - p$. HLL++ moved to a 64-bit hash for exactly this
    reason (case study 13.4).

    </details>
16. [Senior] Why a harmonic mean in HLL?
    <details><summary>Answer</summary>

    Register values have a heavy upper tail: one register of 20 adds $2^{20}$ to an arithmetic
    mean, $2^{-20}$ to the harmonic sum. Measured relative std: 106.4% vs 3.5% ($m = 1{,}024$).

    **Follow-up:** Why not the median, or drop the largest registers? — Both tame the tail too.
    LogLog's geometric mean gives $1.30/\sqrt{m}$; SuperLogLog (also Durand & Flajolet 2003)
    drops the largest 30% of registers for about $1.05/\sqrt{m}$; the harmonic mean gets
    $1.04/\sqrt{m}$ with a closed-form analysis and no tuning knob.

    </details>
17. [Senior] How much memory for 1% error in HLL? For 0.1%?
    <details><summary>Answer</summary>

    $1.04/\sqrt{m} \le 0.01$ needs $m \ge 10{,}816$: $p = 14$, 12 KiB (0.81%). 0.1% needs
    $m \ge 1.08 \times 10^6$: $p = 21$, about 1.5 MiB. Error halves per 4× memory.

    **Follow-up:** You need 1% error per page for 10^8 pages; how much memory? — Dense:
    $10^8 \times 12$ KiB = 1.1 TiB. But most pages have few visitors: sparse encoding costs a
    few bytes per non-zero register, and exact sets are cheaper below ~1,000 members, so a
    tiered layout (exact, then sparse, then dense) costs a small fraction of that; measure the
    per-key cardinality distribution before sizing.

    </details>
18. [Staff] What goes wrong with HLL at small cardinalities and how is it fixed?
    <details><summary>Answer</summary>

    Most registers are 0 and the raw estimate is far too high (+118,124% at n = 10). Linear
    counting fixes small n; the classic switch at 2.5m leaves a bias bump (+1.77% at 2.6m);
    HLL++ uses bias tables; Ertl's estimator needs neither (−0.16% there).

    **Follow-up:** After a library upgrade the daily-uniques graph steps up 2% overnight. Why? —
    The estimator, hash or seed changed (for example classic to Ertl, or a new hash that makes
    old and new registers incomparable). Sketch parameters and estimator are part of the data
    schema: version them, recompute history from stored registers with the new estimator if only
    the estimator changed, and dual-write through a full window if the hash changed.

    </details>
19. [Staff] Daily unique users from per-minute HLLs? Monthly per country?
    <details><summary>Answer</summary>

    Register-wise max of the 1,440 minute sketches is exactly the day's sketch; keep
    (country, day) sketches and merge 30 for the month. Counts can't do this: uniques
    are not additive.

    **Follow-up:** Now "unique users in the last 7 days, sliding, updated every minute". — Max
    is not invertible, so you cannot subtract the expired minute. Keep a hierarchy of aligned
    day, hour and minute sketches and cover the window with the fewest blocks. The window has 6
    whole days and two partial ones at its edges, which add up to one day. If it ends at 14:25,
    the right edge needs 14 hours and 25 minutes, and the left edge the other 9 hours and 35
    minutes: 23 hour and 60 minute sketches together. So a query merges 6 + 23 + 60 =
    **89 sketches** instead of 10,080. Or use a sliding HLL that stores timestamps per
    register value (Chabchoub & Hébrail 2010).

    </details>
20. [Staff] Users who visited both page A and page B, from HLLs: reliable?
    <details><summary>Answer</summary>

    $|A| + |B| - |A \cup B|$ inherits absolute errors of ~0.81% of the big sets, so small
    overlaps get huge relative errors (−2.4% measured for a 20% overlap, far worse for 1%).
    Use MinHash or theta sketches for intersections.

    **Follow-up:** Product insists on 10% relative error for a 1% overlap. How big a theta
    sketch? — A KMV/theta sketch estimates the overlap as $\hat J \cdot |A \cup B|$. About $J k$ of
    its $k$ hashes fall in the overlap, and a count of that size is off by about its square root,
    so the relative error is about $1/\sqrt{J k}$; $J = 0.01$ and 10% need
    $k \approx 1/(0.01 \times 0.01) = 10^4$ hashes, ~80 KB per set. Say so, and ask whether a 1%
    overlap really needs 10%.

    </details>
21. [Senior] Prove that reservoir sampling is uniform.
    <details><summary>Answer</summary>

    Induction. At $i = k$ every item is in: $k/k = 1$. If each of $i$ items is kept with
    probability $k/i$, item $i+1$ enters with probability $k/(i+1)$ and evicts a given item with
    probability $\frac{k}{i+1}\cdot\frac{1}{k} = \frac{1}{i+1}$. So a kept item survives with
    probability $\frac{i}{i+1}$ and is still there with probability
    $\frac{k}{i}\cdot\frac{i}{i+1} = \frac{k}{i+1}$.

    **Follow-up:** The stream is sharded over 100 machines with very different volumes. — Give
    every item a uniform random key and keep the $k$ largest keys per shard (A-Res with
    $w = 1$); the $k$ largest keys of the union of the 100 shard samples are an exactly uniform
    sample of the whole stream. Picking $k$ at random from equal-sized shard reservoirs
    over-represents the small shards.

    </details>
22. [Senior] Why does MinHash estimate Jaccard, and how accurately?
    <details><summary>Answer</summary>

    The minimum of $A \cup B$ under a random hash is equally likely to be any element; the
    minima agree exactly when it lies in $A \cap B$: probability $J$. With $k$ hashes the
    standard error is $\sqrt{J(1-J)/k}$: ±0.044 at $J = 0.5$, $k = 128$.

    **Follow-up:** Does it work for 10-word documents (tweets)? — Badly with 4-word shingles: a
    10-word text has 7 shingles, and one changed middle word removes 4 of them, so a
    near-duplicate has $J = 3/11 = 0.27$. Use character shingles or shorter windows, or
    embeddings for short text; the estimate's variance is also large with so few shingles.

    </details>
23. [Staff] LSH parameters to find pairs with Jaccard ≥ 0.8 from 100 MinHashes?
    <details><summary>Answer</summary>

    Put the threshold $(1/b)^{1/r}$ below 0.8: $b = 10, r = 10$ (threshold 0.79) catches a
    0.8-pair only with probability 0.68; $b = 20, r = 5$ (threshold 0.55) catches it with
    probability ≈ 1.00 at the cost of more candidates, which an exact check filters.

    **Follow-up:** Recall must be >= 99% at J = 0.8 and candidates <= 5% at J = 0.5, with 200
    hashes. — Not feasible with banding alone: $b = 25, r = 8$ (200 hashes) gives 99.0% at 0.8
    but 9.3% at 0.5; meeting both needs $b = 41, r = 10$ (410 hashes: 99.05% and 3.9%). Either
    buy more hashes or accept more candidates and filter them with the exact Jaccard.

    </details>
24. [Principal] Dedupe for a crawler fetching 1 billion URLs a day; what changes at 10×?
    <details><summary>Answer</summary>

    Normalized URLs into a Bloom filter partitioned by URL hash across frontier servers
    (1.1 GiB per billion URLs at 1%); a false positive skips one page. SimHash with
    Hamming ≤ 3 for near-duplicate content. At 10×: more shards, time-partitioned or
    scalable filters, and the exact URL store stays the source of truth.

    **Follow-up:** A false positive skips a URL forever. How much of the web do you miss, and
    how do you bound it? — 1% of genuinely new URLs, permanently, and biased toward nothing in
    particular. Rebuild time-partitioned filters with a new seed each cycle so a skipped URL is
    retested (two cycles in a row: 0.01%), and let high-value URLs (sitemaps, high-PageRank
    hosts) bypass the filter and check the exact store.

    </details>
25. [Principal] Product wants real-time unique-user counts; finance wants to bill advertisers on them.
    <details><summary>Answer</summary>

    Two paths: real-time HLLs (per-minute, merged, ±0.81%) for dashboards, and an exact batch
    distinct count over the deduplicated event log for billing, reconciled daily. Money
    needs exactness and auditability, and a sketch can't be audited or have a user deleted.

    **Follow-up:** Finance sees the dashboard and the invoice differ by 0.9%. Your answer and
    process? — Expected: the HLL's standard error is 0.81%, ±1.6% at 95%. Label the dashboard
    "estimated ±1.6%", reconcile daily against the exact batch count, and alert when the gap
    exceeds 3 sigma (~2.4%), because then it is a pipeline bug (dropped or double-counted
    events), not sketch error.

    </details>

## 17. Exercises

1. **Break it (Bloom):** in `BloomFilter::add` only, change `nth_position(h, i, m)` to
   `nth_position(h, 1, m)`, so that every round sets the same bit. Predict which check fails
   first, the FPR one or the false-negative one, then run `./run probabilistic/probabilistic_check`.
   <details><summary>Observed</summary>

   Four lines fail, in this order:
   - `no false negatives over 15,000 inserted keys` (14,983 missing): `add` now sets one bit
     per key while `might_contain` still probes k different bits, so almost every inserted key
     finds a clear bit. The false-negative line fails first, and hardest.
   - `measured FPR within 4 sigma of (1 - e^(-kn/m))^k` (0.032% vs 5.027%; 0.000% vs 1.004%;
     0.000% vs 0.100%): the FPR is *too low*, because only ~n of the m bits are set. A check
     that only bounded the FPR from above would have passed.
   - `union by OR == filter built from the union; fill ratio estimates n` (estimate 600 for
     3,000): the OR still matches, but `estimated_count` inverts the fill ratio assuming k bits
     per key, so it undercounts by ~k.
   - `scalable Bloom: ...` (FPR 0.000%): its sub-filters are `BloomFilter`s, so it inherits the
     false negatives.

   The negative control (`BrokenBloomFilter`) still passes: it has its own `add`.

   </details>
2. **Break it (HLL):** in `HyperLogLog::add_hash`, compute `rho` from the whole hash,
   `q - std::bit_width(h) + 1`, instead of from the low $q$ bits. Only one check line catches
   it: which one, and why do the accuracy, merge and bias checks all still pass?
   <details><summary>Observed</summary>

   Only `add_ints fast path == add; sparse mode == dense, then densifies` fails. `h` has ~64
   significant bits and $q = 64 - p$, so `rho` is ≤ 0 for almost every item. Only items whose
   first $p$ bits are all 0 still count, and they all go to register 0: a sketch built with `add`
   stays almost empty. But every accuracy, merge and bias
   check builds its sketches with `add_ints`, which inlines its own (correct) `rho`. Lesson:
   when you keep a fast path next to a slow one, the equivalence check is the *only* thing
   guarding the path the other checks don't exercise; never delete it as redundant.

   </details>
3. **Break it (Space-Saving):** in `SpaceSaving::update`, make the newcomer start fresh: add
   `m = 0;` right after `counters.erase(victim);`, so it enters with count 1 and error 0 instead
   of inheriting the victim's count. Which bound in `check_heavy_hitters` fails?
   <details><summary>Observed</summary>

   All three stream lines fail (`zipf: ...`, `uniform: ...`, `adversarial: ...`, each printing
   `SS min_count 1`); the Misra-Gries merge line still passes. The broken part is
   `count - err <= f <= count`: monitored items are now *under*estimated (23 of 50 monitored
   items on Zipf, by up to 107; 26 of 50 on uniform, by up to 97), and 2,415 unmonitored Zipf
   items have true counts above `min_count` = 1, breaking "an evicted item's count is at most
   the minimum". Recall survived (all 6 heavy Zipf items still found) only because they are
   very heavy: inheriting `m` is what makes Space-Saving an *over*estimate with error ≤ N/k.

   </details>
4. **Extend:** implement a *blocked* Bloom filter (all k bits in one 512-bit block) and add a
   check comparing its measured FPR to the standard filter at 8, 10 and 12 bits per item.
   Success criteria: the standard filter stays within 4σ of the formula, and the blocked one is
   measurably worse, more so as bits per item grow. Reference (n = 20,000, 100,000 queries,
   block chosen by $h_1$, in-block positions by double hashing on $h_2$): standard 2.09%,
   0.82%, 0.30%; blocked 2.59%, 1.09%, 0.59% (1.2x, 1.3x, 2x). Yours should be within ±20%.
5. **Extend:** add a sliding-window Count-Min (a ring of 60 per-minute sketches) and a check
   that the window sum equals a sketch of the last 60 minutes of events exactly.
   Success criteria: table equality (not approximate) after 1,000 random event times spanning
   3 hours; a query costs O(1) by keeping a running sum and subtracting the expiring minute
   (Count-Min is invertible, unlike HLL: say why in a comment); memory is 61 sketches.
6. **Extend:** implement a KMV / theta sketch (keep the $k$ smallest hashes) with union and
   intersection, and compare its intersection error with HLL inclusion-exclusion for overlaps
   of 1%, 10% and 50%.
   Success criteria: theta's error tracks $1/\sqrt{Jk}$ ($J$ = overlap / union). Reference
   ($|A| = |B| = 10^5$, theta $k = 4{,}096$, HLL $p = 12$, RMS over 8 trials): theta 16.8%,
   4.3%, 2.3% vs HLL 119%, 10.4%, 2.9%. The 1% row is the point: HLL's error exceeds the
   answer.
7. **Extend:** add HLL++-style sparse precision ($p' = 25$ while sparse) and measure the error for
   $n \le 1{,}000$ against the current sparse mode. Success criteria: linear counting on
   $m' = 2^{25}$ predicts a relative error of $\sqrt{m'(e^{t} - t - 1)}/n = 0.00012$ (0.012%) at
   $n = 1{,}000$, with $t = n/m'$ (the formula of Whang, Vander-Zanden and Taylor, "A Linear-Time
   Probabilistic Counting Algorithm for Database Applications", 1990), against 0.56% on
   $m = 2^{14}$; your measured RMS over 50 seeds should be within 2x of each, and the sketch must
   still convert to the dense $p = 14$ registers exactly (check: equal to a dense-only build).
8. **Extend:** implement the Manku et al. permuted-table index for 64-bit SimHashes and a
   check that it returns exactly the fingerprints within Hamming distance 3 of a query
   (brute force as reference).
   Success criteria: with 4 tables keyed on the four 16-bit blocks (pigeonhole: 3 differing
   bits leave one block intact), results equal brute force on 1,000 queries over $10^5$
   random fingerprints with planted neighbours, and the mean candidates examined per query is
   near $4 \cdot 10^5 / 2^{16} \approx 6$ (vs $10^5$ for brute force).
9. **Extend:** a cuckoo filter with semi-sorted buckets or a resize-by-rebuild path, with a
   check that no inserted key is lost across a resize.
   Success criteria: semi-sorting stores the same fingerprints in one bit less per item
   (12.41 → ~11.4 bits per item at $f = 12$, 96.7% load) or halves the FPR at equal space
   (0.19% → ~0.09%, as the paper reports); a rebuild into 2x the buckets from the source of
   truth loses 0 keys and lands at ~48% load.
10. **Design:** write a one-page design doc (use the templates in [`../principal/`](../principal/))
    for "unique viewers per video per day for 10^9 videos", with sketch choice, memory, merge
    path, accuracy SLO and the exact fallback.
    Success criteria:
    - Memory arithmetic shown both ways and a tiered layout (exact set → sparse → dense) sized
      from a stated per-video distribution. Reference: dense HLLs ($p = 14$, 12 KiB) for all
      $10^9$ videos are 12.3 TB (11.2 TiB) per day. If 90% of videos get ~3 viewers (exact
      8-byte hashes: 21.6 GB), 9.9% get ~100 (sparse, ~4 bytes per register: 39.6 GB) and
      0.1% go dense (12.3 GB), the day costs **~74 GB, ~170x less**. Your layout should land
      within ±50% of this for the same distribution.
    - An accuracy SLO with numbers (e.g. "within 2% at p99 for videos with ≥ 1,000 views") and
      how you verify it (exact batch counts on a sampled set of videos).
    - The merge path is idempotent (register-wise max) and late events are handled.
    - Storage cost in \$/month with the arithmetic. Reference at \$0.023/GB-month, 90 days
      retained: 74 GB × 90 = 6.6 TB ≈ **\$150/month** tiered vs ~1.1 PB ≈ **\$25k/month** dense.
    - Names the trade-off you accept (no per-user deletion from an HLL) and the exact fallback
      for anything billed.
11. **Design:** for [`../interviews/18-ad-click-aggregator.md`](../interviews/18-ad-click-aggregator.md),
    specify where each sketch lives, how rollups stay idempotent and how billing reconciles.
    Success criteria:
    - Every sketch is placed (ingest, rollup, serving) with its parameters ($p$, $w \times d$,
      $k$) and memory per key and window. Reference: a dense $p = 14$ HLL per ad per minute is
      12 KiB × 10^6 ads × 1,440 = **17.7 TB/day**, so keep minute sketches only for the active
      window (or sparse) and roll up to hours; a Count-Min for top ads at $\varepsilon = 10^{-4}$,
      $\delta = 10^{-3}$ is $w = 27{,}183$, $d = 7$: ~760 KB at 4-byte counters per window.
    - Rollups are keyed by (shard, window) and overwrite; the doc says why sums (Count-Min) need
      this and maxes (HLL) do not.
    - Billing comes from the exact pipeline, with a daily reconciliation threshold derived from
      the sketch's standard error (reference for $p = 14$: σ = 0.81%, alert beyond 3σ ≈ 2.4%).
    - A hash/seed/parameter migration plan (dual-write through one full window) and its rollback.
    - Scores ≥ 3 on each signal of [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).

## 18. Resources

- Burton H. Bloom, "Space/Time Trade-offs in Hash Coding with Allowable Errors", CACM, 1970.
- Broder & Mitzenmacher, "Network Applications of Bloom Filters: A Survey", Internet
  Mathematics, 2004.
- Kirsch & Mitzenmacher, "Less Hashing, Same Performance: Building a Better Bloom Filter",
  ESA 2006.
- Almeida, Baquero, Preguiça, Hutchison, "Scalable Bloom Filters", Information Processing
  Letters, 2007.
- Bose et al., "On the false-positive rate of Bloom filters", Information Processing Letters,
  2008 (the classic formula is a lower bound for $k \ge 2$).
- Fan, Andersen, Kaminsky, Mitzenmacher, "Cuckoo Filter: Practically Better Than Bloom",
  CoNEXT 2014.
- Graf & Lemire, "Xor Filters: Faster and Smaller Than Bloom and Cuckoo Filters", ACM JEA
  2020 ([arXiv:1912.08258](https://arxiv.org/abs/1912.08258)).
- Cormode & Muthukrishnan, "An Improved Data Stream Summary: The Count-Min Sketch and its
  Applications", Journal of Algorithms, 2005.
- Charikar, Chen, Farach-Colton, "Finding Frequent Items in Data Streams", ICALP 2002.
- Misra & Gries, "Finding Repeated Elements", Science of Computer Programming, 1982;
  Metwally, Agrawal, El Abbadi, "Efficient Computation of Frequent and Top-k Elements in Data
  Streams", ICDT 2005; Agarwal et al., "Mergeable Summaries", PODS 2012.
- Flajolet, Fusy, Gandouet, Meunier, "HyperLogLog: the analysis of a near-optimal
  cardinality estimation algorithm", AofA 2007.
- Heule, Nunkesser, Hall, "HyperLogLog in Practice", EDBT 2013.
- Otmar Ertl, "New cardinality estimation algorithms for HyperLogLog sketches", 2017
  ([arXiv:1702.01284](https://arxiv.org/abs/1702.01284)).
- Vitter, "Random Sampling with a Reservoir", ACM TOMS, 1985; Efraimidis & Spirakis,
  "Weighted random sampling with a reservoir", Information Processing Letters, 2006.
- Broder, "On the resemblance and containment of documents", 1997; Charikar, "Similarity
  Estimation Techniques from Rounding Algorithms", STOC 2002; Manku, Jain, Das Sarma,
  "Detecting Near-Duplicates for Web Crawling", WWW 2007.
- Leskovec, Rajaraman, Ullman, *Mining of Massive Datasets*, chapters 3 (LSH) and 4
  (streams), free at [mmds.org](http://www.mmds.org/).
- Apache DataSketches documentation (theta, HLL, KLL, frequent items):
  [datasketches.apache.org](https://datasketches.apache.org/).

