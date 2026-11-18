"""
Inverted index from scratch: the data structure behind Lucene, Elasticsearch and the
original Google index.

Builds, line by line:
  - tokenize(): lowercase, split on non-letters, drop stop words, a tiny suffix stemmer
  - InvertedIndex: term -> postings (sorted doc ids + positions), document lengths
  - delta (gap) + varint compression of postings, and how many bytes it saves
  - intersections: linear merge, skip pointers, galloping; boolean must/should/must_not
  - phrase queries with positions
  - BM25 ranking, top-k with a size-k min-heap, and WAND early termination
  - SegmentedIndex: an in-memory buffer made searchable by refresh() (near-real-time),
    immutable segments, tombstone deletes, updates = delete + add, and a merge policy

Key idea: invert the document -> words map once at write time, so a query touches only the
postings of its few terms instead of scanning every document. Everything else (compression,
skips, WAND, segments) exists to make those postings smaller, faster to walk, or cheap to
update.

Run:
    python search_geo/inverted_index.py
"""
from __future__ import annotations

import bisect
import heapq
import math
import random
import re
from typing import Dict, Iterable, List, Optional, Sequence, Set, Tuple

K1 = 1.2
B = 0.75

STOP_WORDS = frozenset(
    "a an and are as at be by for from has in is it its of on or that the to was were will "
    "with this these those than then".split())

SAMPLE_DOCS = [
    "A load balancer spreads requests across many servers",
    "Consistent hashing maps keys to servers on a ring",
    "The cache stores hot keys in memory to cut database load",
    "Replication copies data to several servers for durability",
    "A search engine builds an inverted index of every term",
    "The inverted index maps each term to the documents that contain it",
    "Geohash encodes latitude and longitude into a short string",
    "A quadtree splits dense map regions into smaller cells",
    "Drivers send their location every few seconds to the dispatch service",
    "Ranking orders matching documents by relevance with BM25",
    "Typeahead suggests completions for a prefix as the user types",
    "Sharding the index by document lets every shard answer every query",
    "The load balancer checks server health and removes failed servers",
    "Caching search results cuts query latency for popular queries",
]

_SUFFIXES = ("ations", "ation", "ings", "ing", "ers", "er", "ies", "ed", "ly", "s")


def stem(word: str) -> str:
    """A deliberately tiny suffix stripper (real engines use Porter/Snowball or lemmatizers).
    Keeps at least 3 letters so 'is' or 'bus' are not mangled."""
    for suf in _SUFFIXES:
        if word.endswith(suf) and len(word) - len(suf) >= 3:
            word = word[: -len(suf)]
            return word + "y" if suf == "ies" else word
    return word


def tokenize(text: str) -> List[str]:
    """Analyzer: lowercase -> split on non-alphanumerics -> drop stop words -> stem.
    The SAME analyzer must run at index time and at query time, or terms never match."""
    words = re.findall(r"[a-z0-9]+", text.lower())
    return [stem(w) for w in words if w not in STOP_WORDS]


# ----------------------------------------------------------------------------- compression

def varint_encode(n: int, out: bytearray) -> None:
    """LEB128: 7 data bits per byte, high bit = 'more bytes follow'. Small numbers -> 1 byte."""
    while n >= 0x80:
        out.append((n & 0x7F) | 0x80)
        n >>= 7
    out.append(n)


def varint_decode(buf: bytes, pos: int) -> Tuple[int, int]:
    n, shift = 0, 0
    while True:
        byte = buf[pos]
        pos += 1
        n |= (byte & 0x7F) << shift
        if byte < 0x80:
            return n, pos
        shift += 7


def encode_postings(docs: Sequence[int], positions: Sequence[Sequence[int]]) -> bytes:
    """[count] then per doc: [doc gap][tf][position gaps...]. Gaps are small for frequent
    terms, so most numbers fit in one byte instead of four."""
    out = bytearray()
    varint_encode(len(docs), out)
    prev_doc = 0
    for doc, pos_list in zip(docs, positions):
        varint_encode(doc - prev_doc, out)
        prev_doc = doc
        varint_encode(len(pos_list), out)
        prev_pos = 0
        for p in pos_list:
            varint_encode(p - prev_pos, out)
            prev_pos = p
    return bytes(out)


def decode_postings(buf: bytes) -> Tuple[List[int], List[List[int]]]:
    count, pos = varint_decode(buf, 0)
    docs, positions, doc = [], [], 0
    for _ in range(count):
        gap, pos = varint_decode(buf, pos)
        doc += gap
        tf, pos = varint_decode(buf, pos)
        plist, p = [], 0
        for _ in range(tf):
            g, pos = varint_decode(buf, pos)
            p += g
            plist.append(p)
        docs.append(doc)
        positions.append(plist)
    return docs, positions


def raw_postings_bytes(docs: Sequence[int], positions: Sequence[Sequence[int]]) -> int:
    """Uncompressed baseline: 4-byte count, then 4-byte doc id + 4-byte tf + 4 per position."""
    return 4 + sum(8 + 4 * len(p) for p in positions)


def doc_id_bytes(docs: Sequence[int]) -> int:
    """Size of the doc-id part alone after delta + varint coding."""
    buf, prev = bytearray(), 0
    for d in docs:
        varint_encode(d - prev, buf)
        prev = d
    return len(buf)


def block_packed_bytes(docs: Sequence[int], block: int = 128) -> int:
    """Frame-of-reference bit packing (the idea behind Lucene's 128-doc blocks and PForDelta):
    store each block of gaps with the bit width of its largest gap, plus one byte for that
    width. Gaps of 1-3 cost 1-2 bits instead of varint's 8-bit minimum."""
    gaps, prev = [], 0
    for d in docs:
        gaps.append(d - prev)
        prev = d
    total = 0
    for i in range(0, len(gaps), block):
        chunk = gaps[i:i + block]
        width = max(g.bit_length() for g in chunk)
        total += 1 + (len(chunk) * width + 7) // 8
    return total


# ----------------------------------------------------------------------------- intersections

def intersect_linear(a: Sequence[int], b: Sequence[int]) -> Tuple[List[int], int]:
    """Two-pointer merge: O(|a| + |b|) comparisons."""
    i = j = steps = 0
    out = []
    while i < len(a) and j < len(b):
        steps += 1
        if a[i] == b[j]:
            out.append(a[i])
            i += 1
            j += 1
        elif a[i] < b[j]:
            i += 1
        else:
            j += 1
    return out, steps


def intersect_skips(a: Sequence[int], b: Sequence[int]) -> Tuple[List[int], int]:
    """Merge with skip pointers every sqrt(n) entries: when one side is behind, jump a whole
    block if the block's last element is still too small (the classic textbook skip list)."""
    sa, sb = max(1, int(math.sqrt(len(a)))), max(1, int(math.sqrt(len(b))))
    i = j = steps = 0
    out = []
    while i < len(a) and j < len(b):
        steps += 1
        if a[i] == b[j]:
            out.append(a[i])
            i += 1
            j += 1
        elif a[i] < b[j]:
            while i + sa < len(a) and a[i + sa] <= b[j]:
                i += sa
                steps += 1
            if a[i] < b[j]:
                i += 1
        else:
            while j + sb < len(b) and b[j + sb] <= a[i]:
                j += sb
                steps += 1
            if b[j] < a[i]:
                j += 1
    return out, steps


def intersect_gallop(a: Sequence[int], b: Sequence[int]) -> Tuple[List[int], int]:
    """For each element of the shorter list, exponential then binary search in the longer one:
    O(m log(n/m)), the winner when one list is much shorter (a rare term AND a common one)."""
    if len(a) > len(b):
        a, b = b, a
    out, lo, steps = [], 0, 0
    for x in a:
        bound = 1
        while lo + bound < len(b) and b[lo + bound] < x:
            bound *= 2
            steps += 1
        hi = min(lo + bound + 1, len(b))
        lo = bisect.bisect_left(b, x, lo, hi)
        steps += max(1, int(math.log2(hi - lo + 1)))
        if lo == len(b):
            break
        if b[lo] == x:
            out.append(x)
    return out, steps


# ----------------------------------------------------------------------------- BM25

class Stats:
    """Collection statistics BM25 needs: N, average document length, df per query term.
    A shard or segment can score with its own (local) stats or with global ones."""

    def __init__(self, n_docs: int, total_len: int, df: Dict[str, int]):
        self.n_docs, self.total_len, self.df = n_docs, total_len, df

    @property
    def avgdl(self) -> float:
        return self.total_len / self.n_docs if self.n_docs else 0.0


def bm25_idf(df: int, n_docs: int) -> float:
    """Lucene's BM25 idf: log(1 + (N - df + 0.5) / (df + 0.5)); always positive."""
    return math.log(1.0 + (n_docs - df + 0.5) / (df + 0.5))


def bm25_term(tf: int, df: int, dl: int, avgdl: float, n_docs: int,
              k1: float = K1, b: float = B) -> float:
    """One term's contribution. tf saturates at idf * (k1 + 1); long documents are
    penalised by the length norm k1 * (1 - b + b * dl / avgdl)."""
    norm = k1 * (1.0 - b + b * dl / avgdl)
    return bm25_idf(df, n_docs) * tf * (k1 + 1.0) / (tf + norm)


def tfidf_term(tf: int, df: int, n_docs: int) -> float:
    """Classic TF-IDF (raw tf, no saturation, no length norm), for comparison."""
    return tf * math.log(n_docs / df)


def _push_top_k(heap: list, k: int, score: float, doc: int) -> None:
    """Keep the k best by (score desc, doc asc) in a min-heap keyed (score, -doc)."""
    item = (score, -doc)
    if len(heap) < k:
        heapq.heappush(heap, item)
    elif item > heap[0]:
        heapq.heapreplace(heap, item)


def _heap_to_list(heap: list) -> List[Tuple[int, float]]:
    return [(-neg_doc, s) for s, neg_doc in sorted(heap, key=lambda x: (-x[0], -x[1]))]


def _unique(terms: Iterable[str]) -> List[str]:
    seen, out = set(), []
    for t in terms:
        if t not in seen:
            seen.add(t)
            out.append(t)
    return out


# ----------------------------------------------------------------------------- the index

class InvertedIndex:
    """term -> sorted doc ids, and for each (term, doc) the positions of the term.
    Doc ids must be added in increasing order (as in a Lucene segment: ids are dense and
    assigned at write time), so postings stay sorted by construction."""

    def __init__(self):
        self.postings: Dict[str, List[int]] = {}
        self.positions: Dict[str, List[List[int]]] = {}
        self.doc_len: Dict[int, int] = {}
        self.max_tf: Dict[str, int] = {}
        self.min_len: Dict[str, int] = {}
        self.total_len = 0
        self.last_doc = -1

    @property
    def n_docs(self) -> int:
        return len(self.doc_len)

    def add(self, doc_id: int, text: str) -> None:
        self.add_tokens(doc_id, tokenize(text))

    def add_tokens(self, doc_id: int, tokens: Sequence[str]) -> None:
        by_term: Dict[str, List[int]] = {}
        for pos, term in enumerate(tokens):
            by_term.setdefault(term, []).append(pos)
        for term, plist in by_term.items():
            self.append_posting(term, doc_id, plist, len(tokens))
        self.set_length(doc_id, len(tokens))

    def append_posting(self, term: str, doc_id: int, plist: List[int], dl: int) -> None:
        docs = self.postings.setdefault(term, [])
        if docs and doc_id <= docs[-1]:
            raise ValueError("doc ids must be added in increasing order")
        docs.append(doc_id)
        self.positions.setdefault(term, []).append(plist)
        self.max_tf[term] = max(self.max_tf.get(term, 0), len(plist))
        self.min_len[term] = min(self.min_len.get(term, dl), dl)

    def set_length(self, doc_id: int, dl: int) -> None:
        if doc_id <= self.last_doc:
            raise ValueError("doc ids must be added in increasing order")
        self.last_doc = doc_id
        self.doc_len[doc_id] = dl
        self.total_len += dl

    def df(self, term: str) -> int:
        return len(self.postings.get(term, ()))

    def stats(self, terms: Iterable[str]) -> Stats:
        return Stats(self.n_docs, self.total_len, {t: self.df(t) for t in terms})

    # --- boolean and phrase ------------------------------------------------------------

    def docs(self, term: str) -> List[int]:
        return self.postings.get(term, [])

    def boolean(self, must: Sequence[str] = (), should: Sequence[str] = (),
                must_not: Sequence[str] = ()) -> List[int]:
        """Lucene-style semantics: every `must` term, else at least one `should` term;
        never a `must_not` term. AND intersects the rarest lists first (smallest result)."""
        if must:
            lists = sorted((self.docs(t) for t in must), key=len)
            result = list(lists[0])
            for other in lists[1:]:
                result, _ = intersect_gallop(result, other)
        else:
            merged: Set[int] = set()
            for t in should:
                merged.update(self.docs(t))
            result = sorted(merged)
        excluded: Set[int] = set()
        for t in must_not:
            excluded.update(self.docs(t))
        return [d for d in result if d not in excluded]

    def phrase(self, terms: Sequence[str]) -> List[int]:
        """Docs where terms appear consecutively: AND the postings, then check positions
        p, p+1, p+2, ... for every candidate."""
        if not terms or any(t not in self.postings for t in terms):
            return []
        out = []
        for doc in self.boolean(must=terms):
            pos_sets = [set(self._positions_of(t, doc)) for t in terms]
            if any(all(p + i in pos_sets[i] for i in range(1, len(terms)))
                   for p in pos_sets[0]):
                out.append(doc)
        return out

    def _positions_of(self, term: str, doc: int) -> List[int]:
        docs = self.postings[term]
        i = bisect.bisect_left(docs, doc)
        return self.positions[term][i]

    # --- ranking -----------------------------------------------------------------------

    def top_k(self, terms: Sequence[str], k: int, stats: Optional[Stats] = None,
              exclude: Optional[Set[int]] = None) -> List[Tuple[int, float]]:
        """Term-at-a-time BM25: accumulate a score per matching doc, then keep the best k with
        a size-k heap (O(M log k) for M matching docs instead of sorting all of them)."""
        terms = _unique(terms)
        stats = stats or self.stats(terms)
        acc: Dict[int, float] = {}
        for t in terms:
            if t not in self.postings or stats.df.get(t, 0) == 0:
                continue
            df = stats.df[t]
            for doc, plist in zip(self.postings[t], self.positions[t]):
                if exclude and doc in exclude:
                    continue
                s = bm25_term(len(plist), df, self.doc_len[doc], stats.avgdl, stats.n_docs)
                acc[doc] = acc.get(doc, 0.0) + s
        heap: list = []
        for doc, score in acc.items():
            _push_top_k(heap, k, score, doc)
        return _heap_to_list(heap)

    def score_doc(self, doc: int, terms: Sequence[str], stats: Stats) -> float:
        score = 0.0
        for t in _unique(terms):
            docs = self.postings.get(t)
            if not docs or stats.df.get(t, 0) == 0:
                continue
            i = bisect.bisect_left(docs, doc)
            if i < len(docs) and docs[i] == doc:
                tf = len(self.positions[t][i])
                score += bm25_term(tf, stats.df[t], self.doc_len[doc], stats.avgdl,
                                   stats.n_docs)
        return score

    def top_k_wand(self, terms: Sequence[str], k: int,
                   stats: Optional[Stats] = None) -> Tuple[List[Tuple[int, float]], int]:
        """WAND (Broder et al. 2003), document-at-a-time. Each term has an upper bound on
        its contribution (from its max tf and the shortest doc containing it, like Lucene's
        'impacts'). Sort cursors by current doc; the first doc at which the running sum of
        upper bounds reaches the current k-th score is the pivot: no doc before it can enter
        the top k, so every cursor behind it jumps straight to it.
        Returns (top_k, number of docs fully scored)."""
        terms = _unique(terms)
        stats = stats or self.stats(terms)
        cursors = []
        for t in terms:
            if t in self.postings and stats.df.get(t, 0) > 0:
                ub = bm25_term(self.max_tf[t], stats.df[t], self.min_len[t], stats.avgdl,
                               stats.n_docs)
                cursors.append([self.postings[t], 0, ub])
        heap: list = []
        scored = 0
        while True:
            cursors = [c for c in cursors if c[1] < len(c[0])]
            if not cursors:
                break
            cursors.sort(key=lambda c: c[0][c[1]])
            theta = heap[0][0] if len(heap) == k else -1.0
            acc, pivot = 0.0, -1
            for i, c in enumerate(cursors):
                acc += c[2]
                if acc >= theta - 1e-9:      # slack: sums in another order round differently
                    pivot = i
                    break
            if pivot < 0:
                break
            pdoc = cursors[pivot][0][cursors[pivot][1]]
            if cursors[0][0][cursors[0][1]] == pdoc:
                scored += 1
                _push_top_k(heap, k, self.score_doc(pdoc, terms, stats), pdoc)
                for c in cursors:
                    if c[0][c[1]] == pdoc:
                        c[1] += 1
            else:
                for c in cursors[:pivot]:
                    c[1] = bisect.bisect_left(c[0], pdoc, c[1])
        return _heap_to_list(heap), scored

    def compressed_size(self) -> Tuple[int, int, int, int]:
        """(raw, compressed) bytes with tf + positions, then (raw, compressed) doc ids only."""
        raw = comp = raw_ids = comp_ids = 0
        for t, docs in self.postings.items():
            raw += raw_postings_bytes(docs, self.positions[t])
            comp += len(encode_postings(docs, self.positions[t]))
            raw_ids += 4 * len(docs)
            comp_ids += doc_id_bytes(docs)
        return raw, comp, raw_ids, comp_ids


# ----------------------------------------------------------------------------- segments

class Segment:
    """An immutable mini-index (like a Lucene segment) plus a tombstone set of deleted
    local doc ids. ext_ids[local] is the application's document id."""

    def __init__(self, index: InvertedIndex, ext_ids: List[int]):
        self.index, self.ext_ids, self.deleted = index, ext_ids, set()

    @property
    def live(self) -> int:
        return len(self.ext_ids) - len(self.deleted)

    @classmethod
    def build(cls, docs: List[Tuple[int, List[str]]]) -> "Segment":
        index = InvertedIndex()
        for local, (_, tokens) in enumerate(docs):
            index.add_tokens(local, tokens)
        return cls(index, [ext for ext, _ in docs])


def merge_segments(segments: List[Segment]) -> Segment:
    """Rewrite the postings of several segments into one: renumber the live docs densely and
    DROP deleted ones. This is the only moment deleted docs physically disappear."""
    out = InvertedIndex()
    remap: List[Dict[int, int]] = []
    ext_ids: List[int] = []
    lengths: List[int] = []
    for seg in segments:
        m = {}
        for local in range(len(seg.ext_ids)):
            if local not in seg.deleted:
                m[local] = len(ext_ids)
                ext_ids.append(seg.ext_ids[local])
                lengths.append(seg.index.doc_len[local])
        remap.append(m)
    for seg, m in zip(segments, remap):
        for term, docs in seg.index.postings.items():
            for local, plist in zip(docs, seg.index.positions[term]):
                if local in m:
                    out.append_posting(term, m[local], plist, lengths[m[local]])
    for new, dl in enumerate(lengths):
        out.set_length(new, dl)
    return Segment(out, ext_ids)


class SegmentedIndex:
    """The write path of Lucene/Elasticsearch in miniature:
    add() -> in-memory buffer (NOT searchable) -> refresh() turns it into an immutable segment
    (searchable: 'near-real-time') -> too many segments -> merge the smallest ones.
    An update is delete (tombstone) + add; deleted docs still count in df and N until merged."""

    def __init__(self, max_segments: int = 6, merge_factor: int = 4):
        self.segments: List[Segment] = []
        self.buffer: List[Tuple[int, List[str]]] = []
        self.where: Dict[int, Tuple[Optional[Segment], int]] = {}
        self.max_segments, self.merge_factor = max_segments, merge_factor
        self.merges = 0
        self.docs_rewritten = 0

    def add(self, ext_id: int, tokens: Sequence[str]) -> None:
        self.delete(ext_id)
        self.where[ext_id] = (None, len(self.buffer))
        self.buffer.append((ext_id, list(tokens)))

    def delete(self, ext_id: int) -> None:
        loc = self.where.pop(ext_id, None)
        if loc is None:
            return
        seg, local = loc
        if seg is None:
            self.buffer = [(e, t) for e, t in self.buffer if e != ext_id]
            self.where.update({e: (None, i) for i, (e, _) in enumerate(self.buffer)})
        else:
            seg.deleted.add(local)

    def refresh(self) -> None:
        if self.buffer:
            seg = Segment.build(self.buffer)
            self.segments.append(seg)
            for local, ext in enumerate(seg.ext_ids):
                self.where[ext] = (seg, local)
            self.buffer = []
        while len(self.segments) > self.max_segments:
            smallest = sorted(self.segments, key=lambda s: s.live)[: self.merge_factor]
            self._merge(smallest)

    def force_merge(self) -> None:
        if self.segments:
            self._merge(list(self.segments))

    def _merge(self, group: List[Segment]) -> None:
        merged = merge_segments(group)
        ids = {id(s) for s in group}
        self.segments = [s for s in self.segments if id(s) not in ids] + [merged]
        for local, ext in enumerate(merged.ext_ids):
            self.where[ext] = (merged, local)
        self.merges += 1
        self.docs_rewritten += len(merged.ext_ids)

    def stats(self, terms: Iterable[str]) -> Stats:
        """Index-wide stats summed over segments. Deleted docs are still in every segment's
        postings and lengths, so they still count: that is real Lucene behaviour."""
        terms = list(terms)
        n = sum(s.index.n_docs for s in self.segments)
        total = sum(s.index.total_len for s in self.segments)
        df = {t: sum(s.index.df(t) for s in self.segments) for t in terms}
        return Stats(n, total, df)

    def search(self, terms: Sequence[str], k: int) -> List[Tuple[int, float]]:
        stats = self.stats(_unique(terms))
        hits = []
        for seg in self.segments:
            for local, score in seg.index.top_k(terms, k, stats, exclude=seg.deleted):
                hits.append((seg.ext_ids[local], score))
        hits.sort(key=lambda h: (-h[1], h[0]))
        return hits[:k]


# ----------------------------------------------------------------------------- corpora

def make_vocab(n: int, seed: int = 0) -> List[str]:
    """n distinct pronounceable pseudo-words (consonant-vowel syllables)."""
    rng = random.Random(seed)
    cons, vows = "bdfgklmnprtvz", "aeiou"
    words, seen = [], set()
    while len(words) < n:
        w = "".join(rng.choice(cons) + rng.choice(vows) for _ in range(rng.randint(2, 4)))
        if w not in seen:
            seen.add(w)
            words.append(w)
    return words


def zipf_cum_weights(n: int, s: float = 1.0) -> List[float]:
    cum, total = [], 0.0
    for r in range(1, n + 1):
        total += 1.0 / r ** s
        cum.append(total)
    return cum


def synthetic_corpus(n_docs: int, vocab_size: int = 5000, seed: int = 0, topics: int = 0,
                     topic_share: float = 0.3,
                     mean_len: int = 60) -> List[Tuple[List[str], int]]:
    """Documents whose words follow Zipf's law (the rank-r word has frequency ~ 1/r, as in
    real text). With topics > 0, a share of each doc's words comes from a topic-specific
    vocabulary: per-shard statistics become skewed when you route documents by topic."""
    rng = random.Random(seed)
    vocab = make_vocab(vocab_size + topics * 200, seed)
    common, cum = vocab[:vocab_size], zipf_cum_weights(vocab_size)
    topic_vocab = [vocab[vocab_size + 200 * t: vocab_size + 200 * (t + 1)]
                   for t in range(topics)]
    topic_cum = zipf_cum_weights(200)
    docs = []
    for _ in range(n_docs):
        length = max(5, int(rng.lognormvariate(math.log(mean_len), 0.5)))
        topic = rng.randrange(topics) if topics else 0
        tokens = rng.choices(common, cum_weights=cum, k=length)
        if topics:
            for i in range(length):
                if rng.random() < topic_share:
                    tokens[i] = rng.choices(topic_vocab[topic], cum_weights=topic_cum)[0]
        docs.append((tokens, topic))
    return docs


def build_index(token_lists: Sequence[Sequence[str]]) -> InvertedIndex:
    idx = InvertedIndex()
    for doc_id, tokens in enumerate(token_lists):
        idx.add_tokens(doc_id, tokens)
    return idx


def main() -> None:
    print("1. The analyzer and a tiny index of", len(SAMPLE_DOCS), "sample documents")
    small = InvertedIndex()
    for i, text in enumerate(SAMPLE_DOCS):
        small.add(i, text)
    print("   tokenize('The servers are checking health') ->",
          tokenize("The servers are checking health"))
    for term in ("serv", "index", "load"):
        print(f"   postings[{term!r}] = {small.postings[term]}  positions = "
              f"{small.positions[term]}")
    print("   must=[load, serv]          ->", small.boolean(must=["load", "serv"]))
    print("   should=[geohash, quadtree] ->", small.boolean(should=["geohash", "quadtree"]))
    print("   must=[serv] must_not=[health] ->", small.boolean(must=["serv"],
                                                             must_not=["health"]))
    print("   phrase 'load balancer'     ->", small.phrase(tokenize("load balancer")))
    print("   phrase 'balancer load'     ->", small.phrase(tokenize("balancer load")))
    q = tokenize("inverted index search")
    print("   BM25 top-3 for", q, "->", [(d, round(s, 3)) for d, s in small.top_k(q, 3)])

    print("\n2. A 20,000-document Zipf corpus: postings compression")
    corpus = [toks for toks, _ in synthetic_corpus(20000, 5000, seed=1)]
    idx = build_index(corpus)
    raw, comp, raw_ids, comp_ids = idx.compressed_size()
    n_post = sum(len(d) for d in idx.postings.values())
    print(f"   {idx.n_docs:,} docs, {idx.total_len:,} tokens, {len(idx.postings):,} terms, "
          f"{n_post:,} postings")
    print(f"   doc ids only     : raw {raw_ids / 1e6:.2f} MB -> delta+varint "
          f"{comp_ids / 1e6:.2f} MB ({raw_ids / comp_ids:.2f}x, "
          f"{8 * comp_ids / n_post:.1f} bits/posting)")
    print(f"   with tf+positions: raw {raw / 1e6:.2f} MB -> {comp / 1e6:.2f} MB "
          f"({raw / comp:.2f}x)")
    vocab = sorted(idx.postings, key=lambda t: (-idx.df(t), t))
    for rank in (0, 9, 99, 999):
        docs = idx.postings[vocab[rank]]
        print(f"   rank {rank + 1:>4} term, df={len(docs):>6,}: "
              f"varint {8 * doc_id_bytes(docs) / len(docs):5.2f}, 128-block bit-packed "
              f"{8 * block_packed_bytes(docs) / len(docs):5.2f} bits per doc id (raw: 32)")
    packed = sum(block_packed_bytes(d) for d in idx.postings.values())
    print(f"   all doc ids bit-packed: {packed / 1e6:.2f} MB ({raw_ids / packed:.2f}x)")

    print("\n3. Intersections: steps for a rare term AND a common term")
    common, rare = idx.postings[vocab[9]], idx.postings[vocab[999]]
    for name, fn in (("linear", intersect_linear), ("skips", intersect_skips),
                     ("gallop", intersect_gallop)):
        res, steps = fn(rare, common)
        print(f"   {name:<7} |rare|={len(rare):,} |common|={len(common):,} -> {len(res)} hits, "
              f"{steps:,} steps")

    print("\n4. Top-10 BM25: exhaustive term-at-a-time vs WAND")
    rng = random.Random(7)
    total_match = total_scored = 0
    for _ in range(50):
        terms = [vocab[rng.randrange(0, 50)], vocab[rng.randrange(200, 3000)]]
        _, scored = idx.top_k_wand(terms, 10)
        total_match += len(idx.boolean(should=terms))
        total_scored += scored
    print(f"   50 two-term queries (one common + one rarer term): {total_match:,} matching "
          f"docs, WAND fully scored {total_scored:,} ({100 * total_scored / total_match:.1f}%)")

    print("\n5. Segments: refresh, delete, merge")
    seg_idx = SegmentedIndex(max_segments=6, merge_factor=4)
    for i, toks in enumerate(corpus[:3000]):
        seg_idx.add(i, toks)
        if i % 200 == 199:
            seg_idx.refresh()
    for i in range(0, 3000, 10):
        seg_idx.add(i, corpus[3000 + i])
    seg_idx.refresh()
    sizes = sorted((s.live for s in seg_idx.segments), reverse=True)
    deleted = sum(len(s.deleted) for s in seg_idx.segments)
    print(f"   3,000 adds (refresh every 200) + 300 updates -> {len(seg_idx.segments)} segments "
          f"(live docs {sizes}), {seg_idx.merges} merges rewrote "
          f"{seg_idx.docs_rewritten:,} docs")
    print(f"   tombstoned docs still inside segments: {deleted}; N used by BM25 = "
          f"{seg_idx.stats([]).n_docs:,} (live docs: 3,000)")
    seg_idx.force_merge()
    print(f"   after force_merge: {len(seg_idx.segments)} segment, N = "
          f"{seg_idx.stats([]).n_docs:,}")


if __name__ == "__main__":
    main()
