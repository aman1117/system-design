#pragma once
/// @file
/// Inverted index from scratch: the data structure behind Lucene, Elasticsearch and the original
/// Google index.
///
/// Builds, line by line:
///   - tokenize(): lowercase, split on non-letters, drop stop words, a tiny suffix stemmer
///   - InvertedIndex: term -> postings (sorted doc ids + positions), document lengths
///   - delta (gap) + varint compression of postings, and how many bytes it saves
///   - intersections: linear merge, skip pointers, galloping; boolean must/should/must_not
///   - phrase queries with positions
///   - BM25 ranking, top-k with a size-k min-heap, and WAND early termination
///   - SegmentedIndex: an in-memory buffer made searchable by refresh() (near-real-time),
///     immutable segments, tombstone deletes, updates = delete + add, and a merge policy
///
/// Key idea: invert the document -> words map once at write time, so a query touches only the
/// postings of its few terms instead of scanning every document. Everything else (compression,
/// skips, WAND, segments) exists to make those postings smaller, faster to walk, or cheap to
/// update.
///
///     ./run search_geo/inverted_index

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <list>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace search_geo {

using namespace lab;

using Tokens = std::vector<std::string>;
using DocIds = std::vector<int>;                  ///< in increasing order
using Positions = std::vector<std::vector<int>>;  ///< one list per document

// ---------------------------------------------------------------- text analysis

inline const std::unordered_set<std::string> STOP_WORDS = {
    "a",  "an", "and", "are",  "as",  "at", "be",  "by",   "for",  "from", "has",  "in",    "is",    "it",   "its",
    "of", "on", "or",  "that", "the", "to", "was", "were", "will", "with", "this", "these", "those", "than", "then"};

inline const std::vector<std::string> SAMPLE_DOCS = {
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
};

/// A deliberately tiny suffix stripper (real engines use Porter/Snowball or lemmatizers). It keeps
/// at least 3 letters, so "is" and "bus" are not mangled.
inline std::string stem(std::string word) {
    for (const std::string suffix : {"ations", "ation", "ings", "ing", "ers", "er", "ies", "ed", "ly", "s"})
        if (word.ends_with(suffix) && word.size() >= suffix.size() + 3) {
            word.resize(word.size() - suffix.size());
            return suffix == "ies" ? word + "y" : word;
        }
    return word;
}

/// The analyzer: lowercase -> split on anything but letters and digits -> drop stop words -> stem.
/// The SAME analyzer must run at index time and at query time, or terms never match.
inline Tokens tokenize(std::string_view text) {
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
}

// ---------------------------------------------------------------- compression

using Bytes = std::vector<u8>;

/// LEB128: 7 data bits per byte, the high bit says "more bytes follow". Numbers below 128 take one
/// byte; 300 = 10 0101100 in binary becomes the two bytes AC 02 (low 7 bits first).
inline void varint_encode(u64 n, Bytes& out) {
    while (n >= 0x80) {
        out.push_back(static_cast<u8>((n & 0x7F) | 0x80));
        n >>= 7;
    }
    out.push_back(static_cast<u8>(n));
}

/// Read the number that starts at `pos`, and move `pos` past it.
inline u64 varint_decode(const Bytes& in, std::size_t& pos) {
    u64 n = 0;
    for (int shift = 0;; shift += 7) {
        const u8 byte = in.at(pos++);
        n |= static_cast<u64>(byte & 0x7F) << shift;
        if (byte < 0x80) return n;
    }
}

/// [count], then per document: [doc gap] [tf] [position gaps ...]. Gaps are small for frequent
/// terms, so most numbers fit in one byte instead of four.
inline Bytes encode_postings(const DocIds& docs, const Positions& positions) {
    Bytes out;
    varint_encode(docs.size(), out);
    int prev_doc = 0;
    for (std::size_t i = 0; i < docs.size(); ++i) {
        varint_encode(static_cast<u64>(docs[i] - prev_doc), out);
        prev_doc = docs[i];
        varint_encode(positions[i].size(), out);
        int prev = 0;
        for (const int p : positions[i]) {
            varint_encode(static_cast<u64>(p - prev), out);
            prev = p;
        }
    }
    return out;
}

inline std::pair<DocIds, Positions> decode_postings(const Bytes& in) {
    std::size_t pos = 0;
    const auto next = [&] { return static_cast<int>(varint_decode(in, pos)); };
    DocIds docs(static_cast<std::size_t>(next()));
    Positions positions(docs.size());
    int doc = 0;
    for (std::size_t i = 0; i < docs.size(); ++i) {
        docs[i] = doc += next();
        positions[i].resize(static_cast<std::size_t>(next()));
        int at = 0;
        for (int& p : positions[i]) p = at += next();
    }
    return {docs, positions};
}

/// Uncompressed baseline: a 4-byte count, then 4-byte doc id + 4-byte tf + 4 bytes per position.
inline i64 raw_postings_bytes(const Positions& positions) {
    i64 total = 4;
    for (const std::vector<int>& p : positions) total += 8 + 4 * std::ssize(p);
    return total;
}

/// Differences between neighbours: {3, 5, 9} -> {3, 2, 4}.
inline std::vector<int> gaps(const DocIds& docs) {
    std::vector<int> out;
    int prev = 0;
    for (const int d : docs) {
        out.push_back(d - prev);
        prev = d;
    }
    return out;
}

/// Size of the doc-id part alone after delta + varint coding.
inline i64 doc_id_bytes(const DocIds& docs) {
    Bytes out;
    for (const int g : gaps(docs)) varint_encode(static_cast<u64>(g), out);
    return std::ssize(out);
}

/// Size after frame-of-reference bit packing (the idea behind Lucene's 128-doc blocks and
/// PForDelta): each block of gaps is stored with the bit width of its largest gap, plus one byte
/// for that width. Gaps of 1 to 3 cost 1 or 2 bits instead of varint's 8-bit minimum.
inline i64 block_packed_bytes(const DocIds& docs, i64 block = 128) {
    const std::vector<int> g = gaps(docs);
    i64 total = 0;
    for (i64 i = 0; i < std::ssize(g); i += block) {
        const i64 n = std::min(block, std::ssize(g) - i);
        const int largest = *std::max_element(g.begin() + i, g.begin() + i + n);
        total += 1 + (n * std::bit_width(static_cast<unsigned>(largest)) + 7) / 8;
    }
    return total;
}

// ---------------------------------------------------------------- intersections

struct Intersection {
    DocIds docs;
    i64 steps = 0;  ///< turns of the loops: the cost by which the algorithms are compared
};

/// Two-pointer merge: O(|a| + |b|) steps.
inline Intersection intersect_linear(const DocIds& a, const DocIds& b) {
    Intersection r;
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        ++r.steps;
        if (a[i] == b[j]) r.docs.push_back(a[i]), ++i, ++j;
        else if (a[i] < b[j]) ++i;
        else ++j;
    }
    return r;
}

/// Merge with skip pointers every sqrt(n) entries: when one side is behind, jump a whole block if
/// the entry at its end is still not past the target (the classic textbook skip list).
inline Intersection intersect_skips(const DocIds& a, const DocIds& b) {
    Intersection r;
    const auto advance = [&](const DocIds& list, std::size_t& at, int target) {
        const auto skip = std::max<std::size_t>(1, static_cast<std::size_t>(std::sqrt(list.size())));
        while (at + skip < list.size() && list[at + skip] <= target) at += skip, ++r.steps;
        if (list[at] < target) ++at;
    };
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        ++r.steps;
        if (a[i] == b[j]) r.docs.push_back(a[i]), ++i, ++j;
        else if (a[i] < b[j]) advance(a, i, b[j]);
        else advance(b, j, a[i]);
    }
    return r;
}

/// The ids present in both sorted lists, and the steps it took (any argument order, no repeats).
/// For each id of the SHORTER list, find its place in the longer one, starting where the last search
/// ended: double the stride until it passes the id, then halve that window until one place is left.
/// O(m log(n/m)) steps, the winner when one list is much shorter (a rare term AND a common one).
/// README section 4; graded by search_check.cpp section 1: "intersections == set intersection".
inline Intersection intersect_gallop(const DocIds& a, const DocIds& b) {
    if (a.size() > b.size()) return intersect_gallop(b, a);
    Intersection r;
    std::size_t lo = 0;  // everything in b before lo is smaller than the current id
    for (const int id : a) {
        std::size_t stride = 1;
        for (; lo + stride < b.size() && b[lo + stride] < id; ++r.steps) stride *= 2;
        std::size_t hi = std::min(lo + stride + 1, b.size());
        for (; lo < hi; ++r.steps) {
            const std::size_t middle = (lo + hi) / 2;
            if (b[middle] < id) lo = middle + 1;
            else hi = middle;
        }
        if (lo == b.size()) break;
        if (b[lo] == id) r.docs.push_back(id);
    }
    return r;
}

// ---------------------------------------------------------------- BM25

constexpr double K1 = 1.2;  ///< how fast repeating a word stops paying
constexpr double B = 0.75;  ///< how much long documents are penalised: 0 = not at all, 1 = fully

/// The collection statistics BM25 needs: number of documents N, their total length, and df (how
/// many documents contain the term) per query term. A shard or a segment can score with its own
/// (local) statistics or with global ones.
struct Stats {
    int n_docs = 0;
    i64 total_len = 0;
    Dict<std::string, int> df;

    double avgdl() const { return n_docs ? static_cast<double>(total_len) / n_docs : 0.0; }
};

/// Lucene's BM25 idf: ln(1 + (N - df + 0.5) / (df + 0.5)). Rare terms weigh more. The two 0.5 keep
/// the fraction finite, the 1 keeps every idf positive.
inline double bm25_idf(int df, int n_docs) { return std::log(1.0 + (n_docs - df + 0.5) / (df + 0.5)); }

/// One term's contribution. tf saturates at idf * (k1 + 1); long documents are penalised by the
/// length norm k1 * (1 - b + b * dl / avgdl).
inline double bm25_term(int tf, int df, int dl, double avgdl, int n_docs, double k1 = K1, double b = B) {
    const double norm = k1 * (1.0 - b + b * dl / avgdl);
    return bm25_idf(df, n_docs) * tf * (k1 + 1.0) / (tf + norm);
}

/// Classic TF-IDF (raw tf, no saturation, no length norm), for comparison.
inline double tfidf_term(int tf, int df, int n_docs) { return tf * std::log(static_cast<double>(n_docs) / df); }

struct Hit {
    int doc = 0;
    double score = 0;
    friend bool operator==(const Hit&, const Hit&) = default;
};
/// The order of a result list: higher score first, ties to the smaller id. It is a total order, so
/// every way of finding a top k (heap, WAND, shards, sorting everything) returns the same list.
struct Better {
    bool operator()(const Hit& a, const Hit& b) const { return a.score != b.score ? a.score > b.score : a.doc < b.doc; }
};

/// The best k hits seen so far, in a min-heap: its root is the worst of them, the one that a new
/// hit has to beat. M offers cost O(M log k) and memory for k hits.
class TopK {
  public:
    explicit TopK(int k) : k_(static_cast<std::size_t>(k)) {
        if (k < 1) throw std::invalid_argument("k must be at least 1");
    }

    void offer(const Hit& h) {
        if (heap_.size() < k_) {
            heap_.push(h);
        } else if (Better()(h, heap_.top())) {
            heap_.pop();
            heap_.push(h);
        }
    }
    /// The score a new hit must reach: that of the k-th best, or -1 while there is still room.
    double threshold() const { return heap_.size() == k_ ? heap_.top().score : -1.0; }
    std::vector<Hit> best_first() const {
        std::vector<Hit> out;
        for (auto h = heap_; !h.empty(); h.pop()) out.push_back(h.top());
        std::reverse(out.begin(), out.end());
        return out;
    }

  private:
    std::size_t k_;
    std::priority_queue<Hit, std::vector<Hit>, Better> heap_;  // "better" sorts first, so the worst is on top
};

/// The terms without repeats, in their original order.
inline Tokens distinct(const Tokens& terms) {
    Tokens out;
    for (const std::string& t : terms)
        if (std::find(out.begin(), out.end(), t) == out.end()) out.push_back(t);
    return out;
}

// ---------------------------------------------------------------- the index

/// What the index stores for one term.
struct Postings {
    DocIds docs;            ///< documents that contain the term
    Positions positions;    ///< positions[i]: where it stands in docs[i], so its tf is the size
    int max_tf = 0;         ///< most occurrences in one document, and
    int min_len = INT_MAX;  ///< shortest document that contains it: together they bound its score
};

/// Doc ids must be added in increasing order (as in a Lucene segment: ids are dense and assigned at
/// write time), so postings stay sorted by construction.
class InvertedIndex {
  public:
    Dict<std::string, Postings> postings;
    std::unordered_map<int, int> doc_len;
    i64 total_len = 0;

    int n_docs() const { return static_cast<int>(doc_len.size()); }

    void add(int doc, std::string_view text) { add_tokens(doc, tokenize(text)); }
    void add_tokens(int doc, const Tokens& tokens) {
        Dict<std::string, std::vector<int>> by_term;
        for (std::size_t i = 0; i < tokens.size(); ++i) by_term[tokens[i]].push_back(static_cast<int>(i));
        const int length = static_cast<int>(tokens.size());
        for (auto& [term, where] : by_term) append_posting(term, doc, std::move(where), length);
        set_length(doc, length);
    }
    void append_posting(const std::string& term, int doc, std::vector<int> where, int length) {
        Postings& p = postings[term];
        if (!p.docs.empty() && doc <= p.docs.back())
            throw std::invalid_argument("doc ids must be added in increasing order");
        p.docs.push_back(doc);
        p.max_tf = std::max(p.max_tf, static_cast<int>(where.size()));
        p.min_len = std::min(p.min_len, length);
        p.positions.push_back(std::move(where));
    }
    void set_length(int doc, int length) {
        if (doc <= last_doc_) throw std::invalid_argument("doc ids must be added in increasing order");
        last_doc_ = doc;
        doc_len[doc] = length;
        total_len += length;
    }

    const DocIds& docs(const std::string& term) const {
        static const DocIds none;
        const auto it = postings.find(term);
        return it == postings.end() ? none : it->second.docs;
    }
    int df(const std::string& term) const { return static_cast<int>(docs(term).size()); }
    Stats stats(const Tokens& terms) const {
        Stats s{n_docs(), total_len, {}};
        for (const std::string& t : terms) s.df[t] = df(t);
        return s;
    }
    /// Every term, most frequent first (by df, ties in alphabetical order).
    Tokens terms_by_df() const {
        Tokens out = postings.keys();
        std::sort(out.begin(), out.end(),
                  [&](const std::string& a, const std::string& b) { return df(a) != df(b) ? df(a) > df(b) : a < b; });
        return out;
    }

    // ---- boolean and phrase queries ----

    /// Lucene's semantics: every `must` term, else at least one `should` term; never a `must_not`
    /// term. AND intersects the rarest lists first, so intermediate results stay small.
    DocIds boolean(const Tokens& must, const Tokens& should = {}, const Tokens& must_not = {}) const {
        DocIds result;
        if (!must.empty()) {
            std::vector<const DocIds*> lists;
            for (const std::string& t : must) lists.push_back(&docs(t));
            std::stable_sort(lists.begin(), lists.end(),
                             [](const auto* a, const auto* b) { return a->size() < b->size(); });
            result = *lists[0];
            for (std::size_t i = 1; i < lists.size(); ++i) result = intersect_gallop(result, *lists[i]).docs;
        } else {
            result = union_of(should);
        }
        const DocIds excluded = union_of(must_not);
        std::erase_if(result, [&](int d) { return std::binary_search(excluded.begin(), excluded.end(), d); });
        return result;
    }

    /// Documents where the terms stand next to each other: AND the postings, then look for a
    /// position p of the first term with p + 1 in the second's positions, p + 2 in the third's, ...
    DocIds phrase(const Tokens& terms) const {
        DocIds out;
        if (terms.empty()) return out;
        for (const int doc : boolean(terms)) {
            const auto follows = [&](int start) {
                for (std::size_t i = 1; i < terms.size(); ++i) {
                    const std::vector<int>& at = *positions_in(terms[i], doc);
                    if (!std::binary_search(at.begin(), at.end(), start + static_cast<int>(i))) return false;
                }
                return true;
            };
            const std::vector<int>& starts = *positions_in(terms[0], doc);
            if (std::any_of(starts.begin(), starts.end(), follows)) out.push_back(doc);
        }
        return out;
    }

    // ---- ranking ----

    /// The k best documents for the query by BM25, best first (ties to the smaller id); fewer if
    /// fewer match. Uses the `given` statistics (global ones on a shard) or this index's own, counts
    /// a repeated query term once, and never returns a document in `exclude` (deleted ones).
    /// Term at a time: add up a score per matching document, then keep the best k in a size-k heap,
    /// O(M log k) for M matches instead of sorting them all. README section 5; graded by
    /// search_check.cpp section 1: "BM25 top-10 with a size-k heap == score every doc + sort".
    std::vector<Hit> top_k(const Tokens& query, int k, const Stats* given = nullptr,
                           const std::set<int>* exclude = nullptr) const {
        const Tokens terms = distinct(query);
        const Stats stats = given ? *given : this->stats(terms);
        Dict<int, double> score;
        for (const std::string& t : terms) {
            const auto it = postings.find(t);
            const int df = stats.df.get(t);
            if (it == postings.end() || df == 0) continue;
            const Postings& p = it->second;
            for (std::size_t i = 0; i < p.docs.size(); ++i) {
                const int doc = p.docs[i], tf = static_cast<int>(p.positions[i].size());
                if (exclude && exclude->contains(doc)) continue;
                score[doc] += bm25_term(tf, df, doc_len.at(doc), stats.avgdl(), stats.n_docs);
            }
        }
        TopK best(k);
        for (const auto& [doc, s] : score) best.offer({doc, s});
        return best.best_first();
    }

    /// The BM25 score of one document.
    double score_doc(int doc, const Tokens& query, const Stats& stats) const {
        double score = 0;
        for (const std::string& t : distinct(query)) {
            const std::vector<int>* where = positions_in(t, doc);
            const int df = stats.df.get(t);
            if (where && df)
                score += bm25_term(static_cast<int>(where->size()), df, doc_len.at(doc), stats.avgdl(), stats.n_docs);
        }
        return score;
    }

    struct WandResult {
        std::vector<Hit> hits;
        int scored = 0;  ///< documents whose full score was computed
    };
    /// WAND (Broder et al., 2003), document at a time. Each term has an upper bound on what it can
    /// add to a score (from its max tf and the shortest document that contains it, like Lucene's
    /// "impacts"). Sort the cursors by their current document; the first document at which the
    /// running sum of bounds reaches the current k-th score is the pivot. No document before it can
    /// enter the top k, so every cursor behind it jumps straight to it.
    WandResult top_k_wand(const Tokens& query, int k, const Stats* given = nullptr) const {
        const Tokens terms = distinct(query);
        const Stats stats = given ? *given : this->stats(terms);
        struct Cursor {
            const DocIds* docs;
            std::size_t at;
            double bound;  // the term adds at most this much
            int doc() const { return (*docs)[at]; }
        };
        std::vector<Cursor> cursors;
        for (const std::string& t : terms) {
            const auto it = postings.find(t);
            const int df = stats.df.get(t);
            if (it == postings.end() || df == 0) continue;
            const Postings& p = it->second;
            cursors.push_back({&p.docs, 0, bm25_term(p.max_tf, df, p.min_len, stats.avgdl(), stats.n_docs)});
        }
        TopK best(k);
        WandResult r;
        for (;;) {
            std::erase_if(cursors, [](const Cursor& c) { return c.at == c.docs->size(); });
            std::stable_sort(cursors.begin(), cursors.end(),
                             [](const Cursor& a, const Cursor& b) { return a.doc() < b.doc(); });
            const double theta = best.threshold();  // the score to beat
            double sum = 0;
            std::size_t pivot = 0;
            for (; pivot < cursors.size(); ++pivot) {
                sum += cursors[pivot].bound;
                if (sum >= theta - 1e-9) break;  // slack: sums in another order round differently
            }
            if (pivot == cursors.size()) break;  // nothing that is left can enter the top k
            const int doc = cursors[pivot].doc();
            if (cursors[0].doc() == doc) {  // all cursors up to the pivot have arrived: score it
                ++r.scored;
                best.offer({doc, score_doc(doc, terms, stats)});
                for (Cursor& c : cursors)
                    if (c.doc() == doc) ++c.at;
            } else {
                for (std::size_t i = 0; i < pivot; ++i) {
                    const DocIds& d = *cursors[i].docs;
                    cursors[i].at =
                        static_cast<std::size_t>(std::lower_bound(d.begin() + cursors[i].at, d.end(), doc) - d.begin());
                }
            }
        }
        r.hits = best.best_first();
        return r;
    }

    struct Sizes {
        i64 raw = 0, packed = 0;          ///< bytes with tf and positions, before and after delta + varint
        i64 raw_ids = 0, packed_ids = 0;  ///< the doc ids alone
    };
    Sizes compressed_size() const {
        Sizes s;
        for (const auto& [term, p] : postings) {
            s.raw += raw_postings_bytes(p.positions);
            s.packed += std::ssize(encode_postings(p.docs, p.positions));
            s.raw_ids += 4 * std::ssize(p.docs);
            s.packed_ids += doc_id_bytes(p.docs);
        }
        return s;
    }

  private:
    /// Where the term stands in the document; null if it does not occur there.
    const std::vector<int>* positions_in(const std::string& term, int doc) const {
        const auto it = postings.find(term);
        if (it == postings.end()) return nullptr;
        const Postings& p = it->second;
        const auto at = std::lower_bound(p.docs.begin(), p.docs.end(), doc);
        return at != p.docs.end() && *at == doc ? &p.positions[static_cast<std::size_t>(at - p.docs.begin())] : nullptr;
    }
    DocIds union_of(const Tokens& terms) const {
        std::set<int> all;
        for (const std::string& t : terms) all.insert(docs(t).begin(), docs(t).end());
        return DocIds(all.begin(), all.end());
    }

    int last_doc_ = -1;
};

// ---------------------------------------------------------------- segments

/// A document of the application: its own id and its analyzed text.
struct AppDoc {
    int id = 0;
    Tokens tokens;
};

/// An immutable mini-index (like a Lucene segment) plus a tombstone set of deleted documents.
/// Inside a segment documents are numbered 0, 1, 2, ...; ids[local] is the application's id.
struct Segment {
    InvertedIndex index;
    std::vector<int> ids;
    std::set<int> deleted;  ///< local numbers

    int live() const { return static_cast<int>(ids.size() - deleted.size()); }

    static Segment build(const std::vector<AppDoc>& docs) {
        Segment s;
        for (const AppDoc& d : docs) {
            s.index.add_tokens(static_cast<int>(s.ids.size()), d.tokens);
            s.ids.push_back(d.id);
        }
        return s;
    }
};

/// Rewrite the postings of several segments into one: renumber the live documents densely and DROP
/// the deleted ones. This is the only moment at which deleted documents physically disappear.
inline Segment merge_segments(const std::vector<const Segment*>& group) {
    Segment out;
    std::vector<int> lengths;
    std::vector<std::vector<int>> renumbered;  // per segment: old local number -> new one, -1 = dropped
    for (const Segment* s : group) {
        std::vector<int> to(s->ids.size(), -1);
        for (int local = 0; local < std::ssize(s->ids); ++local) {
            if (s->deleted.contains(local)) continue;
            to[local] = static_cast<int>(out.ids.size());
            out.ids.push_back(s->ids[local]);
            lengths.push_back(s->index.doc_len.at(local));
        }
        renumbered.push_back(std::move(to));
    }
    for (std::size_t g = 0; g < group.size(); ++g)
        for (const auto& [term, p] : group[g]->index.postings)
            for (std::size_t i = 0; i < p.docs.size(); ++i)
                if (const int to = renumbered[g][p.docs[i]]; to >= 0)
                    out.index.append_posting(term, to, p.positions[i], lengths[to]);
    for (int doc = 0; doc < std::ssize(lengths); ++doc) out.index.set_length(doc, lengths[doc]);
    return out;
}

/// The write path of Lucene/Elasticsearch in miniature: add() -> in-memory buffer (NOT searchable)
/// -> refresh() turns it into an immutable segment (searchable: "near-real-time") -> too many
/// segments -> merge the smallest ones. An update is delete (tombstone) + add; deleted documents
/// still count in df and N until they are merged away.
class SegmentedIndex {
  public:
    explicit SegmentedIndex(int max_segments = 6, int merge_factor = 4)
        : max_segments_(static_cast<std::size_t>(max_segments)),
          merge_factor_(static_cast<std::size_t>(merge_factor)) {}

    std::list<Segment> segments;  ///< a list: a segment keeps its address while others come and go
    int merges = 0;
    i64 docs_rewritten = 0;  ///< by merges: the write amplification

    void add(int id, const Tokens& tokens) {
        remove(id);
        where_[id] = {nullptr, static_cast<int>(buffer_.size())};
        buffer_.push_back({id, tokens});
    }
    void remove(int id) {
        const auto it = where_.find(id);
        if (it == where_.end()) return;
        const auto [segment, local] = it->second;
        where_.erase(it);
        if (segment) {
            segment->deleted.insert(local);
        } else {
            buffer_.erase(buffer_.begin() + local);
            for (int i = local; i < std::ssize(buffer_); ++i) where_[buffer_[i].id].local = i;
        }
    }

    /// Make the buffered documents searchable, then merge while there are too many segments.
    void refresh() {
        if (!buffer_.empty()) {
            adopt(Segment::build(buffer_));
            buffer_.clear();
        }
        while (segments.size() > max_segments_) {
            std::vector<const Segment*> smallest;
            for (const Segment& s : segments) smallest.push_back(&s);
            std::stable_sort(smallest.begin(), smallest.end(),
                             [](const auto* a, const auto* b) { return a->live() < b->live(); });
            smallest.resize(std::min(merge_factor_, smallest.size()));
            merge(smallest);
        }
    }
    void force_merge() {
        std::vector<const Segment*> all;
        for (const Segment& s : segments) all.push_back(&s);
        if (!all.empty()) merge(all);
    }

    /// Index-wide statistics summed over the segments. Deleted documents are still in the postings
    /// and lengths of their segment, so they still count: that is what Lucene does too.
    Stats stats(const Tokens& terms) const {
        Stats sum;
        for (const std::string& t : terms) sum.df[t] = 0;
        for (const Segment& s : segments) {
            sum.n_docs += s.index.n_docs();
            sum.total_len += s.index.total_len;
            for (auto& [term, df] : sum.df) df += s.index.df(term);
        }
        return sum;
    }

    /// The k best live documents, by application id: the top k of every segment, merged.
    std::vector<Hit> search(const Tokens& query, int k) const {
        const Stats global = stats(distinct(query));
        std::vector<Hit> hits;
        for (const Segment& s : segments)
            for (const Hit& h : s.index.top_k(query, k, &global, &s.deleted)) hits.push_back({s.ids[h.doc], h.score});
        std::sort(hits.begin(), hits.end(), Better());
        if (std::ssize(hits) > k) hits.resize(static_cast<std::size_t>(k));
        return hits;
    }

  private:
    struct Place {
        Segment* segment = nullptr;  // null: still in the buffer
        int local = 0;
    };
    void adopt(Segment s) {
        segments.push_back(std::move(s));
        Segment& added = segments.back();
        for (int local = 0; local < std::ssize(added.ids); ++local) where_[added.ids[local]] = {&added, local};
    }
    void merge(const std::vector<const Segment*>& group) {
        Segment merged = merge_segments(group);
        ++merges;
        docs_rewritten += std::ssize(merged.ids);
        segments.remove_if([&](const Segment& s) { return std::find(group.begin(), group.end(), &s) != group.end(); });
        adopt(std::move(merged));
    }

    std::vector<AppDoc> buffer_;
    std::unordered_map<int, Place> where_;  // application id -> its live copy
    std::size_t max_segments_, merge_factor_;
};

// ---------------------------------------------------------------- generated text

/// n distinct pronounceable pseudo-words (consonant-vowel syllables).
inline Tokens make_vocab(int n, int seed = 0) {
    Random rng(seed);
    const std::string consonants = "bdfgklmnprtvz", vowels = "aeiou";
    Tokens words;
    std::unordered_set<std::string> seen;
    while (std::ssize(words) < n) {
        std::string w;
        for (i64 syllables = rng.randint(2, 4); syllables > 0; --syllables) {
            w += rng.choice(consonants);
            w += rng.choice(vowels);
        }
        if (seen.insert(w).second) words.push_back(w);
    }
    return words;
}

/// Zipf's law: the r-th most frequent word has weight 1/r^s. Returns the running totals of the
/// weights, which is what weighted_index() draws from.
inline std::vector<double> zipf_cum_weights(int n, double s = 1.0) {
    std::vector<double> cum;
    double total = 0;
    for (int r = 1; r <= n; ++r) cum.push_back(total += 1.0 / std::pow(r, s));
    return cum;
}

/// Draw i with a probability proportional to its weight: throw a dart at [0, total) and find the
/// stretch it lands in by binary search on the running totals.
inline std::size_t weighted_index(Random& rng, const std::vector<double>& cum) {
    const double dart = rng.random() * cum.back();
    return static_cast<std::size_t>(std::upper_bound(cum.begin(), cum.end() - 1, dart) - cum.begin());
}

struct SyntheticDoc {
    Tokens tokens;
    int topic = 0;
};
struct CorpusOptions {
    int vocab_size = 5000, seed = 0;
    int topics = 0;
    double topic_share = 0.3;  ///< with topics: how many of a document's words are topic words
    int mean_len = 60;
};
/// Documents whose words follow Zipf's law, as real text does. With topics > 0, a share of each
/// document's words comes from the vocabulary of its topic: per-shard statistics become skewed when
/// you route documents by topic.
inline std::vector<SyntheticDoc> synthetic_corpus(int n_docs, const CorpusOptions& opt = {}) {
    constexpr int TOPIC_WORDS = 200;
    Random rng(opt.seed);
    const Tokens vocab = make_vocab(opt.vocab_size + opt.topics * TOPIC_WORDS, opt.seed);  // topic words come last
    const std::vector<double> cum = zipf_cum_weights(opt.vocab_size), topic_cum = zipf_cum_weights(TOPIC_WORDS);
    std::vector<SyntheticDoc> docs;
    for (int d = 0; d < n_docs; ++d) {
        const int length = std::max(5, static_cast<int>(rng.lognormvariate(std::log(opt.mean_len), 0.5)));
        SyntheticDoc doc;
        if (opt.topics) doc.topic = static_cast<int>(rng.randrange(opt.topics));
        for (int i = 0; i < length; ++i) doc.tokens.push_back(vocab[weighted_index(rng, cum)]);
        if (opt.topics)
            for (std::string& word : doc.tokens)
                if (rng.random() < opt.topic_share)
                    word = vocab[opt.vocab_size + doc.topic * TOPIC_WORDS + weighted_index(rng, topic_cum)];
        docs.push_back(std::move(doc));
    }
    return docs;
}

/// Index the documents under the ids 0, 1, 2, ...
inline InvertedIndex build_index(const std::vector<SyntheticDoc>& docs) {
    InvertedIndex index;
    for (std::size_t i = 0; i < docs.size(); ++i) index.add_tokens(static_cast<int>(i), docs[i].tokens);
    return index;
}

}  // namespace search_geo
