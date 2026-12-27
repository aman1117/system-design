/// MinHash accuracy, SimHash distances and the LSH S-curve on near-duplicates of one document.
///
///     ./run probabilistic/minhash
#include "probabilistic/minhash.hpp"

using namespace probabilistic;

int main() {
    Random rng(11);
    const MinHash minhash(128, 1);
    const std::string base = random_document(rng);
    const std::set<u64> base_set = shingles(base);
    const Features base_words = features(base);

    print("MinHash (k = 128, std error <= 0.044) on near-duplicates of a 200-word document;");
    print("SimHash on word counts, with the predicted Hamming distance 64 * angle / pi:");
    for (const int edits : {0, 2, 5, 10, 20, 50}) {
        const std::string other = mutate(base, edits, rng);
        const std::set<u64> other_set = shingles(other);
        const Features words = features(other);
        print(
            "  {:>2} words changed: exact J = {:.3f}  MinHash = {:.3f}  SimHash Hamming = {:>2} / 64 (predicted "
            "{:4.1f})",
            edits, jaccard(base_set, other_set),
            MinHash::estimate(minhash.signature(base_set), minhash.signature(other_set)),
            hamming(simhash(base_words), simhash(words)), 64 * expected_bit_difference(base_words, words));
    }
    const std::string unrelated = random_document(rng);
    const Features words = features(unrelated);
    print(
        "  unrelated doc:   exact J = {:.3f}                  SimHash Hamming = {} / 64 (predicted {:4.1f}; cosine "
        "{:.2f}: common words are shared)",
        jaccard(base_set, shingles(unrelated)), hamming(simhash(base_words), simhash(words)),
        64 * expected_bit_difference(base_words, words), cosine(base_words, words));

    print("\nLSH S-curve, b = 20 bands x r = 5 rows: P(candidate) = 1 - (1 - s^5)^20");
    for (const double s : {0.2, 0.4, 0.5, 0.6, 0.8, 0.9})
        print("  s = {:.1f}: {:.3f}", s, candidate_probability(s, 20, 5));
    print("  threshold ~ (1/b)^(1/r) = {:.3f}", lsh_threshold(20, 5));
}
