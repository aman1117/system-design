/// One tiny trace of 18 letters through every policy of policies.hpp, with room for 3 keys.
///
///     ./run caching/policies
#include "caching/policies.hpp"

#include "common/text.hpp"

using namespace caching;

int main() {
    const std::string letters = "ABCABDADBCEAFAGAHA";
    const std::vector<Key> trace(letters.begin(), letters.end());  // the key of a letter is its character code
    print("Trace: {} (capacity 3)\n", join(utf8_chars(letters), " "));

    for (const std::string& name : POLICY_NAMES) {
        const auto cache = make(name, 3, trace);
        std::string marks;
        for (const Key key : trace) marks += cache->access(key) ? 'H' : '.';
        std::vector<std::string> resident;
        for (const Key key : cache->keys()) resident.emplace_back(1, static_cast<char>(key));
        print("  {:10} {}  hits {:2d}/{}  resident {}", name, marks, std::count(marks.begin(), marks.end(), 'H'),
              trace.size(), resident);
    }
    print("\nH = hit, . = miss. Belady (the clairvoyant optimum) bounds every other row.");
}
