/// How uniform is each hash on structured keys, and when do fingerprints collide?
///
///     ./run probabilistic/hashing
#include "probabilistic/hashing.hpp"

using namespace probabilistic;

int main() {
    const u64 n = 100'000, buckets = 256;
    struct Row {
        std::string name;
        std::vector<u64> hashes;
    };
    // The identity is what std::hash<int> does in the standard libraries of GCC and Clang.
    std::vector<Row> rows = {{"identity hash, keys 0, 1, 2, ...", {}},
                             {"identity hash, keys 0, 256, 512, ...", {}},
                             {"splitmix64, keys 0, 256, 512, ...", {}},
                             {"hash64(\"user-<i>\") (BLAKE2b)", {}}};
    for (u64 i = 0; i < n; ++i) {
        rows[0].hashes.push_back(i);
        rows[1].hashes.push_back(i * 256);
        rows[2].hashes.push_back(splitmix64(i * 256));
        rows[3].hashes.push_back(hash64("user-" + std::to_string(i)));
    }

    print("{:,} keys into {} buckets; chi-square vs uniform (df = {}; a good hash stays below {:.0f}):", n, buckets,
          buckets - 1, chi_square_critical(buckets - 1));
    for (const Row& r : rows)
        print("  {:<36} chi-square = {:>12,.0f}", r.name, chi_square_uniform(bucket_counts(r.hashes, buckets)));
    print("  (the first row is 'too perfect': identity hashing only works on friendly keys)");

    print("\nBirthday bound: P(any collision) among n random hashes");
    for (const int bits : {32, 64})
        for (const i64 items : {10'000, 100'000, 1'000'000, 1'000'000'000})
            print("  {}-bit, n = {:>13,}: {:.3g}", bits, items,
                  birthday_collision_probability(static_cast<double>(items), bits));
}
