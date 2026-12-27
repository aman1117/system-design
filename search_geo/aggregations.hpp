#pragma once
/// @file
/// Facets and aggregations from scratch: doc values, and the distributed terms aggregation with its
/// shard_size error.
///
/// Builds:
///   - DocValues: the column a search engine keeps next to the inverted index. The inverted index
///     maps value -> documents (good for "which docs have brand=acme?"); doc values map document ->
///     value (good for "count matching docs per brand", sorting, and the values of every hit).
///     Values are stored as ordinals into a sorted dictionary, so a column costs
///     ceil(log2(cardinality)) bits per document, as in Lucene's SORTED doc values.
///   - facet_counts(): one pass over the matching doc ids, counting their ordinals.
///   - shard_top_terms() + terms_aggregation(): what Elasticsearch's `terms` aggregation does on a
///     sharded index. Each shard returns only its top `shard_size` (term, count) pairs; the
///     coordinator sums them and returns the top `size`. A term that is big overall but just below
///     the cut on some shards is undercounted or missing. The coordinator still knows a bound: a
///     shard that did not return term t has count(t) <= the smallest count it did return, so
///     true count <= reported + sum of those (`doc_count_error_upper_bound`).
///   - catalog(): products on topic-routed shards, where every shard has its own favourite brands
///     (correlated routing is what makes per-shard top lists disagree).
///
/// Key idea: an exact distributed top k over counts needs every shard's full histogram; sending only
/// a prefix (shard_size) is cheap and usually right, and the error is bounded, not zero.
///
///     ./run search_geo/aggregations

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/random.hpp"

namespace search_geo {

using namespace lab;

using Values = std::vector<std::string>;  ///< the field's value of every document
using Shards = std::vector<Values>;
using TermCount = std::pair<std::string, i64>;
using Counts = Dict<std::string, i64>;

/// A per-field column: ords[doc] is the position of the document's value in the sorted list of
/// distinct values.
struct DocValues {
    Values terms;
    std::vector<int> ords;

    explicit DocValues(const Values& values) : terms(values) {
        std::sort(terms.begin(), terms.end());
        terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
        for (const std::string& v : values)
            ords.push_back(static_cast<int>(std::lower_bound(terms.begin(), terms.end(), v) - terms.begin()));
    }

    int bits_per_doc() const { return std::max(1, static_cast<int>(std::ceil(std::log2(terms.size())))); }

    /// Bit-packed ordinals plus the dictionary (each term once, not once per document).
    i64 size_bytes() const {
        i64 dictionary = 0;
        for (const std::string& t : terms) dictionary += std::ssize(t);
        return (std::ssize(ords) * bits_per_doc() + 7) / 8 + dictionary;
    }

    /// How many of the matching documents have each value: count small integers in an array, and
    /// look the strings up only at the end.
    Counts facet_counts(const std::vector<int>& matching) const {
        std::vector<i64> count(terms.size());
        for (const int doc : matching) ++count[ords[doc]];
        Counts out;
        for (std::size_t o = 0; o < terms.size(); ++o)
            if (count[o]) out[terms[o]] = count[o];
        return out;
    }
};

/// Largest count first, ties in alphabetical order: Elasticsearch's default bucket order.
inline std::vector<TermCount> rank_terms(const Counts& counts) {
    std::vector<TermCount> out(counts.begin(), counts.end());
    std::sort(out.begin(), out.end(), [](const TermCount& a, const TermCount& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    return out;
}

struct ShardReply {
    std::vector<TermCount> top;
    bool truncated = false;  ///< the shard had more buckets than it returned
};
/// A shard's answer: its top shard_size buckets.
inline ShardReply shard_top_terms(const Values& values, std::size_t shard_size) {
    ShardReply r{rank_terms(tally(values)), false};
    r.truncated = r.top.size() > shard_size;
    if (r.truncated) r.top.resize(shard_size);
    return r;
}

struct Bucket {
    std::string term;
    i64 count = 0;  ///< as reported: never more than the true count
    i64 error = 0;  ///< doc_count_error_upper_bound: the true count is at most count + error
};
struct Aggregation {
    std::vector<Bucket> buckets;
    i64 other = 0;  ///< sum_other_doc_count: documents in none of the buckets
};
/// The coordinator's reduce: sum the shards' replies and keep the top `size` by reported count.
inline Aggregation terms_aggregation(const Shards& shards, std::size_t size, std::size_t shard_size) {
    shard_size = std::max(shard_size, size);  // Elasticsearch never uses less than size
    std::vector<ShardReply> replies;
    Counts summed;
    Aggregation r;
    for (const Values& values : shards) {
        replies.push_back(shard_top_terms(values, shard_size));
        r.other += std::ssize(values);
        for (const auto& [term, count] : replies.back().top) summed[term] += count;
    }
    std::vector<TermCount> best = rank_terms(summed);
    if (best.size() > size) best.resize(size);
    for (const auto& [term, count] : best) {
        i64 error = 0;
        for (const ShardReply& reply : replies) {
            const bool returned =
                std::any_of(reply.top.begin(), reply.top.end(), [&](const TermCount& t) { return t.first == term; });
            if (reply.truncated && !returned) error += reply.top.back().second;  // at most the smallest returned
        }
        r.buckets.push_back({term, count, error});
        r.other -= count;
    }
    return r;
}

/// Brute force: the full histogram of every shard, summed.
inline Counts full_histogram(const Shards& shards) {
    Counts counts;
    for (const Values& values : shards)
        for (const std::string& v : values) ++counts[v];
    return counts;
}
inline std::vector<TermCount> exact_terms(const Shards& shards, std::size_t size) {
    std::vector<TermCount> best = rank_terms(full_histogram(shards));
    if (best.size() > size) best.resize(size);
    return best;
}

/// The brand of every product, grouped by shard. Each shard is a market (topic routing): a share of
/// its products follow its own Zipf ranking of the brands, the rest the global Zipf ranking, so
/// global and per-shard top lists disagree.
inline Shards catalog(int n_docs, int n_shards, int n_brands, int seed, double local_share = 0.3) {
    Random rng(seed);
    Values brands;
    std::vector<double> cum;  // running totals of the Zipf weights 1, 1/2, 1/3, ...
    double total = 0;
    for (int i = 0; i < n_brands; ++i) {
        brands.push_back(f("brand{:04d}", i));
        cum.push_back(total += 1.0 / (i + 1));
    }
    const auto zipf_rank = [&] {
        return std::lower_bound(cum.begin(), cum.end() - 1, rng.random() * total) - cum.begin();
    };

    Shards shards;
    for (int s = 0; s < n_shards; ++s) {
        Values local_order = brands, values;
        rng.shuffle(local_order);
        for (int d = 0; d < n_docs / n_shards; ++d) {
            const Values& ranking = rng.random() < local_share ? local_order : brands;
            values.push_back(ranking[zipf_rank()]);
        }
        shards.push_back(std::move(values));
    }
    return shards;
}

struct Accuracy {
    bool same = false;         ///< the top `size` is identical to brute force
    i64 worst_undercount = 0;  ///< largest true count - reported count
    bool bound_held = true;    ///< reported <= true <= reported + error, in every bucket
};
inline Accuracy accuracy(const Shards& shards, std::size_t size, std::size_t shard_size) {
    const Counts truth = full_histogram(shards);
    std::vector<TermCount> reported;
    Accuracy a;
    for (const auto& [term, count, error] : terms_aggregation(shards, size, shard_size).buckets) {
        const i64 missing = truth.at(term) - count;
        a.worst_undercount = std::max(a.worst_undercount, missing);
        a.bound_held &= 0 <= missing && missing <= error;
        reported.push_back({term, count});
    }
    a.same = reported == exact_terms(shards, size);
    return a;
}

}  // namespace search_geo
