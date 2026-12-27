/// Correctness checks for everything in search_geo/: every clever index is compared with a brute-force
/// scan, a closed-form formula or an invariant, over many seeded random trials.
///
///   1. Inverted index: varint + delta round trips; intersections (linear, skips, galloping) == set
///      intersection; boolean and phrase queries == scanning every document; BM25 heap top-k and WAND
///      top-k == scoring every document and sorting; segments (refresh, updates, deletes, merges) ==
///      a fresh index of the live documents
///   2. Distributed search: scatter-gather top-k with global stats == one big index; local stats on
///      topic-routed shards do NOT (negative control); the fan-out tail matches 1 - (1 - p)^S; hedging
///      cuts p99; doc-values facets == counting the raw field; the sharded terms aggregation is exact
///      with full histograms, always within its reported error bound, and wrong with shard_size = size
///      (negative control)
///   3. Typeahead: the cached top-k trie == brute force over all terms after random increments AND
///      decrements; a naive cache that never recomputes goes stale (negative control); the prefix hash
///      table == the trie
///   4. Geospatial: geohash test vectors and precision table; decode error bound and prefix property;
///      neighbours tile a 3x3 block (also across the antimeridian); radius search via 3x3 and via an
///      exact cover == brute-force haversine filter; a single-cell search misses points (negative
///      control); quadtree range and kNN == brute force; Hilbert vs Z-order
///   5. Moving objects: the driver grid after thousands of moves == brute force for radius and kNN; the
///      measured cell-change rate == 4s/(pi c) - s^2/(pi c^2)
///
///     ./run search_geo/search_check
#include <map>

#include "common/check.hpp"
#include "search_geo/aggregations.hpp"
#include "search_geo/distributed_search.hpp"
#include "search_geo/driver_index.hpp"
#include "search_geo/geohash.hpp"
#include "search_geo/inverted_index.hpp"
#include "search_geo/quadtree.hpp"
#include "search_geo/space_curves.hpp"
#include "search_geo/trie.hpp"

using namespace search_geo;

Checks checks("Search & geo");

// ---------------------------------------------------------------- helpers and brute force

/// k different words out of the first `among` of the vocabulary.
Tokens some_words(Random& rng, const Tokens& vocab, i64 among, i64 k) {
    Tokens out;
    for (const i64 i : rng.sample_indices(among, k)) out.push_back(vocab[i]);
    return out;
}
DocIds ids_of(const std::vector<Hit>& hits) {
    DocIds out;
    for (const Hit& h : hits) out.push_back(h.doc);
    return out;
}
bool same_scores(const std::vector<Hit>& a, const std::vector<Hit>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const Hit& x, const Hit& y) { return std::abs(x.score - y.score) < 1e-9; });
}

/// Score EVERY document from its own term counts, sort, take k. No postings involved.
std::vector<Hit> brute_force_bm25(const std::vector<Dict<std::string, i64>>& counts, const Tokens& terms, int k) {
    const int n = static_cast<int>(counts.size());
    std::vector<int> length, df(terms.size());
    double total = 0;
    for (const auto& doc : counts) {
        length.push_back(0);
        for (const auto& [word, tf] : doc) length.back() += static_cast<int>(tf);
        total += length.back();
        for (std::size_t t = 0; t < terms.size(); ++t) df[t] += doc.contains(terms[t]);
    }
    std::vector<Hit> hits;
    for (int d = 0; d < n; ++d) {
        double score = 0;
        for (std::size_t t = 0; t < terms.size(); ++t)
            if (const auto tf = static_cast<int>(counts[d].get(terms[t])))
                score += bm25_term(tf, df[t], length[d], total / n, n);
        if (score > 0) hits.push_back({d, score});
    }
    std::sort(hits.begin(), hits.end(), Better());
    if (std::ssize(hits) > k) hits.resize(static_cast<std::size_t>(k));
    return hits;
}

/// Search for " new york " inside " to new york by train ": a phrase match is a contiguous run.
DocIds brute_force_phrase(const std::vector<std::string>& spaced_docs, const Tokens& phrase) {
    DocIds out;
    for (int d = 0; d < std::ssize(spaced_docs); ++d)
        if (contains(spaced_docs[d], " " + join(phrase, " ") + " ")) out.push_back(d);
    return out;
}

// ---------------------------------------------------------------- 1. inverted index

void check_compression(Random& rng, const InvertedIndex& index) {
    std::vector<u64> values = {0, 1, 127, 128, 255, 300, 16383, 16384, 1ULL << 31, 1ULL << 40};
    for (int i = 0; i < 2000; ++i) values.push_back(static_cast<u64>(rng.randrange(i64{1} << 35)));
    bool ok = true;
    for (const u64 v : values) {
        Bytes bytes;
        varint_encode(v, bytes);
        std::size_t pos = 0;
        ok &= varint_decode(bytes, pos) == v && pos == bytes.size();
    }
    checks.report("varint encode/decode round-trips", ok, "0, 127, 128, 2^31, 2^40 + 2,000 random");

    ok = true;
    double raw = 0, packed = 0;
    for (const auto& [term, p] : index.postings) {
        const Bytes bytes = encode_postings(p.docs, p.positions);
        ok &= decode_postings(bytes) == std::pair(p.docs, p.positions);
        packed += static_cast<double>(bytes.size());
        raw += static_cast<double>(raw_postings_bytes(p.positions));
    }
    checks.report(
        "delta+varint postings (ids, tf, positions) round-trip", ok,
        f("{:,} lists, {:.0f} KB -> {:.0f} KB, {:.2f}x", index.postings.size(), raw / 1e3, packed / 1e3, raw / packed));
}

void check_intersections(Random& rng) {
    const auto random_ids = [&](i64 most) {
        const i64 n = rng.randint(0, most);
        const std::vector<i64> picked = rng.sample_indices(5000, n);
        DocIds ids(picked.begin(), picked.end());
        std::sort(ids.begin(), ids.end());
        return ids;
    };
    bool ok = true;
    i64 steps[3] = {0, 0, 0};
    for (int trial = 0; trial < 300; ++trial) {
        const DocIds a = random_ids(60), b = random_ids(2500);
        DocIds truth;
        std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(truth));
        int i = 0;
        for (const auto intersect : {intersect_linear, intersect_skips, intersect_gallop}) {
            const Intersection r = intersect(a, b);
            ok &= r.docs == truth && intersect(b, a).docs == truth;
            steps[i++] += r.steps;
        }
    }
    checks.report("intersections (linear, skip pointers, galloping) == set intersection", ok,
                  f("300 pairs, steps {:,} / {:,} / {:,}", steps[0], steps[1], steps[2]));
}

void check_queries(Random& rng, const std::vector<SyntheticDoc>& docs, const InvertedIndex& index,
                   const Tokens& vocab) {
    std::vector<Dict<std::string, i64>> counts;  // words of each document
    std::vector<std::string> spaced;
    for (const SyntheticDoc& d : docs) {
        counts.push_back(tally(d.tokens));
        spaced.push_back(" " + join(d.tokens, " ") + " ");
    }

    bool ok = true;
    for (int q = 0; q < 300; ++q) {
        const Tokens must = some_words(rng, vocab, 300, rng.randint(0, 3));
        const Tokens should = some_words(rng, vocab, std::ssize(vocab), rng.randint(must.empty() ? 1 : 0, 3));
        const Tokens must_not = some_words(rng, vocab, 100, rng.randint(0, 2));
        DocIds want;
        for (int d = 0; d < std::ssize(docs); ++d) {
            const auto has = [&](const std::string& t) { return counts[d].contains(t); };
            const bool match = must.empty() ? std::any_of(should.begin(), should.end(), has)
                                            : std::all_of(must.begin(), must.end(), has);
            if (match && std::none_of(must_not.begin(), must_not.end(), has)) want.push_back(d);
        }
        ok &= index.boolean(must, should, must_not) == want;
    }
    checks.report("boolean must/should/must_not == scanning all docs", ok, "300 random queries");

    ok = true;
    int with_matches = 0;
    for (int q = 0; q < 300; ++q) {
        Tokens phrase;
        if (q % 2 == 0) {  // cut a phrase out of a document
            const Tokens& words = docs[rng.randrange(std::ssize(docs))].tokens;
            const i64 length = rng.randint(2, 3), start = rng.randrange(std::max<i64>(1, std::ssize(words) - length));
            phrase.assign(words.begin() + start, words.begin() + start + length);
        } else {
            phrase = some_words(rng, vocab, 40, 2);
        }
        const DocIds got = index.phrase(phrase);
        ok &= got == brute_force_phrase(spaced, phrase);
        with_matches += !got.empty();
    }
    checks.report("phrase queries via positions == scanning token sequences", ok,
                  f("300 phrases, {} with matches", with_matches));

    bool heap_ok = true, wand_ok = true;
    i64 scored = 0, matching = 0;
    for (int q = 0; q < 120; ++q) {
        const Tokens terms = some_words(rng, vocab, 600, rng.randint(1, 4));
        const std::vector<Hit> truth = brute_force_bm25(counts, terms, 10), got = index.top_k(terms, 10);
        heap_ok &= ids_of(got) == ids_of(truth) && same_scores(got, truth);
        const InvertedIndex::WandResult wand = index.top_k_wand(terms, 10);
        wand_ok &= ids_of(wand.hits) == ids_of(truth);
        scored += wand.scored;
        matching += std::ssize(index.boolean({}, terms));
    }
    checks.report("BM25 top-10 with a size-k heap == score every doc + sort", heap_ok, "120 queries");
    checks.report(
        "WAND top-10 == exhaustive top-10", wand_ok,
        f("WAND fully scored {:,} of {:,} matching docs, {:.0f}%", scored, matching, 100.0 * scored / matching));
}

void check_segments(Random& rng, const std::vector<SyntheticDoc>& docs, const Tokens& vocab) {
    SegmentedIndex seg(4, 3);
    const Tokens first_words(docs[0].tokens.begin(), docs[0].tokens.begin() + 2);
    seg.add(0, docs[0].tokens);
    const bool invisible = seg.search(first_words, 5).empty();
    seg.refresh();
    const DocIds after = ids_of(seg.search(first_words, 5));
    checks.report("near-real-time: a doc is searchable only after refresh()",
                  invisible && std::count(after.begin(), after.end(), 0) == 1);

    std::map<int, Tokens> live = {{0, docs[0].tokens}};
    for (int step = 1; step < 1500; ++step) {
        const int id = static_cast<int>(rng.randrange(600));
        if (rng.random() < 0.1 && !live.empty()) {
            const int victim = std::next(live.begin(), rng.below(std::ssize(live)))->first;
            seg.remove(victim);
            live.erase(victim);
        } else {
            live[id] = docs[rng.randrange(std::ssize(docs))].tokens;
            seg.add(id, live[id]);
        }
        if (step % 50 == 0) seg.refresh();
    }
    seg.refresh();
    InvertedIndex fresh;
    for (const auto& [id, tokens] : live) fresh.add_tokens(id, tokens);
    std::vector<Tokens> queries(60);
    for (Tokens& q : queries) q = some_words(rng, vocab, 400, rng.randint(1, 3));

    std::size_t tombstones = 0;
    for (const Segment& s : seg.segments) tombstones += s.deleted.size();
    const std::size_t n_segments = seg.segments.size();
    int skewed = 0;
    for (const Tokens& q : queries) skewed += !same_scores(seg.search(q, 10), fresh.top_k(q, 10));
    seg.force_merge();
    bool ok = seg.stats({}).n_docs == std::ssize(live);
    for (const Tokens& q : queries) {
        const std::vector<Hit> got = seg.search(q, 10);
        ok &= same_scores(got, fresh.top_k(q, 10));
        for (const Hit& h : got) ok &= std::abs(fresh.score_doc(h.doc, q, fresh.stats(q)) - h.score) < 1e-9;
    }
    checks.report("segments: adds, updates, deletes, merges, force_merge == fresh index", ok,
                  f("{} merges, {} live docs, 60 queries", seg.merges, live.size()));
    checks.report("deleted docs still count in df/N until merged (scores differ before)", skewed > 0,
                  f("{} tombstones in {} segments changed {}/60 top-10 score lists", tombstones, n_segments, skewed));
}

void check_inverted_index() {
    checks.section("1. Inverted index");
    Random rng(0);
    const std::vector<SyntheticDoc> docs = synthetic_corpus(2000, {.vocab_size = 1500, .seed = 11, .mean_len = 40});
    const InvertedIndex index = build_index(docs);
    const Tokens vocab = index.terms_by_df();
    check_compression(rng, index);
    check_intersections(rng);
    check_queries(rng, docs, index, vocab);
    check_segments(rng, docs, vocab);
}

// ---------------------------------------------------------------- 2. distributed search

void check_scatter_gather() {
    const std::vector<SyntheticDoc> docs =
        synthetic_corpus(2000, {.vocab_size = 1500, .seed = 5, .topics = 6, .topic_share = 0.35, .mean_len = 40});
    const InvertedIndex single = build_index(docs);
    Cluster by_hash(6), by_topic(6);
    for (int d = 0; d < std::ssize(docs); ++d) {
        by_hash.add(d, docs[d].tokens);
        by_topic.add(d, docs[d].tokens, docs[d].topic);
    }
    Random rng(3);
    const Tokens vocab = single.terms_by_df();
    bool same = true;
    int differ = 0;
    for (int i = 0; i < 100; ++i) {
        const Tokens q = some_words(rng, vocab, 1500, rng.randint(1, 3));
        const std::vector<Hit> truth = single.top_k(q, 10);
        same &= by_hash.search(q, 10) == truth && by_topic.search(q, 10) == truth;
        differ += ids_of(by_topic.search(q, 10, false)) != ids_of(truth);
    }
    checks.report("scatter-gather top-10 with global stats (DFS) == single index", same,
                  "100 queries x 2 routings, 6 shards");
    checks.report("negative control: local IDF on topic-routed shards changes the ranking", differ > 20,
                  f("{}/100 top-10 lists differ", differ));
}

void check_tail() {
    const int trials = 3000, shards = 16;
    const Fanout plain = simulate_fanout(shards, {.trials = trials, .seed = 16});
    const Fanout hedged = simulate_fanout(shards, {.trials = trials, .seed = 16, .hedge_after = 20.0});
    const auto slow_count =
        std::count_if(plain.latencies.begin(), plain.latencies.end(), [](double ms) { return ms > 40.0; });
    const double slow = static_cast<double>(slow_count) / trials, expect = p_any_slow(0.01, shards);
    const double sigma = std::sqrt(expect * (1 - expect) / trials);
    checks.report("fan-out tail: P(query slow) == 1 - (1 - p)^S", std::abs(slow - expect) < 3 * sigma,
                  f("S=16, p=1%: simulated {:.3f} vs formula {:.3f}", slow, expect));
    const double p99 = percentile_at_rank(plain.latencies, 99), hedged_p99 = percentile_at_rank(hedged.latencies, 99);
    const double extra = static_cast<double>(hedged.extra) / (shards * trials);
    checks.report("hedged requests (re-send after 20 ms) cut p99", hedged_p99 < 0.5 * p99 && extra < 0.05,
                  f("p99 {:.0f} -> {:.0f} ms for {:.1f}% extra requests", p99, hedged_p99, 100 * extra));
}

void check_aggregations() {
    std::vector<Shards> catalogs;
    for (int seed = 0; seed < 10; ++seed) catalogs.push_back(catalog(40'000, 8, 500, seed));
    Values values, matching_values;
    for (const Values& shard : catalogs[0]) values.insert(values.end(), shard.begin(), shard.end());
    std::vector<int> matching;
    for (int d = 0; d < std::ssize(values); ++d)
        if (d % 7 == 0 || d % 7 == 3) matching.push_back(d), matching_values.push_back(values[d]);
    const DocValues column(values);
    checks.report(
        "doc values facet counts == counting the raw field of every matching doc",
        column.facet_counts(matching) == tally(matching_values),
        f("{:,} docs, {} values, {} bits per doc", matching.size(), column.terms.size(), column.bits_per_doc()));

    const bool exact_full =
        std::all_of(catalogs.begin(), catalogs.end(), [](const Shards& c) { return accuracy(c, 10, 500).same; });
    checks.report("terms aggregation with shard_size >= distinct values == brute force", exact_full,
                  "10 catalogs, 8 topic-routed shards, size 10");

    bool held = true;
    std::map<int, int> exact;
    i64 worst = 0;
    for (const int shard_size : {10, 25, 100})
        for (const Shards& c : catalogs) {
            const Accuracy a = accuracy(c, 10, static_cast<std::size_t>(shard_size));
            held &= a.bound_held;
            exact[shard_size] += a.same;
            if (shard_size == 10) worst = std::max(worst, a.worst_undercount);
        }
    checks.report("every bucket: reported <= true count <= reported + doc_count_error_upper_bound", held,
                  "shard_size 10, 25, 100 x 10 catalogs");
    checks.report(
        "negative control: shard_size = size gets the top 10 wrong; the default size * 1.5 + 10 = 25 fixes most",
        exact[10] == 0 && exact[25] >= 6,
        f("top 10 identical in {}/10, {}/10, {}/10 catalogs at shard_size 10, 25, 100; worst undercount {} at 10",
          exact[10], exact[25], exact[100], worst));
}

// ---------------------------------------------------------------- 3. typeahead

/// Negative control: the "obvious" incremental cache. On an update it fixes the term's own entry in
/// each ancestor's list but never pulls in terms that were not cached, so a decrement leaves a hole
/// that the rightful replacement never fills.
class StaleTrie : public TopKTrie {
  public:
    using TopKTrie::TopKTrie;
    void set_count(const std::string& term, i64 count) {
        Node* node = &root;
        patch(*node, term, count);
        for (const char c : term) {
            std::unique_ptr<Node>& child = node->children[c];
            if (!child) child = std::make_unique<Node>();
            node = child.get();
            patch(*node, term, count);
        }
        node->count = count;
        counts[term] = count;
    }

  private:
    void patch(Node& node, const std::string& term, i64 count) const {
        std::erase_if(node.top, [&](const Suggestion& s) { return s.term == term; });
        if (count) node.top.push_back({term, count});
        node.top = best_of(std::move(node.top), k);
    }
};

void check_typeahead() {
    checks.section("3. Typeahead");
    Random rng(4);
    Dict<std::string, i64> counts = tally(query_log(20000, 2000, 2));
    TopKTrie trie(5);
    StaleTrie stale(5);
    for (const auto& [term, count] : counts) trie.set_count(term, count), stale.set_count(term, count);
    std::vector<std::string> terms = counts.keys();
    std::sort(terms.begin(), terms.end());
    std::set<std::string> prefixes;
    for (const std::string& t : terms)
        for (const std::size_t n : {1, 2, 3}) prefixes.insert(t.substr(0, n));

    bool ok = true;
    int stale_wrong = 0;
    for (int step = 0; step < 3000; ++step) {
        const std::string& term = rng.choice(terms);
        i64& count = counts.at(term);
        if (rng.random() < 0.3) count = std::max<i64>(0, count - rng.randint(1, 50));
        else count += rng.randint(1, 30);
        trie.set_count(term, count);
        stale.set_count(term, count);
        if (step % 1000 != 999) continue;
        for (const std::string& p : prefixes) {
            const std::vector<Suggestion> truth = brute_force(counts, p, 5);
            ok &= trie.suggest(p) == truth;
            stale_wrong += stale.suggest(p) != truth;
        }
    }
    checks.report("cached top-5 trie == brute force after 3,000 increments/decrements", ok,
                  f("{:,} prefixes checked 3 times", prefixes.size()));
    ok = std::all_of(prefixes.begin(), prefixes.end(),
                     [&](const std::string& p) { return trie.suggest_uncached(p).top == trie.suggest(p); });
    checks.report("uncached subtree walk == cached answer", ok);
    checks.report("negative control: incremental cache without recompute goes stale", stale_wrong > 0,
                  f("{:,} of {:,} prefix answers wrong", stale_wrong, 3 * prefixes.size()));
    const PrefixHashTable table(trie, 4);
    ok = std::all_of(prefixes.begin(), prefixes.end(),
                     [&](const std::string& p) { return table.suggest(p) == trie.suggest(p); });
    checks.report("prefix hash table == trie (and defers long prefixes to it)", ok && !table.suggest("abcdefgh"),
                  f("{:,} keys", table.table.size()));
}

// ---------------------------------------------------------------- 4. geospatial

/// On both sides of the equator, the prime meridian and the antimeridian, so edge cases are exercised.
const std::vector<LatLng> CITIES = {{48.8566, 2.3522},     // Paris
                                    {1.3521, 103.8198},    // Singapore
                                    {-23.5505, -46.6333},  // Sao Paulo
                                    {69.6492, 18.9553},    // Tromso
                                    {-16.8, 179.999},      // Fiji (antimeridian)
                                    {-0.18, -78.47},       // Quito (equator)
                                    {51.4779, 0.0}};       // Greenwich

std::vector<LatLng> points_around_cities(int n, int seed) {
    Random rng(seed);
    std::vector<LatLng> points;
    for (int i = 0; i < n; ++i) {
        const LatLng& city = CITIES[i % CITIES.size()];
        const double lat = city.lat + rng.gauss(0, 0.08);
        const double lng = wrap_lng(city.lng + rng.gauss(0, 0.08) / std::max(0.2, std::cos(radians(city.lat))));
        points.push_back({std::clamp(lat, -89.9, 89.9), lng});
    }
    return points;
}

void check_geohash_codec(Random& rng) {
    const Decoded ezs42 = decode("ezs42");
    checks.report("geohash test vectors (u4pruydqqvj, ezs42)", encode(57.64911, 10.40744, 11) == "u4pruydqqvj" &&
                                                                   std::abs(ezs42.lat - 42.605) < 0.01 &&
                                                                   std::abs(ezs42.lng + 5.603) < 0.01);
    const CellSize five = cell_size_m(5), six = cell_size_m(6);
    checks.report("precision table at the equator",
                  std::abs(five.width - 4890) < 50 && std::abs(five.height - 4890) < 50 &&
                      std::abs(six.width - 1220) < 15 && std::abs(six.height - 611) < 5,
                  f("len 5: {:.2f} x {:.2f} km, len 6: {:.2f} x {:.2f} km", five.width / 1e3, five.height / 1e3,
                    six.width / 1e3, six.height / 1e3));

    bool ok = true;
    for (int i = 0; i < 1000; ++i) {
        const double lat = rng.uniform(-90, 90), lng = rng.uniform(-180, 180);
        const std::string full = encode(lat, lng, 12);
        for (int p = 1; p <= 12; ++p) {
            const std::string hash = encode(lat, lng, p);
            const Decoded c = decode(hash);
            ok &= full.starts_with(hash) && std::abs(lat - c.lat) <= c.lat_err && std::abs(lng - c.lng) <= c.lng_err;
        }
    }
    checks.report("decode within the cell error bound; shorter hash is a prefix", ok, "1,000 points x 12 precisions");

    struct Sample {
        double lat, lng;
        int precision;
    };
    std::vector<Sample> samples;
    for (int i = 0; i < 500; ++i) {
        const double lat = rng.uniform(-80, 80), lng = rng.uniform(-180, 180);
        samples.push_back({lat, lng, static_cast<int>(rng.randint(1, 9))});
    }
    for (int p = 2; p <= 8; ++p) samples.push_back({-16.8, 179.999, p});
    ok = true;
    for (const Sample& s : samples) {
        const std::string hash = encode(s.lat, s.lng, s.precision);
        const CellSize size = cell_size_deg(s.precision);
        const Box here = bbox(hash);
        const Neighbors around = neighbors(hash);
        for (const Direction& d : DIRECTIONS) {
            const std::optional<std::string>& there = around.at(d.name);
            const double lat_lo = here.lat_lo + d.north * size.height, lng_lo = here.lng_lo + d.east * size.width;
            if (there)
                ok &= std::abs(bbox(*there).lat_lo - lat_lo) < 1e-9 &&
                      std::abs(wrap_lng(bbox(*there).lng_lo - lng_lo)) < 1e-9;
            else ok &= lat_lo + size.height > 90.0 || lat_lo < -90.0;  // only legitimate beyond a pole
        }
    }
    checks.report("8 neighbours tile a 3x3 block, wrapping at +-180 deg", ok,
                  "500 random cells + Fiji at precisions 2-8");
}

void check_radius_search(Random& rng) {
    const std::vector<LatLng> points = points_around_cities(5000, 1);
    const GeohashIndex index(points);
    bool ok_3x3 = true, ok_cover = true;
    std::size_t found_in_own_cell = 0, all_true = 0, read_3x3 = 0, read_cover = 0;
    for (int i = 0; i < 140; ++i) {
        const LatLng& city = CITIES[i % CITIES.size()];
        const double lat = city.lat + rng.gauss(0, 0.05), lng = wrap_lng(city.lng + rng.gauss(0, 0.05));
        const double r = rng.choice(std::vector<double>{200, 500, 1000, 3000, 8000});
        std::vector<int> truth;
        for (int id = 0; id < std::ssize(points); ++id)
            if (haversine_m(lat, lng, points[id].lat, points[id].lng) <= r) truth.push_back(id);
        const int p = choose_precision(lat, r);
        const GeohashIndex::Result block = index.radius(lat, lng, r), cover = index.radius(lat, lng, r, p + 1);
        ok_3x3 &= block.ids == truth;
        ok_cover &= cover.ids == truth;
        read_3x3 += block.candidates;
        read_cover += cover.candidates;
        found_in_own_cell += index.query_cells(lat, lng, r, {encode(lat, lng, p)}).ids.size();
        all_true += truth.size();
    }
    checks.report("radius search via 3x3 geohash cells == brute-force haversine", ok_3x3,
                  f("140 queries, 5,000 points, {:,} candidates examined", read_3x3));
    checks.report(
        "radius search via exact cover one level finer == brute force", ok_cover,
        f("{:,} candidates examined ({:.1f}x fewer than 3x3)", read_cover, static_cast<double>(read_3x3) / read_cover));
    checks.report("negative control: searching only the query's own cell misses points", found_in_own_cell < all_true,
                  f("recall {:.2f} ({:,} points missed)", static_cast<double>(found_in_own_cell) / all_true,
                    all_true - found_in_own_cell));
}

void check_quadtree(Random& rng) {
    std::map<int, XY> points;
    QuadTree tree({0, 0, 100, 100}, 8);
    for (const XY& p : clustered_points(5000, 3)) {
        const int id = static_cast<int>(points.size());
        points[id] = p;
        tree.insert(id, p);
    }
    for (int id = 0; id < 5000; id += 7) {  // move some points, delete others
        if (id % 2) {
            tree.remove(id);
            points.erase(id);
        } else {
            const double x = rng.uniform(0, 99.9), y = rng.uniform(0, 99.9);
            points[id] = {x, y};
            tree.insert(id, points[id]);
        }
    }
    const auto matching = [&](auto test) {
        std::vector<int> ids;
        for (const auto& [id, p] : points)
            if (test(p)) ids.push_back(id);
        return ids;
    };
    bool ok_range = true, ok_knn = true;
    for (int q = 0; q < 200; ++q) {
        const double x0 = rng.uniform(0, 90), y0 = rng.uniform(0, 90), x1 = x0 + rng.uniform(0.5, 10),
                     y1 = y0 + rng.uniform(0.5, 10);
        const Rect rect{x0, y0, x1, y1};
        ok_range &= tree.range_rect(rect).ids == matching([&](const XY& p) { return rect.contains(p); });
        const double cx = rng.uniform(0, 100), cy = rng.uniform(0, 100), r = rng.uniform(0.2, 5);
        const auto distance = [&](const XY& p) { return std::hypot(p.x - cx, p.y - cy); };
        ok_range &= tree.range_circle({cx, cy}, r).ids == matching([&](const XY& p) { return distance(p) <= r; });
        const int k = rng.choice(std::vector<int>{1, 5, 20});
        std::vector<std::pair<double, int>> all;
        for (const auto& [id, p] : points) all.push_back({distance(p), id});
        std::sort(all.begin(), all.end());
        const auto hits = tree.knn({cx, cy}, k).hits;
        ok_knn &= std::ssize(hits) == k;
        for (std::size_t i = 0; i < hits.size(); ++i) ok_knn &= hits[i] == std::pair(all[i].second, all[i].first);
    }
    const QuadTree::Stats s = tree.stats();
    checks.report("quadtree rect + circle range == brute force (after moves and deletes)", ok_range,
                  f("{:,} points, {:,} leaves, depth {}", points.size(), s.leaves, s.depth));
    checks.report("quadtree best-first kNN == brute-force sort", ok_knn, "200 queries, k in {1, 5, 20}");
}

void check_curves() {
    const int n = 1 << 5;
    bool ok = true;
    std::vector<i64> keys;
    for (int x = 0; x < n; ++x)
        for (int y = 0; y < n; ++y) {
            keys.push_back(hilbert_index(x, y, 5));
            ok &= hilbert_xy(keys.back(), 5) == GridCell(x, y) && z_xy(z_index(x, y, 5), 5) == GridCell(x, y);
        }
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < n * n; ++i) ok &= keys[i] == i;
    const Jumps hilbert = max_jump(5, hilbert_xy), z = max_jump(5, z_xy);
    const double z_ranges = mean_ranges(z_index, 6, 8, 100), hilbert_ranges = mean_ranges(hilbert_index, 6, 8, 100);
    checks.report("Hilbert: bijection, every step to an adjacent cell, fewer key ranges",
                  ok && hilbert.count == 0 && hilbert_ranges < z_ranges,
                  f("8x8 query on 64x64: Hilbert {:.1f} vs Z-order {:.1f} ranges", hilbert_ranges, z_ranges));
    checks.report("negative control: Z-order (geohash order) jumps between non-adjacent cells", z.count > 0,
                  f("{} of {} steps jump, up to {} cells", z.count, n * n - 1, z.longest));
}

// ---------------------------------------------------------------- 5. moving objects

void check_drivers() {
    checks.section("5. Moving objects (driver grid)");
    GridIndex grid = simulate(0.5, {.drivers = 4000, .ticks = 5, .city_km = 30.0, .seed = 6});
    Random rng(8);
    for (int i = 0; i < 2000; ++i) {  // some go offline, some come back
        const int id = static_cast<int>(rng.randrange(4500));
        if (grid.drivers.contains(id) && rng.random() < 0.3) {
            grid.remove(id);
        } else {
            const double x = rng.uniform(0, 30), y = rng.uniform(0, 30);
            grid.update(id, x, y);
        }
    }
    bool ok_radius = true, ok_knn = true;
    i64 examined = 0;
    for (int q = 0; q < 200; ++q) {
        const double x = rng.uniform(0, 30), y = rng.uniform(0, 30), r = rng.uniform(0.1, 3);
        std::vector<std::pair<double, int>> all;  // (distance, id), nearest first
        for (const auto& [id, p] : grid.drivers) all.push_back({std::hypot(p.x - x, p.y - y), id});
        std::sort(all.begin(), all.end());
        std::vector<int> within;
        for (const auto& [distance, id] : all)
            if (distance <= r) within.push_back(id);
        std::sort(within.begin(), within.end());
        const GridIndex::Found near = grid.radius(x, y, r);
        examined += near.examined;
        ok_radius &= near.ids == within;
        const int k = rng.choice(std::vector<int>{1, 5, 10});
        const auto hits = grid.knn(x, y, k).hits;
        ok_knn &= std::ssize(hits) == k;
        for (std::size_t i = 0; i < hits.size(); ++i) ok_knn &= hits[i] == std::pair(all[i].second, all[i].first);
    }
    checks.report("grid radius search == brute force after moves, removals, re-adds", ok_radius,
                  f("{:,} drivers, 200 queries, {:.0f} examined per query", grid.drivers.size(), examined / 200.0));
    checks.report("grid ring-search kNN == brute-force sort", ok_knn, "200 queries, k in {1, 5, 10}");

    const GridIndex g = simulate(0.5, {.drivers = 5000, .ticks = 12, .seed = 7});
    const double rate = static_cast<double>(g.cell_changes) / g.updates, expect = p_cross_formula(0.04, 0.5);
    const double sigma = std::sqrt(expect * (1 - expect) / g.updates);
    checks.report("cell changes per update == 4s/(pi c) - s^2/(pi c^2)", std::abs(rate - expect) < 4 * sigma,
                  f("s=40 m, c=500 m: simulated {:.4f} vs formula {:.4f}, {:,} updates", rate, expect, g.updates));
}

int main() {
    check_inverted_index();
    checks.section("2. Distributed search");
    check_scatter_gather();
    check_tail();
    check_aggregations();
    check_typeahead();
    checks.section("4. Geospatial");
    Random rng(9);
    check_geohash_codec(rng);
    check_radius_search(rng);
    check_quadtree(rng);
    check_curves();
    check_drivers();
    return checks.finish();
}
