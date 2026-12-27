/// Correctness checks for every sketch in probabilistic/: each one is compared with an exact
/// brute-force answer, a closed-form formula or a hard guarantee, over seeded random trials.
///
///   1. hashing: determinism, uniformity (chi-square); identity hashing fails (negative control)
///   2. Bloom: no false negatives; measured FPR ~ (1 - e^(-kn/m))^k; union == filter of the union;
///      fill-ratio count estimate; one hash for all k positions inflates FPR (negative control);
///      counting Bloom deletes; scalable Bloom's expected-FPR bound <= target and its measured FPR
///      within sampling noise of the bound
///   3. cuckoo: load factor > 90% with 4-slot buckets; no false negatives; FPR <= 2b/2^f; deletes;
///      deleting a never-inserted key CAN cause a false negative (documented hazard)
///   4. Count-Min: never underestimates; error <= eps N with frequency >= 1 - delta; conservative
///      update <= plain everywhere; merge == sketch of the concatenated stream; Count sketch is
///      unbiased
///   5. heavy hitters: Misra-Gries and Space-Saving bounds for EVERY item and recall of every item
///      above N/k, on Zipf, uniform and adversarial streams; Misra-Gries merge bound
///   6. HyperLogLog: standard error ~ 1.04/sqrt(m); error within 4 sigma from 10 to 10^6; merge ==
///      sketch of the union; fast path == slow path; sparse == dense; the classic estimator's bias
///      near 2.5 m; an arithmetic mean (no harmonic mean) is far noisier
///   7. sampling: Algorithm R and L uniform (chi-square); A-Res k = 1 picks item i with probability
///      w_i / sum w; merged shard samples are samples of the union; a "replace with probability
///      1/2" reservoir fails (negative control)
///   8. similarity: MinHash within 4 sigma of exact Jaccard; LSH candidate rate == 1 - (1 - s^r)^b;
///      the LSH index finds every near-duplicate; SimHash Hamming ~ 64 angle/pi
///
///     ./run probabilistic/probabilistic_check
#include "common/check.hpp"
#include "common/stats.hpp"
#include "probabilistic/bloom.hpp"
#include "probabilistic/cms.hpp"
#include "probabilistic/cuckoo.hpp"
#include "probabilistic/heavy_hitters.hpp"
#include "probabilistic/hll.hpp"
#include "probabilistic/minhash.hpp"
#include "probabilistic/sampling.hpp"

using namespace probabilistic;

/// How many of the integer keys first, first + step, ... (below `last`) does the filter claim to hold?
template <class Filter>
i64 claimed(const Filter& filter, i64 first, i64 last, i64 step = 1) {
    i64 hits = 0;
    for (i64 key = first; key < last; key += step) hits += filter.might_contain(key);
    return hits;
}
double share(i64 part, i64 whole) { return static_cast<double>(part) / static_cast<double>(whole); }
const i64 UNSEEN = 1'000'000'000;  // keys from here on are never inserted

void check_hashing(Checks& checks) {
    checks.section("1. Hashing");
    // Compared with written-down values: "the same twice in one run" would also hold for std::hash.
    const bool same = hash64("crawl.example/a", 7) == 0x2F95FEFFE87DCE62 && splitmix64(0) == 0xE220A8397B1DCDAF;
    const bool differ = hash64("crawl.example/a", 7) != hash64("crawl.example/a", 8);
    checks.report("hash64 is deterministic and seed-dependent", same && differ);

    std::vector<u64> keys, mixed, texts;
    for (u64 i = 0; i < 50'000; ++i) {
        keys.push_back(i * 256);
        mixed.push_back(splitmix64(i * 256));
        texts.push_back(hash64("user-" + std::to_string(i)));
    }
    const double critical = chi_square_critical(255);
    const double good = chi_square_uniform(bucket_counts(mixed, 256)),
                 strings = chi_square_uniform(bucket_counts(texts, 256));
    checks.report("splitmix64 and blake2b are uniform on structured keys", good < critical && strings < critical,
                  f("chi-square {:.0f} and {:.0f} < {:.0f}, df = 255", good, strings, critical));
    const double bad = chi_square_uniform(bucket_counts(keys, 256));
    checks.report("negative control: identity hash on keys 0, 256, 512... is not uniform", bad > critical,
                  f("chi-square {:,.0f}", bad));
}

void check_bloom(Checks& checks) {
    checks.section("2. Bloom filters");
    const i64 n = 5'000, queries = 25'000;
    double worst_gap = 0;
    i64 missing = 0;
    std::vector<std::string> details;
    for (const double p : {0.05, 0.01, 0.001}) {
        BloomFilter filter = BloomFilter::for_capacity(n, p, 3);
        for (i64 i = 0; i < n; ++i) filter.add(i);
        missing += n - claimed(filter, 0, n);
        const double measured = measure_fpr(filter, queries), predicted = expected_fpr(n, {filter.m, filter.k});
        const double sigma = std::sqrt(predicted * (1 - predicted) / static_cast<double>(queries));
        worst_gap = std::max(worst_gap, std::abs(measured - predicted) / (4 * sigma + 0.05 * predicted));
        details.push_back(f("{:.3%} vs {:.3%}", measured, predicted));
    }
    checks.report("no false negatives over 15,000 inserted keys", missing == 0, f("{} missing", missing));
    checks.report("measured FPR within 4 sigma of (1 - e^(-kn/m))^k", worst_gap <= 1.0, join(details, "; "));

    BloomFilter odd({50'000, 5}, 1), even({50'000, 5}, 1), both({50'000, 5}, 1);
    for (int i = 0; i < 3000; ++i) {
        (i % 2 ? odd : even).add(i);
        both.add(i);
    }
    const double estimate = both.estimated_count();
    checks.report("union by OR == filter built from the union; fill ratio estimates n",
                  odd.union_with(even).bits == both.bits && std::abs(estimate - 3000) / 3000 < 0.02,
                  f("n estimate {:,.0f}", estimate));

    const FilterSize size = optimal_parameters(n, 0.01);
    BrokenBloomFilter broken(size, 3);
    for (i64 i = 0; i < n; ++i) broken.add(i);
    const double inflated = measure_fpr(broken, queries);
    checks.report("negative control: one hash for all k positions inflates FPR > 5x", inflated > 5 * 0.01,
                  f("{:.2%} instead of ~1%; k=1 formula {:.2%}", inflated, expected_fpr(n, {size.m, 1})));

    CountingBloomFilter counting(optimal_parameters(10'000, 0.01), 5);
    for (int i = 0; i < 10'000; ++i) counting.add(i);
    for (int i = 0; i < 10'000; i += 2) counting.remove(i);
    const bool kept_ok = claimed(counting, 1, 10'000, 2) == 5000;
    const double removed_fpr = share(claimed(counting, 0, 10'000, 2), 5000),
                 formula = expected_fpr(5000, {counting.m, counting.k});
    checks.report("counting Bloom: deletes leave no false negatives; deleted keys at FPR of n/2",
                  kept_ok && removed_fpr < 3 * formula + 0.002,
                  f("deleted keys still 'present' {:.3%}, formula {:.3%}", removed_fpr, formula));

    ScalableBloomFilter scalable({.initial_capacity = 125, .fpr = 0.01, .seed = 9});
    for (i64 i = 0; i < n; ++i) scalable.add(i);
    const double measured = measure_fpr(scalable, 20'000), bound = scalable.fpr_bound(),
                 slack = 4 * std::sqrt(bound / 20'000);
    checks.report(
        "scalable Bloom: grows to 40x its first capacity, no false negatives, expected-FPR bound <= target, measured "
        "<= bound + 4 sqrt(bound/queries)",
        claimed(scalable, 0, n) == n && bound <= 0.01 && measured <= bound + slack,
        f("{} filters, FPR {:.3%} vs bound {:.3%} + {:.3%}{}", scalable.filters.size(), measured, bound, slack,
          measured > bound ? ": above the expected-FPR bound, within noise" : ""));
}

void check_cuckoo(Checks& checks) {
    checks.section("3. Cuckoo filter");
    CuckooFilter filter({.capacity = 1 << 14, .bucket_size = 4, .fingerprint_bits = 12, .seed = 4});
    const i64 n = fill_until_failure(filter);
    const double load = static_cast<double>(n) / filter.slots();
    const i64 missing = n + 1 - claimed(filter, 0, n + 1);  // the last key is the one whose insert failed
    checks.report(
        "4-slot buckets reach > 90% load before the first failed insert; no false negatives (victim slot included)",
        load > 0.90 && missing == 0, f("load {:.1%}, {} missing", load, missing));
    const double fpr = share(claimed(filter, UNSEEN, UNSEEN + 60'000), 60'000);
    checks.report("FPR <= 2b / 2^f", fpr <= filter.fpr_bound(), f("{:.3%} <= {:.3%}", fpr, filter.fpr_bound()));

    for (i64 key = 0; key < n; key += 2) filter.remove(key);
    const double deleted_fpr = share(claimed(filter, 0, n, 2), (n + 1) / 2);
    checks.report("delete half: survivors all found, deleted keys only at the FPR",
                  claimed(filter, 1, n, 2) == n / 2 && deleted_fpr <= filter.fpr_bound(),
                  f("deleted keys 'present' {:.3%}", deleted_fpr));

    CuckooFilter tiny({.capacity = 2048, .bucket_size = 4, .fingerprint_bits = 8, .seed = 6});
    for (int key = 0; key < 1500; ++key) tiny.insert(key);
    i64 impostor = UNSEEN;
    while (!tiny.might_contain(impostor)) ++impostor;
    tiny.remove(impostor);
    std::vector<int> lost;
    for (int key = 0; key < 1500; ++key)
        if (!tiny.might_contain(key)) lost.push_back(key);
    checks.report("hazard: deleting a never-inserted false-positive key creates a false negative", lost.size() == 1,
                  f("deleting key {} evicted inserted key {}", impostor, lost));
}

void check_cms(Checks& checks) {
    checks.section("4. Count-Min sketch and Count sketch");
    const std::vector<Item> stream = zipf_stream(20'000, 20'000, 1.0, Random(21));
    const Counts counts = exact_counts(stream);
    const auto n = static_cast<i64>(stream.size());
    const double eps = 0.004, delta = 0.05, limit = eps * static_cast<double>(n);
    i64 under = 0, over = 0, total = 0, cu_worse = 0, worst = 0;
    const CountMinSketch shape = CountMinSketch::from_error(eps, delta);
    for (const u64 seed : {0, 1}) {
        const CountMinSketch plain = build(stream, CountMinSketch::from_error(eps, delta, seed));
        const CountMinSketch cu = build(stream, CountMinSketch::from_error(eps, delta, seed, /*conservative=*/true));
        for (const auto& [x, c] : counts) {
            const i64 e = plain.estimate(x), e_cu = cu.estimate(x);
            under += (e < c) + (e_cu < c);
            over += static_cast<double>(e - c) > limit;
            worst = std::max(worst, e - c);
            cu_worse += e_cu > e;
            ++total;
        }
    }
    checks.report("CMS and CU never underestimate (2 seeds x every item)", under == 0,
                  f("{} underestimates over {:,} estimates", under, 2 * total));
    checks.report("P(error > eps N) <= delta", share(over, total) <= delta,
                  f("{:.4f} <= {}; worst error {} vs eps N = {:.0f} (w = {}, d = {})", share(over, total), delta, worst,
                    limit, shape.w, shape.d));
    checks.report("conservative update is never worse than plain CMS", cu_worse == 0, f("{} items worse", cu_worse));

    CountMinSketch a(500, 4, 8), b(500, 4, 8), ab(500, 4, 8);
    for (std::size_t i = 0; i < stream.size(); ++i) {
        (i % 3 ? a : b).update(stream[i]);
        ab.update(stream[i]);
    }
    const CountMinSketch merged = a.merge(b);
    checks.report("merge (cell-wise sum) == sketch of the concatenated stream",
                  merged.table == ab.table && merged.total == n);

    std::vector<double> signed_cs, signed_cms;
    for (const u64 seed : {0, 1}) {
        const CountSketch cs = build(stream, CountSketch(300, 5, seed));
        const CountMinSketch cms = build(stream, CountMinSketch(300, 5, seed));
        for (const auto& [x, c] : counts) {
            signed_cs.push_back(cs.estimate(x) - static_cast<double>(c));
            signed_cms.push_back(static_cast<double>(cms.estimate(x) - c));
        }
    }
    const double bias_cs = average(signed_cs), bias_cms = average(signed_cms);
    checks.report("Count sketch is unbiased (mean signed error ~ 0), CMS is biased upward",
                  std::abs(bias_cs) < 0.1 * bias_cms,
                  f("mean error Count sketch {:+.2f}, CMS {:+.2f}", bias_cs, bias_cms));
}

/// Does estimate(x) of a Misra-Gries summary stay within [f(x) - N/k, f(x)] for every item?
bool misra_gries_bound_holds(const MisraGries& mg, const Counts& counts) {
    const double slack = static_cast<double>(mg.n) / mg.k;
    return std::all_of(counts.begin(), counts.end(), [&](const auto& entry) {
        const auto [x, c] = entry;
        return static_cast<double>(c) - slack <= static_cast<double>(mg.estimate(x)) && mg.estimate(x) <= c;
    });
}
/// Is count - error <= f(x) <= count for every monitored item, and f(x) <= min_count for the others?
bool space_saving_bound_holds(const SpaceSaving& ss, const Counts& counts) {
    if (ss.min_count * ss.k > ss.n || ss.counters.size() != std::min<std::size_t>(ss.k, counts.size())) return false;
    return std::all_of(counts.begin(), counts.end(), [&](const auto& entry) {
        const auto [x, c] = entry;
        return ss.guaranteed(x) <= c && c <= ss.estimate(x);  // estimate() is min_count for an unmonitored item
    });
}

void check_heavy_hitters(Checks& checks) {
    checks.section("5. Heavy hitters");
    const int k = 50;
    Random rng(32);
    std::vector<Item> uniform;
    for (int i = 0; i < 40'000; ++i) uniform.push_back(rng.randrange(500));
    const std::vector<Item> zipf = zipf_stream(40'000, 20'000, 1.1, Random(31));
    const std::vector<std::pair<std::string, std::vector<Item>>> streams = {
        {"zipf", zipf}, {"uniform", uniform}, {"adversarial", adversarial_stream(40'000, k, Random(33))}};
    for (const auto& [name, stream] : streams) {
        const Counts counts = exact_counts(stream);
        const auto n = static_cast<i64>(stream.size());
        const MisraGries mg = build(stream, MisraGries(k));
        const SpaceSaving ss = build(stream, SpaceSaving(k));
        int heavy = 0;
        bool found = true;
        for (const auto& [x, c] : counts)
            if (c * k > n) {  // f(x) > N/k
                ++heavy;
                found &= mg.counters.contains(x) && ss.counters.contains(x);
            }
        checks.report(f("{}: MG f-N/k <= est <= f, SS count-err <= f <= count, all {} items > N/k found", name, heavy),
                      misra_gries_bound_holds(mg, counts) && space_saving_bound_holds(ss, counts) && found,
                      f("MG decrements {}, SS min_count {}, N/k = {}", mg.decrements, ss.min_count, n / k));
    }
    const auto half = zipf.begin() + static_cast<std::ptrdiff_t>(zipf.size() / 2);
    const MisraGries merged =
        build({zipf.begin(), half}, MisraGries(k)).merge(build({half, zipf.end()}, MisraGries(k)));
    checks.report("Misra-Gries merge keeps f - N/k <= est <= f for the union",
                  misra_gries_bound_holds(merged, exact_counts(zipf)),
                  f("{} counters after merge", merged.counters.size()));
}

void check_hll(Checks& checks) {
    checks.section("6. HyperLogLog");
    std::vector<double> errors;
    for (u64 t = 0; t < 80; ++t) {
        HyperLogLog h(8, 100 + t);
        h.add_ints(t * 10'000'000, t * 10'000'000 + 3'000);
        errors.push_back(h.estimate() / 3'000 - 1);
    }
    const double sd = std_dev(errors), se = standard_error(8);
    checks.report("relative std error ~ 1.04 / sqrt(m)", 0.75 * se <= sd && sd <= 1.25 * se,
                  f("measured {:.2%} vs {:.2%}, m = {}, {} trials", sd, se, 1 << 8, errors.size()));

    double worst = 0;
    std::vector<std::string> details;
    for (const auto& [n, repeats] :
         {std::pair<u64, u64>{10, 5}, {100, 5}, {1'000, 3}, {10'000, 2}, {100'000, 1}, {1'000'000, 1}}) {
        double error = 0;
        for (u64 r = 0; r < repeats; ++r) {
            HyperLogLog h(12, 7 + r);
            h.add_ints(n * 3, n * 4);
            error = std::abs(h.estimate() / static_cast<double>(n) - 1);
            worst = std::max(worst, error / standard_error(12));
        }
        details.push_back(f("{:.0e}: {:.2%}", n, error));
    }
    checks.report("Ertl estimator within 4 sigma from n = 10 to 10^6", worst <= 4.0,
                  f("worst {:.1f} sigma; {}", worst, join(details, ", ")));

    HyperLogLog a(12, 1), b(12, 1), both(12, 1);
    a.add_ints(0, 60'000);
    b.add_ints(40'000, 100'000);
    both.add_ints(0, 100'000);
    const HyperLogLog merged = a.merge(b);
    checks.report("merge (register-wise max) == sketch of the union, exactly", merged.registers == both.registers,
                  f("union estimate {:,.0f}", merged.estimate()));

    HyperLogLog slow(10, 3), fast(10, 3), sparse(10, 3, /*start_sparse=*/true);
    for (int x = 0; x < 3000; ++x) {
        slow.add(x);
        sparse.add(x);
    }
    fast.add_ints(0, 3000);
    checks.report("add_ints fast path == add; sparse mode == dense, then densifies",
                  slow.registers == fast.registers && sparse.registers == slow.registers,
                  f("sparse densified at > {} non-zero registers", slow.m / 4));

    const int p = 10, m = 1 << p;
    const auto n = static_cast<u64>(2.6 * m);
    std::vector<double> bias_classic, bias_ertl;
    for (u64 t = 0; t < 30; ++t) {
        HyperLogLog h(p, 500 + t);
        h.add_ints(0, n);
        bias_classic.push_back(h.classic_estimate() / static_cast<double>(n) - 1);
        bias_ertl.push_back(h.estimate() / static_cast<double>(n) - 1);
    }
    const double classic = average(bias_classic), ertl = average(bias_ertl);
    checks.report("classic estimator is biased just above 2.5 m; Ertl's is not",
                  classic > 0.01 && std::abs(ertl) < 0.01,
                  f("mean error at n = 2.6 m: classic {:+.2%}, Ertl {:+.2%}", classic, ertl));

    std::vector<double> harmonic, arithmetic;
    for (u64 t = 0; t < 30; ++t) {
        HyperLogLog h(p, 900 + t);
        h.add_ints(0, 10'000);
        harmonic.push_back(h.raw_estimate());
        std::vector<double> powers;
        for (const u8 r : h.registers) powers.push_back(std::ldexp(1.0, r));
        arithmetic.push_back(alpha(m) * m * average(powers));
    }
    const double cv_harmonic = std_dev(harmonic) / average(harmonic),
                 cv_arithmetic = std_dev(arithmetic) / average(arithmetic);
    checks.report("negative control: an arithmetic mean of 2^M is far noisier than the harmonic mean",
                  cv_arithmetic > 3 * cv_harmonic, f("relative std {:.1%} vs {:.1%}", cv_arithmetic, cv_harmonic));
}

void check_sampling(Checks& checks) {
    checks.section("7. Reservoir and weighted sampling");
    const int n = 20, k = 5, trials = 20'000;
    // The k picks of one trial are all different, which makes the counts a little more even than
    // independent draws: a fair sampler averages n - k = 15 here, not df = 19. The test is only more
    // lenient for it.
    const double critical = chi_square_critical(n - 1);
    const auto unevenness = [&](Sampler sampler) {
        return chi_square_uniform(inclusion_counts(sampler, n, k, trials, 41));
    };
    for (const auto& [name, chi] :
         {std::pair{"Algorithm R", unevenness(reservoir_sample)}, {"Algorithm L", unevenness(reservoir_sample_skip)}})
        checks.report(f("{}: every item kept with probability k/n", name), chi < critical,
                      f("chi-square {:.1f} < {:.1f}, df = {}", chi, critical, n - 1));
    const double biased = unevenness(biased_sample);
    checks.report("negative control: 'replace with probability 1/2' is biased", biased > critical,
                  f("chi-square {:,.0f}", biased));

    std::vector<Weighted> items;
    for (int i = 0; i < 10; ++i) items.push_back({i, i + 1.0});
    Random rng(42);
    std::vector<i64> picks(items.size());
    for (int t = 0; t < trials; ++t) ++picks[weighted_sample(items, 1, rng)[0].item];
    double chi = 0;
    for (const auto& [i, w] : items) {
        const double expected = trials * w / 55;  // 55 = 1 + 2 + ... + 10
        chi += (static_cast<double>(picks[i]) - expected) * (static_cast<double>(picks[i]) - expected) / expected;
    }
    checks.report("A-Res, k = 1: P(item i) = w_i / sum w", chi < chi_square_critical(9),
                  f("chi-square {:.1f} < {:.1f}", chi, chi_square_critical(9)));

    const std::vector<Weighted> shard1(items.begin(), items.begin() + 4), shard2(items.begin() + 4, items.end());
    rng = Random(43);
    std::vector<double> single(items.size()), merged(items.size());
    for (int t = 0; t < 5000; ++t) {
        for (const Keyed& s : weighted_sample(items, 3, rng)) ++single[s.item];
        const std::vector<Keyed> from1 = weighted_sample(shard1, 3, rng), from2 = weighted_sample(shard2, 3, rng);
        for (const Keyed& s : merge_weighted({from1, from2}, 3)) ++merged[s.item];
    }
    chi = 0;
    for (std::size_t i = 0; i < items.size(); ++i)
        chi += (merged[i] - single[i]) * (merged[i] - single[i]) / (merged[i] + single[i]);
    checks.report("merging per-shard A-Res samples == sampling the whole stream", chi < chi_square_critical(9),
                  f("two-sample chi-square {:.1f}", chi));
}

void check_similarity(Checks& checks) {
    checks.section("8. MinHash, LSH and SimHash");
    Random rng(51);
    const MinHash minhash(100, 2);
    int within = 0, pairs = 0;
    for (const double s : {0.1, 0.3, 0.5, 0.7, 0.9})
        for (int t = 0; t < 20; ++t) {
            const auto [a, b] = set_pair_with_jaccard(s, 60, rng);
            const double j = jaccard(a, b), estimate = MinHash::estimate(minhash.signature(a), minhash.signature(b));
            within += std::abs(estimate - j) <= 4 * std::sqrt(j * (1 - j) / minhash.k) + 1e-9;
            ++pairs;
        }
    checks.report("MinHash estimate within 4 sigma of exact Jaccard", within == pairs,
                  f("{}/{} pairs, k = {}", within, pairs, minhash.k));

    const int bands = 8, rows = 4, tries = 200;
    const MinHash short_minhash(bands * rows, 3);
    double worst = 0;
    std::vector<std::string> details;
    for (const double s : {0.2, 0.4, 0.6, 0.8}) {
        int hits = 0;
        for (int t = 0; t < tries; ++t) {
            const auto [a, b] = set_pair_with_jaccard(s, 20, rng);
            hits += any_band_equal(short_minhash.signature(a), short_minhash.signature(b), bands, rows);
        }
        const double rate = share(hits, tries), theory = candidate_probability(s, bands, rows);
        worst = std::max(worst, std::abs(rate - theory) / (std::sqrt(theory * (1 - theory) / tries) + 0.01));
        details.push_back(f("s={}: {:.2f} vs {:.2f}", s, rate, theory));
    }
    checks.report("LSH candidate rate == 1 - (1 - s^r)^b", worst <= 4.0,
                  f("b = {}, r = {}; {}", bands, rows, join(details, "; ")));

    const MinHash doc_minhash(100, 4);
    LSHIndex index(20, 5);
    struct Document {
        std::string name;
        std::set<u64> set;
        Signature signature;
    };
    std::vector<Document> docs;
    const auto add_document = [&](const std::string& name, const std::string& text) {
        const std::set<u64> set = shingles(text);
        docs.push_back({name, set, doc_minhash.signature(set)});
        index.insert(name, docs.back().signature);
    };
    for (int d = 0; d < 30; ++d) {
        const std::string text = random_document(rng, 150), name = f("d{}", d);
        add_document(name, text);
        add_document(name + "-copy", mutate(text, 3, rng));
    }
    std::set<std::pair<std::string, std::string>> truth, found;
    for (const Document& a : docs) {
        for (const Document& b : docs)
            if (a.name < b.name && jaccard(a.set, b.set) >= 0.8) truth.insert({a.name, b.name});
        for (const std::string& b : index.query(a.signature))
            if (a.name < b) found.insert({a.name, b});
    }
    checks.report(
        "LSH index (20 x 5) finds every pair with J >= 0.8 without comparing all pairs",
        std::includes(found.begin(), found.end(), truth.begin(), truth.end()) && found.size() < 2 * truth.size() + 5,
        f("{} true pairs, {} candidates of {} pairs", truth.size(), found.size(), docs.size() * (docs.size() - 1) / 2));

    std::vector<double> gaps;
    const std::string base = random_document(rng, 300);
    const Features words = features(base);
    for (int edits = 0; edits < 300; edits += 6) {
        const Features other = features(edits ? mutate(base, edits, rng) : random_document(rng, 300));
        gaps.push_back(hamming(simhash(words), simhash(other)) / 64.0 - expected_bit_difference(words, other));
    }
    checks.report("SimHash: fraction of differing bits ~ angle / pi",
                  std::abs(average(gaps)) < 0.02 && std_dev(gaps) < 0.08,
                  f("mean gap {:+.3f}, sd {:.3f}, {} pairs", average(gaps), std_dev(gaps), gaps.size()));
}

int main() {
    Checks checks("Probabilistic");
    check_hashing(checks);
    check_bloom(checks);
    check_cuckoo(checks);
    check_cms(checks);
    check_heavy_hitters(checks);
    check_hll(checks);
    check_sampling(checks);
    check_similarity(checks);
    return checks.finish();
}
