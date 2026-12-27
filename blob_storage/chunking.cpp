/// Cut 1 MiB of text with four chunkers, then edit it and see how many bytes a deduplicating store
/// already has (chunking.hpp explains the chunkers).
///
///     ./run blob_storage/chunking
#include "blob_storage/chunking.hpp"

#include "common/check.hpp"

using namespace blob_storage;

int main() {
    const Bytes data = make_corpus(1 << 20);
    print("Corpus: {:,} bytes of text-like data (target average chunk 8 KiB, min 2 KiB, max 64 KiB)\n", data.size());
    print("  {:<12}{:>8}{:>8}{:>8}{:>7}{:>7}", "chunker", "chunks", "mean", "stdev", "min", "max");
    std::vector<std::set<std::string>> stored;  // what the store has after the first version, per chunker
    for (const auto& [name, chunk] : CHUNKERS) {
        const std::vector<Bytes> chunks = chunk(data);
        stored.push_back(digests(chunks));
        const SizeStats s = size_stats(chunks);
        print("  {:<12}{:>8}{:>8.0f}{:>8.0f}{:>7}{:>7}", name, chunks.size(), s.mean, s.sd, s.smallest, s.largest);
    }

    print("\nOne 16-byte edit at the middle of the file (offset 524,288):");
    Random rng(3);
    for (const char* kind : {"insert", "delete", "overwrite"}) {
        const Bytes changed = edit(data, rng, kind, 16, data.size() / 2);
        std::vector<std::string> row;
        for (std::size_t c = 0; c < CHUNKERS.size(); ++c) {
            const DedupStats s = dedup_stats(stored[c], changed, CHUNKERS[c].chunk);
            row.push_back(f("{} {:6.1%} ({} new)", CHUNKERS[c].name, s.reuse, s.fresh));
        }
        print("  {:<9} {}", kind, lab::join(row, " | "));
    }

    print("\n20 random 16-byte insertions:");
    Bytes changed = data;
    for (int i = 0; i < 20; ++i) changed = edit(changed, rng);
    for (std::size_t c = 0; c < CHUNKERS.size(); ++c) {
        const DedupStats s = dedup_stats(stored[c], changed, CHUNKERS[c].chunk);
        print("  {:<12} reuse {:6.1%}  ({} new chunks of {})", CHUNKERS[c].name, s.reuse, s.fresh, s.chunks);
    }

    out("\nTime to cut 1 MiB, the fastest of 20 runs:");
    for (std::size_t c = 1; c < CHUNKERS.size(); ++c) {  // fixed-size blocks need no hashing
        double best = 1e9;
        for (int run = 0; run < 20; ++run) {
            const double t0 = now();
            CHUNKERS[c].chunk(data);
            best = std::min(best, now() - t0);
        }
        out("{} {} {:.1f} ms", c > 1 ? "," : "", CHUNKERS[c].name, 1e3 * best);
    }
    print();
}
