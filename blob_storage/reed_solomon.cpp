/// Encode 1 MB with each code, lose shards and decode again. Then count the loss patterns that the
/// naive construction and LRC(12,2,2) cannot repair (reed_solomon.hpp explains the codes).
///
///     ./run blob_storage/reed_solomon
#include "blob_storage/reed_solomon.hpp"

#include "common/check.hpp"
#include "common/random.hpp"

using namespace blob_storage;

/// The fastest of 9 runs, in milliseconds: the run that other programs disturbed least.
template <class F>
double best_ms(F work) {
    double best = 1e9;
    for (int run = 0; run < 9; ++run) {
        const double t0 = now();
        work();
        best = std::min(best, 1e3 * (now() - t0));
    }
    return best;
}

int main() {
    Random rng(7);
    const Bytes data = rng.randbytes(1'000'000);
    print("Encode / lose / decode 1 MB with each code");
    print("  {:<14}{:>9}{:>10}{:>13}{:>9}{:>9}", "code", "overhead", "tolerates", "repair reads", "encode", "decode");
    const auto trial = [&](const LinearCode& code) {
        const std::vector<Bytes> data_shards = split(data, code.k);
        std::vector<Bytes> shards;
        const double encode_ms = best_ms([&] { shards = code.encode(data_shards); });

        std::vector<int> lost;
        for (const i64 i : rng.sample_indices(code.n, code.name.starts_with("RS") ? code.m : 3))
            lost.push_back(static_cast<int>(i));
        const Shards left = survivors(shards, lost);
        Bytes back;
        const double decode_ms = best_ms([&] { back = join(code.decode(left), data.size()); });
        if (back != data) throw std::logic_error("decoding gave different bytes");
        print("  {:<14}{:>8.2f}x{:>10}{:>13.1f}{:>7.2f}ms{:>7.2f}ms", code.name, code.overhead(), lost.size(),
              mean_repair_reads(code), encode_ms, decode_ms);
    };
    trial(ReedSolomon(4, 2));
    trial(ReedSolomon(6, 3));
    trial(ReedSolomon(10, 4));
    trial(LRC(12, 2, 2));
    trial(ReedSolomon(17, 3));

    print("\nNaive [I ; Vandermonde] is not MDS: singular k-subsets out of all C(n, k)");
    for (const auto& [k, m] : {std::pair{4, 2}, {6, 3}, {10, 4}})
        for (const char* kind : {"naive", "vandermonde", "cauchy"}) {
            const PatternCount c = recoverable_fraction(ReedSolomon(k, m, kind), m);
            print("  RS({},{}) {:<12} {:>4} of {} loss patterns of size {} are unrecoverable", k, m, kind,
                  c.total - c.ok, c.total, m);
        }

    const LRC lrc(12, 2, 2);
    print("\n{}: overhead {:.3f}x (same as RS(12,4))", lrc.name, lrc.overhead());
    for (int losses = 1; losses <= 4; ++losses) {
        const PatternCount c = recoverable_fraction(lrc, losses);
        print("  {} lost shards: {}/{} patterns recoverable ({:.1%})", losses, c.ok, c.total, c.fraction());
    }
    print("  repair reads: data shard {}, local parity {}, global parity {}; RS(12,4): {}", lrc.repair_reads(0),
          lrc.repair_reads(12), lrc.repair_reads(14), ReedSolomon(12, 4).repair_reads(0));
}
