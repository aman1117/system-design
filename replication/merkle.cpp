/// How much two replicas of 100,000 keys must exchange to find 0 to 1,000 differences with a Merkle
/// tree (merkle.hpp), against sending one hash per key.
///
///     ./run replication/merkle
#include "replication/merkle.hpp"

using namespace replication;

int main() {
    const int n = 100'000;
    print("Two replicas of {:,} keys; Merkle tree depth 14 (16,384 leaves)\n", n);
    print("  {:>9} {:>6} {:>11} {:>9}   vs naive {:,} key hashes", "differing", "rounds", "hashes sent", "keys sent",
          n);
    for (const int d : {0, 1, 10, 100, 1000}) {
        const auto [a, b] = make_replicas(n, d, d);
        const Diff found = diff(MerkleTree(a, 14), MerkleTree(b, 14));
        print("  {:>9} {:>6} {:>11,} {:>9,}   found {} differing keys", d, found.rounds, found.hashes, found.keys_sent,
              found.keys.size());
    }
}
