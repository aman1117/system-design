#pragma once
/// @file
/// Typeahead from scratch: a trie whose every node caches the top-k completions below it, a prefix
/// hash table (the trie flattened into a key-value store), and the cost of each.
///
/// Builds:
///   - TopKTrie: set_count / increment; suggest(prefix) walks len(prefix) nodes and returns the
///     cached list: O(len(prefix)) per keystroke, independent of how many terms share the prefix. An
///     update re-computes the cached lists on the path from the changed term back to the root, from
///     the children's caches (k * fanout work per level).
///   - suggest_uncached(prefix): the naive alternative (walk the whole subtree and sort), with the
///     number of nodes visited, so you can see why caching is the whole game.
///   - PrefixHashTable: prefix -> top-k for every prefix up to a maximum length; what you would put
///     in Redis/a KV store or ship to a CDN edge.
///   - query_log(): a synthetic Zipf-distributed query log to drive all of it.
///
/// Key idea: precompute the answer per prefix at write time (or in a batch/stream job), because a
/// keystroke must be answered in tens of milliseconds and the read:write ratio is enormous.
///
///     ./run search_geo/trie

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/random.hpp"
#include "search_geo/inverted_index.hpp"

namespace search_geo {

struct Suggestion {
    std::string term;
    i64 count = 0;

    friend bool operator==(const Suggestion&, const Suggestion&) = default;
    friend std::string repr(const Suggestion& s) { return "(" + lab::repr(s.term) + ", " + lab::repr(s.count) + ")"; }
};
/// Higher count first, then alphabetical: a total order, so results are deterministic.
inline bool more_popular(const Suggestion& a, const Suggestion& b) {
    return a.count != b.count ? a.count > b.count : a.term < b.term;
}
/// Sort by popularity and keep the first k.
inline std::vector<Suggestion> best_of(std::vector<Suggestion> all, int k) {
    std::sort(all.begin(), all.end(), more_popular);
    all.resize(std::min(all.size(), static_cast<std::size_t>(k)));
    return all;
}

class TopKTrie {
  public:
    struct Node {
        std::map<char, std::unique_ptr<Node>> children;
        i64 count = 0;                ///< above 0 exactly when a term ends here
        std::vector<Suggestion> top;  ///< cached: the best k completions in this subtree
    };

    explicit TopKTrie(int k = 5) : k(k) {}

    int k;
    Node root;
    Dict<std::string, i64> counts;

    /// Set a term's popularity (up or down), then repair the caches from the term up to the root.
    void set_count(const std::string& term, i64 count) {
        std::vector<Node*> path = {&root};  // path[i] is the node of the term's first i letters
        for (const char c : term) {
            std::unique_ptr<Node>& child = path.back()->children[c];
            if (!child) child = std::make_unique<Node>();
            path.push_back(child.get());
        }
        path.back()->count = count;
        counts[term] = count;
        for (std::size_t i = path.size(); i-- > 0;) _recompute(*path[i], term.substr(0, i));
    }
    void increment(const std::string& term, i64 by = 1) { set_count(term, counts.get(term) + by); }

    /// Refresh the cached list of one node, whose path from the root spells `prefix`: the best k of
    /// its own term (if one ends here) and of its children's cached lists, which must be up to date.
    /// Looking no deeper is enough: a term in the top k of this subtree has fewer than k terms ahead
    /// of it anywhere below, so it is in the top k of its child's subtree too. README section 9;
    /// graded by search_check.cpp section 3: "cached top-5 trie == brute force".
    void _recompute(Node& node, const std::string& prefix) {
        std::vector<Suggestion> candidates;
        for (const auto& [letter, child] : node.children)
            candidates.insert(candidates.end(), child->top.begin(), child->top.end());
        if (node.count > 0) candidates.push_back({prefix, node.count});
        node.top = best_of(std::move(candidates), k);
    }

    std::vector<Suggestion> suggest(const std::string& prefix) const {
        const Node* node = find(prefix);
        return node ? node->top : std::vector<Suggestion>();
    }

    struct Walk {
        std::vector<Suggestion> top;
        int visited = 0;  ///< trie nodes
    };
    /// Walk the whole subtree under the prefix, collect every term, sort: the cost grows with the
    /// number of terms that share the prefix.
    Walk suggest_uncached(const std::string& prefix) const {
        Walk r{{}, static_cast<int>(prefix.size())};
        const Node* start = find(prefix);
        if (!start) return r;
        std::vector<Suggestion> found;
        std::vector<std::pair<const Node*, std::string>> stack = {{start, prefix}};
        while (!stack.empty()) {
            const auto [node, spelled] = std::move(stack.back());
            stack.pop_back();
            ++r.visited;
            if (node->count > 0) found.push_back({spelled, node->count});
            for (const auto& [letter, child] : node->children) stack.push_back({child.get(), spelled + letter});
        }
        r.top = best_of(std::move(found), k);
        return r;
    }

    struct Stats {
        i64 nodes = 0, entries = 0;  ///< entries = cached suggestions: the memory price of caching
    };
    Stats stats() const {
        Stats s;
        std::vector<const Node*> stack = {&root};
        while (!stack.empty()) {
            const Node* node = stack.back();
            stack.pop_back();
            ++s.nodes;
            s.entries += std::ssize(node->top);
            for (const auto& [letter, child] : node->children) stack.push_back(child.get());
        }
        return s;
    }

  private:
    const Node* find(const std::string& prefix) const {
        const Node* node = &root;
        for (const char c : prefix) {
            const auto it = node->children.find(c);
            if (it == node->children.end()) return nullptr;
            node = it->second.get();
        }
        return node;
    }
};

/// prefix -> top-k for every prefix of 1 to max_len letters: one GET per keystroke. Rebuilt from the
/// trie (or by a batch job) rather than updated in place.
class PrefixHashTable {
  public:
    explicit PrefixHashTable(const TopKTrie& trie, std::size_t max_len = 8) : max_len_(max_len) {
        for (const auto& [term, count] : trie.counts)
            for (std::size_t n = 1; n <= std::min(term.size(), max_len); ++n)
                if (const std::string prefix = term.substr(0, n); !table.contains(prefix))
                    table[prefix] = trie.suggest(prefix);
    }

    Dict<std::string, std::vector<Suggestion>> table;

    /// Nothing means "prefix longer than the table covers: fall back to the trie".
    std::optional<std::vector<Suggestion>> suggest(const std::string& prefix) const {
        if (prefix.size() > max_len_) return std::nullopt;
        return table.get(prefix);
    }
    i64 entries() const {
        i64 n = 0;
        for (const auto& [prefix, top] : table) n += std::ssize(top);
        return n;
    }

  private:
    std::size_t max_len_;
};

/// A Zipf query stream: a few head queries are very popular, a long tail is rare.
inline std::vector<std::string> query_log(int n_queries, int n_terms = 5000, int seed = 0) {
    Random rng(seed);
    const Tokens terms = make_vocab(n_terms, seed + 100);
    const std::vector<double> cum = zipf_cum_weights(n_terms);
    std::vector<std::string> log;
    for (int i = 0; i < n_queries; ++i) log.push_back(terms[weighted_index(rng, cum)]);
    return log;
}

/// Look at every term: the answer that the caches must reproduce.
inline std::vector<Suggestion> brute_force(const Dict<std::string, i64>& counts, const std::string& prefix, int k) {
    std::vector<Suggestion> matching;
    for (const auto& [term, count] : counts)
        if (count > 0 && term.starts_with(prefix)) matching.push_back({term, count});
    return best_of(std::move(matching), k);
}

}  // namespace search_geo
