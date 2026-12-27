/// Typeahead at work: a tiny trie you can check by eye, then 5,000 terms from a Zipf query log: nodes
/// visited with and without the cached lists, and the size of the trie and of a prefix table.
///
///     ./run search_geo/trie
#include "search_geo/trie.hpp"

using namespace search_geo;

int main() {
    print("1. A tiny trie, k = 3");
    TopKTrie trie(3);
    for (const Suggestion& s : std::vector<Suggestion>{{"system", 50},
                                                       {"systems", 20},
                                                       {"syntax", 35},
                                                       {"sync", 40},
                                                       {"symbol", 10},
                                                       {"search", 90},
                                                       {"sea", 30}})
        trie.set_count(s.term, s.count);
    for (const std::string prefix : {"s", "sy", "sys", "se"})
        print("   suggest({!r}) -> {}", prefix, trie.suggest(prefix));
    trie.increment("symbol", 45);
    print("   after symbol += 45: suggest('sy') -> {}", trie.suggest("sy"));

    print("\n2. 200,000 queries over 5,000 distinct terms (Zipf)");
    const Dict<std::string, i64> counts = tally(query_log(200'000));
    TopKTrie big(10);
    for (const auto& [term, count] : counts) big.set_count(term, count);
    const TopKTrie::Stats s = big.stats();
    print("   {:,} distinct terms -> {:,} trie nodes, {:,} cached entries ({:.1f} per node)", counts.size(), s.nodes,
          s.entries, static_cast<double>(s.entries) / s.nodes);
    for (const std::string prefix : {"b", "ba", "bar", "baro"}) {
        TopKTrie::Walk walk = big.suggest_uncached(prefix);
        walk.top.resize(std::min<std::size_t>(3, walk.top.size()));
        print("   prefix {:<7}: cached walk {} nodes, uncached walk {:>6,} nodes, top-3 {}", repr(prefix),
              prefix.size(), walk.visited, walk.top);
    }
    const PrefixHashTable table(big, 6);
    print("   prefix hash table (max_len 6): {:,} keys, {:,} entries", table.table.size(), table.entries());
}
