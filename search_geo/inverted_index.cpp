/// The inverted index at work: the analyzer and boolean, phrase and BM25 queries on 14 sentences,
/// then a 20,000-document corpus: how small the postings get, how many steps an intersection takes,
/// how many documents WAND can skip, and what refreshes, deletes and merges do to the segments.
///
///     ./run search_geo/inverted_index
#include "search_geo/inverted_index.hpp"

using namespace search_geo;

void show_tiny_index() {
    print("1. The analyzer and a tiny index of {} sample documents", SAMPLE_DOCS.size());
    InvertedIndex small;
    for (std::size_t i = 0; i < SAMPLE_DOCS.size(); ++i) small.add(static_cast<int>(i), SAMPLE_DOCS[i]);
    print("   tokenize('The servers are checking health') -> {}", tokenize("The servers are checking health"));
    for (const std::string term : {"serv", "index", "load"}) {
        const Postings& p = small.postings.at(term);
        print("   postings[{!r}] = {}  positions = {}", term, p.docs, p.positions);
    }
    print("   must=[load, serv]          -> {}", small.boolean({"load", "serv"}));
    print("   should=[geohash, quadtree] -> {}", small.boolean({}, {"geohash", "quadtree"}));
    print("   must=[serv] must_not=[health] -> {}", small.boolean({"serv"}, {}, {"health"}));
    print("   phrase 'load balancer'     -> {}", small.phrase(tokenize("load balancer")));
    print("   phrase 'balancer load'     -> {}", small.phrase(tokenize("balancer load")));
    const Tokens query = tokenize("inverted index search");
    std::vector<std::pair<int, double>> top;
    for (const Hit& h : small.top_k(query, 3)) top.push_back({h.doc, round_to(h.score, 3)});
    print("   BM25 top-3 for {} -> {}", query, top);
}

void show_compression(const InvertedIndex& index, const Tokens& vocab) {
    print("\n2. A 20,000-document Zipf corpus: postings compression");
    const InvertedIndex::Sizes s = index.compressed_size();
    i64 postings = 0, packed = 0;
    for (const auto& [term, p] : index.postings) {
        postings += std::ssize(p.docs);
        packed += block_packed_bytes(p.docs);
    }
    const auto ratio = [](i64 before, i64 after) { return static_cast<double>(before) / after; };
    print("   {:,} docs, {:,} tokens, {:,} terms, {:,} postings", index.n_docs(), index.total_len,
          index.postings.size(), postings);
    print("   doc ids only     : raw {:.2f} MB -> delta+varint {:.2f} MB ({:.2f}x, {:.1f} bits/posting)",
          s.raw_ids / 1e6, s.packed_ids / 1e6, ratio(s.raw_ids, s.packed_ids), 8 * ratio(s.packed_ids, postings));
    print("   with tf+positions: raw {:.2f} MB -> {:.2f} MB ({:.2f}x)", s.raw / 1e6, s.packed / 1e6,
          ratio(s.raw, s.packed));
    for (const int rank : {1, 10, 100, 1000}) {
        const DocIds& docs = index.docs(vocab[rank - 1]);
        const i64 df = std::ssize(docs);
        print("   rank {:>4} term, df={:>6,}: varint {:5.2f}, 128-block bit-packed {:5.2f} bits per doc id (raw: 32)",
              rank, df, 8 * ratio(doc_id_bytes(docs), df), 8 * ratio(block_packed_bytes(docs), df));
    }
    print("   all doc ids bit-packed: {:.2f} MB ({:.2f}x)", packed / 1e6, ratio(s.raw_ids, packed));
}

void show_intersections(const InvertedIndex& index, const Tokens& vocab) {
    print("\n3. Intersections: steps for a rare term AND a common term");
    const DocIds &common = index.docs(vocab[9]), &rare = index.docs(vocab[999]);
    const auto show = [&](const std::string& name, const Intersection& r) {
        print("   {:<7} |rare|={:,} |common|={:,} -> {} hits, {:,} steps", name, rare.size(), common.size(),
              r.docs.size(), r.steps);
    };
    show("linear", intersect_linear(rare, common));
    show("skips", intersect_skips(rare, common));
    show("gallop", intersect_gallop(rare, common));
}

void show_wand(const InvertedIndex& index, const Tokens& vocab) {
    print("\n4. Top-10 BM25: exhaustive term-at-a-time vs WAND");
    Random rng(7);
    i64 matching = 0, scored = 0;
    for (int q = 0; q < 50; ++q) {
        const std::string common = vocab[rng.randrange(0, 50)], rarer = vocab[rng.randrange(200, 3000)];
        scored += index.top_k_wand({common, rarer}, 10).scored;
        matching += std::ssize(index.boolean({}, {common, rarer}));
    }
    print("   50 two-term queries (one common + one rarer term): {:,} matching docs, WAND fully scored {:,} ({:.1f}%)",
          matching, scored, 100.0 * scored / matching);
}

void show_segments(const std::vector<SyntheticDoc>& corpus) {
    print("\n5. Segments: refresh, delete, merge");
    SegmentedIndex index(6, 4);
    for (int i = 0; i < 3000; ++i) {
        index.add(i, corpus[i].tokens);
        if (i % 200 == 199) index.refresh();
    }
    for (int i = 0; i < 3000; i += 10) index.add(i, corpus[3000 + i].tokens);
    index.refresh();
    std::vector<int> sizes;
    std::size_t deleted = 0;
    for (const Segment& s : index.segments) {
        sizes.push_back(s.live());
        deleted += s.deleted.size();
    }
    std::sort(sizes.rbegin(), sizes.rend());
    print("   3,000 adds (refresh every 200) + 300 updates -> {} segments (live docs {}), {} merges rewrote {:,} docs",
          index.segments.size(), sizes, index.merges, index.docs_rewritten);
    print("   tombstoned docs still inside segments: {}; N used by BM25 = {:,} (live docs: 3,000)", deleted,
          index.stats({}).n_docs);
    index.force_merge();
    print("   after force_merge: {} segment, N = {:,}", index.segments.size(), index.stats({}).n_docs);
}

int main() {
    show_tiny_index();
    const std::vector<SyntheticDoc> corpus = synthetic_corpus(20000, {.vocab_size = 5000, .seed = 1});
    const InvertedIndex index = build_index(corpus);
    const Tokens vocab = index.terms_by_df();
    show_compression(index, vocab);
    show_intersections(index, vocab);
    show_wand(index, vocab);
    show_segments(corpus);
}
