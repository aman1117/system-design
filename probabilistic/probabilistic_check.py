"""
Correctness checks for every sketch in probabilistic/: each one is compared with an exact
brute-force answer, a closed-form formula or a hard guarantee, over seeded random trials.

  1. hashing: determinism, uniformity (chi-square); identity hashing fails (negative control)
  2. Bloom: no false negatives; measured FPR ~ (1 - e^(-kn/m))^k; union == filter of the
     union; fill-ratio count estimate; one hash for all k positions inflates FPR (negative
     control); counting Bloom deletes; scalable Bloom's expected-FPR bound <= target and
     its measured FPR within sampling noise of the bound
  3. cuckoo: load factor > 90% with 4-slot buckets; no false negatives; FPR <= 2b/2^f;
     deletes; deleting a never-inserted key CAN cause a false negative (documented hazard)
  4. Count-Min: never underestimates; error <= eps N with frequency >= 1 - delta; conservative
     update <= plain everywhere; merge == sketch of the concatenated stream; Count sketch
     is unbiased
  5. heavy hitters: Misra-Gries and Space-Saving bounds for EVERY item and recall of every
     item above N/k, on Zipf, uniform and adversarial streams; Misra-Gries merge bound
  6. HyperLogLog: standard error ~ 1.04/sqrt(m); error within 4 sigma from 10 to 10^6;
     merge == sketch of the union; fast path == slow path; sparse == dense; the classic
     estimator's bias near 2.5 m; an arithmetic mean (no harmonic mean) is far noisier
  7. sampling: Algorithm R and L uniform (chi-square); A-Res k = 1 picks item i with
     probability w_i / sum w; merged shard samples are samples of the union; a "replace with
     probability 1/2" reservoir fails (negative control)
  8. similarity: MinHash within 4 sigma of exact Jaccard; LSH candidate rate ==
     1 - (1 - s^r)^b; the LSH index finds every near-duplicate; SimHash Hamming ~ 64 angle/pi

Run:
    python probabilistic/probabilistic_check.py
"""
from __future__ import annotations

import math
import random
import statistics
import time
from collections import Counter

from bloom import (BloomFilter, BrokenBloomFilter, CountingBloomFilter, ScalableBloomFilter,
                   expected_fpr, measure_fpr, optimal_parameters)
from cms import CountMinSketch, CountSketch
from cuckoo import CuckooFilter, fill_until_failure
from hashing import (bucket_counts, chi_square_critical, chi_square_uniform, hash64,
                     splitmix64)
from heavy_hitters import MisraGries, SpaceSaving
from hll import HyperLogLog, alpha, standard_error
from minhash import (LSHIndex, MinHash, candidate_probability, cosine, features, hamming,
                     jaccard, mutate, random_document, set_pair_with_jaccard, shingles, simhash)
from sampling import (biased_sample, inclusion_counts, merge_weighted, reservoir_sample,
                      reservoir_sample_skip, weighted_sample)
from streams import adversarial_stream, exact_counts, zipf_stream

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def check_hashing():
    print("\n1. Hashing")
    same = hash64("crawl.example/a", 7) == hash64("crawl.example/a", 7)
    differ = hash64("crawl.example/a", 7) != hash64("crawl.example/a", 8)
    report("hash64 is deterministic and seed-dependent", same and differ)
    crit = chi_square_critical(255)
    keys = [i * 256 for i in range(50_000)]
    good = chi_square_uniform(bucket_counts([splitmix64(k) for k in keys], 256))
    strings = chi_square_uniform(bucket_counts([hash64(f"user-{i}") for i in range(50_000)], 256))
    report("splitmix64 and blake2b are uniform on structured keys",
           good < crit and strings < crit,
           f"chi-square {good:.0f} and {strings:.0f} < {crit:.0f}, df = 255")
    bad = chi_square_uniform(bucket_counts(keys, 256))
    report("negative control: identity hash on keys 0, 256, 512... is not uniform", bad > crit,
           f"chi-square {bad:,.0f}")


def check_bloom():
    print("\n2. Bloom filters")
    n, queries = 5_000, 25_000
    worst_gap, fn = 0.0, 0
    details = []
    for p in (0.05, 0.01, 0.001):
        bf = BloomFilter.for_capacity(n, p, seed=3)
        for i in range(n):
            bf.add(i)
        fn += sum(not bf.might_contain(i) for i in range(n))
        measured = measure_fpr(bf, queries)
        predicted = expected_fpr(n, bf.m, bf.k)
        sigma = math.sqrt(predicted * (1 - predicted) / queries)
        worst_gap = max(worst_gap, abs(measured - predicted) / (4 * sigma + 0.05 * predicted))
        details.append(f"{measured:.3%} vs {predicted:.3%}")
    report("no false negatives over 15,000 inserted keys", fn == 0, f"{fn} missing")
    report("measured FPR within 4 sigma of (1 - e^(-kn/m))^k", worst_gap <= 1.0,
           "; ".join(details))

    a, b = BloomFilter(50_000, 5, seed=1), BloomFilter(50_000, 5, seed=1)
    u = BloomFilter(50_000, 5, seed=1)
    for i in range(3000):
        (a if i % 2 else b).add(i)
        u.add(i)
    est = u.estimated_count()
    report("union by OR == filter built from the union; fill ratio estimates n",
           a.union(b).bits == u.bits and abs(est - 3000) / 3000 < 0.02, f"n estimate {est:,.0f}")

    m, k = optimal_parameters(n, 0.01)
    broken = BrokenBloomFilter(m, k, seed=3)
    for i in range(n):
        broken.add(i)
    got = measure_fpr(broken, queries)
    report("negative control: one hash for all k positions inflates FPR > 5x", got > 5 * 0.01,
           f"{got:.2%} instead of ~1%; k=1 formula {1 - math.exp(-n / m):.2%}")

    cbf = CountingBloomFilter(*optimal_parameters(10_000, 0.01), seed=5)
    for i in range(10_000):
        cbf.add(i)
    for i in range(0, 10_000, 2):
        cbf.remove(i)
    kept_ok = all(cbf.might_contain(i) for i in range(1, 10_000, 2))
    removed_fp = sum(cbf.might_contain(i) for i in range(0, 10_000, 2)) / 5000
    pred = expected_fpr(5000, cbf.m, cbf.k)
    report("counting Bloom: deletes leave no false negatives; deleted keys at FPR of n/2",
           kept_ok and removed_fp < 3 * pred + 0.002,
           f"deleted keys still 'present' {removed_fp:.3%}, formula {pred:.3%}")

    sbf = ScalableBloomFilter(initial_capacity=125, fpr=0.01, seed=9)
    for i in range(5_000):
        sbf.add(i)
    fn = sum(not sbf.might_contain(i) for i in range(5_000))
    n_queries = 20_000
    got, bound = measure_fpr(sbf, n_queries), sbf.fpr_bound()
    slack = 4 * math.sqrt(bound / n_queries)
    report("scalable Bloom: grows to 40x its first capacity, no false negatives, "
           "expected-FPR bound <= target, measured <= bound + 4 sqrt(bound/queries)",
           fn == 0 and bound <= 0.01 and got <= bound + slack,
           f"{len(sbf.filters)} filters, FPR {got:.3%} vs bound {bound:.3%} + {slack:.3%}"
           + (": above the expected-FPR bound, within noise" if got > bound else ""))


def check_cuckoo():
    print("\n3. Cuckoo filter")
    cf = CuckooFilter(capacity=1 << 14, bucket_size=4, fingerprint_bits=12, seed=4)
    n = fill_until_failure(cf)
    load = n / (cf.num_buckets * cf.b)
    fn = sum(not cf.might_contain(i) for i in range(n + 1))
    report("4-slot buckets reach > 90% load before the first failed insert; no false negatives"
           " (victim slot included)", load > 0.90 and fn == 0, f"load {load:.1%}, {fn} missing")
    queries = 60_000
    fpr = sum(cf.might_contain(10**9 + q) for q in range(queries)) / queries
    report("FPR <= 2b / 2^f", fpr <= cf.fpr_bound(), f"{fpr:.3%} <= {cf.fpr_bound():.3%}")
    for i in range(0, n, 2):
        cf.delete(i)
    remaining_ok = all(cf.might_contain(i) for i in range(1, n, 2))
    deleted_fp = sum(cf.might_contain(i) for i in range(0, n, 2)) / len(range(0, n, 2))
    report("delete half: survivors all found, deleted keys only at the FPR", remaining_ok and
           deleted_fp <= cf.fpr_bound(), f"deleted keys 'present' {deleted_fp:.3%}")

    small = CuckooFilter(capacity=2048, bucket_size=4, fingerprint_bits=8, seed=6)
    for i in range(1500):
        small.insert(i)
    impostor = next(q for q in range(10**9, 10**9 + 10**6) if small.might_contain(q))
    small.delete(impostor)
    lost = [i for i in range(1500) if not small.might_contain(i)]
    report("hazard: deleting a never-inserted false-positive key creates a false negative",
           len(lost) == 1, f"deleting key {impostor} evicted inserted key {lost[:1]}")


def check_cms():
    print("\n4. Count-Min sketch and Count sketch")
    stream = zipf_stream(20_000, universe=20_000, s=1.0, rng=random.Random(21))
    counts = exact_counts(stream)
    n = len(stream)
    under, over, total, cu_worse, worst = 0, 0, 0, 0, 0
    eps, delta = 0.004, 0.05
    for seed in range(2):
        plain = CountMinSketch.from_error(eps, delta, seed=seed)
        cu = CountMinSketch.from_error(eps, delta, seed=seed, conservative=True)
        for x in stream:
            plain.update(x)
            cu.update(x)
        for x, c in counts.items():
            e, e_cu = plain.estimate(x), cu.estimate(x)
            under += (e < c) + (e_cu < c)
            over += e - c > eps * n
            worst = max(worst, e - c)
            cu_worse += e_cu > e
            total += 1
    report("CMS and CU never underestimate (2 seeds x every item)", under == 0,
           f"{under} underestimates over {2 * total:,} estimates")
    report("P(error > eps N) <= delta", over / total <= delta,
           f"{over / total:.4f} <= {delta}; worst error {worst} vs eps N = {eps * n:.0f}"
           f" (w = {plain.w}, d = {plain.d})")
    report("conservative update is never worse than plain CMS", cu_worse == 0,
           f"{cu_worse} items worse")

    a, b, ab = (CountMinSketch(500, 4, seed=8) for _ in range(3))
    for i, x in enumerate(stream):
        (a if i % 3 else b).update(x)
        ab.update(x)
    report("merge (cell-wise sum) == sketch of the concatenated stream",
           a.merge(b).table == ab.table and a.merge(b).total == n)

    signed_cs, signed_cms = [], []
    for seed in range(2):
        cs, cm = CountSketch(300, 5, seed=seed), CountMinSketch(300, 5, seed=seed)
        for x in stream:
            cs.update(x)
            cm.update(x)
        signed_cs.extend(cs.estimate(x) - c for x, c in counts.items())
        signed_cms.extend(cm.estimate(x) - c for x, c in counts.items())
    bias_cs, bias_cms = statistics.mean(signed_cs), statistics.mean(signed_cms)
    report("Count sketch is unbiased (mean signed error ~ 0), CMS is biased upward",
           abs(bias_cs) < 0.1 * bias_cms,
           f"mean error Count sketch {bias_cs:+.2f}, CMS {bias_cms:+.2f}")


def check_heavy_hitters():
    print("\n5. Heavy hitters")
    k = 50
    rng = random.Random(32)
    streams = {
        "zipf": zipf_stream(40_000, 20_000, 1.1, random.Random(31)),
        "uniform": [rng.randrange(500) for _ in range(40_000)],
        "adversarial": adversarial_stream(40_000, k, random.Random(33)),
    }
    for name, stream in streams.items():
        counts, n = exact_counts(stream), len(stream)
        mg, ss = MisraGries(k), SpaceSaving(k)
        for x in stream:
            mg.update(x)
            ss.update(x)
        heavy = {x for x, c in counts.items() if c > n / k}
        mg_ok = all(counts[x] - n / k <= mg.estimate(x) <= counts[x] for x in counts)
        ss_ok = all(ss.guaranteed(x) <= counts[x] <= ss.count[x] for x in ss.count)
        ss_ok = ss_ok and ss.min_count <= n / k and len(ss.count) == min(k, len(counts))
        ss_ok = ss_ok and all(counts[x] <= ss.min_count for x in counts if x not in ss.count)
        found = heavy <= set(mg.counters) and heavy <= set(ss.count)
        report(f"{name}: MG f-N/k <= est <= f, SS count-err <= f <= count, all {len(heavy)} "
               f"items > N/k found", mg_ok and ss_ok and found,
               f"MG decrements {mg.decrements}, SS min_count {ss.min_count}, N/k = {n // k}")
    stream = streams["zipf"]
    half = len(stream) // 2
    m1, m2 = MisraGries(k), MisraGries(k)
    for x in stream[:half]:
        m1.update(x)
    for x in stream[half:]:
        m2.update(x)
    merged, counts, n = m1.merge(m2), exact_counts(stream), len(stream)
    ok = all(counts[x] - n / k <= merged.estimate(x) <= counts[x] for x in counts)
    report("Misra-Gries merge keeps f - N/k <= est <= f for the union", ok,
           f"{len(merged.counters)} counters after merge")


def check_hll():
    print("\n6. HyperLogLog")
    p, n, trials = 8, 3_000, 80
    errors = []
    for t in range(trials):
        h = HyperLogLog(p, seed=100 + t)
        h.add_ints(range(t * 10**7, t * 10**7 + n))
        errors.append(h.estimate() / n - 1)
    sd, se = statistics.pstdev(errors), standard_error(p)
    report("relative std error ~ 1.04 / sqrt(m)", 0.75 * se <= sd <= 1.25 * se,
           f"measured {sd:.2%} vs {se:.2%}, m = {1 << p}, {trials} trials")

    p = 12
    worst = 0.0
    details = []
    for n, reps in ((10, 5), (100, 5), (1_000, 3), (10_000, 2), (100_000, 1), (1_000_000, 1)):
        for r in range(reps):
            h = HyperLogLog(p, seed=7 + r)
            h.add_ints(range(n * 3, n * 4))
            rel = abs(h.estimate() / n - 1)
            worst = max(worst, rel / standard_error(p))
        details.append(f"{n:.0e}: {rel:.2%}")
    report("Ertl estimator within 4 sigma from n = 10 to 10^6", worst <= 4.0,
           f"worst {worst:.1f} sigma; " + ", ".join(details))

    a, b, u = HyperLogLog(12, seed=1), HyperLogLog(12, seed=1), HyperLogLog(12, seed=1)
    a.add_ints(range(0, 60_000))
    b.add_ints(range(40_000, 100_000))
    u.add_ints(range(0, 100_000))
    report("merge (register-wise max) == sketch of the union, exactly",
           a.merge(b).registers == u.registers, f"union estimate {a.merge(b).estimate():,.0f}")

    slow, fast, sparse = HyperLogLog(10, seed=3), HyperLogLog(10, seed=3), \
        HyperLogLog(10, seed=3, sparse=True)
    for x in range(3000):
        slow.add(x)
        sparse.add(x)
    fast.add_ints(range(3000))
    report("add_ints fast path == add; sparse mode == dense, then densifies",
           slow.registers == fast.registers and sparse.registers == slow.registers,
           f"sparse densified at > {slow.m // 4} non-zero registers")

    p = 10
    m = 1 << p
    bias_classic, bias_ertl = [], []
    for t in range(30):
        h = HyperLogLog(p, seed=500 + t)
        n = int(2.6 * m)
        h.add_ints(range(n))
        bias_classic.append(h.classic_estimate() / n - 1)
        bias_ertl.append(h.estimate() / n - 1)
    bc, be = statistics.mean(bias_classic), statistics.mean(bias_ertl)
    report("classic estimator is biased just above 2.5 m; Ertl's is not",
           bc > 0.01 and abs(be) < 0.01, f"mean error at n = 2.6 m: classic {bc:+.2%}, "
                                         f"Ertl {be:+.2%}")

    harmonic, arithmetic = [], []
    for t in range(30):
        h = HyperLogLog(p, seed=900 + t)
        h.add_ints(range(10_000))
        harmonic.append(h.raw_estimate())
        arithmetic.append(alpha(m) * m * statistics.mean(2.0 ** r for r in h.registers))
    cv_h = statistics.pstdev(harmonic) / statistics.mean(harmonic)
    cv_a = statistics.pstdev(arithmetic) / statistics.mean(arithmetic)
    report("negative control: an arithmetic mean of 2^M is far noisier than the harmonic mean",
           cv_a > 3 * cv_h, f"relative std {cv_a:.1%} vs {cv_h:.1%}")


def check_sampling():
    print("\n7. Reservoir and weighted sampling")
    n, k, trials = 20, 5, 20_000
    crit = chi_square_critical(n - 1)
    for name, sampler in (("Algorithm R", reservoir_sample),
                          ("Algorithm L", reservoir_sample_skip)):
        chi = chi_square_uniform(inclusion_counts(sampler, n, k, trials, seed=41))
        report(f"{name}: every item kept with probability k/n", chi < crit,
               f"chi-square {chi:.1f} < {crit:.1f}, df = {n - 1}")
    chi = chi_square_uniform(inclusion_counts(biased_sample, n, k, trials, seed=41))
    report("negative control: 'replace with probability 1/2' is biased", chi > crit,
           f"chi-square {chi:,.0f}")

    rng = random.Random(42)
    items = [(i, float(i + 1)) for i in range(10)]
    total_w = sum(w for _, w in items)
    picks = Counter(weighted_sample(items, 1, rng)[0] for _ in range(trials))
    chi = sum((picks[i] - trials * w / total_w) ** 2 / (trials * w / total_w) for i, w in items)
    report("A-Res, k = 1: P(item i) = w_i / sum w", chi < chi_square_critical(9),
           f"chi-square {chi:.1f} < {chi_square_critical(9):.1f}")

    single, merged = Counter(), Counter()
    rng = random.Random(43)
    for _ in range(5000):
        single.update(weighted_sample(items, 3, rng))
        shards = [weighted_sample(items[:4], 3, rng, with_keys=True),
                  weighted_sample(items[4:], 3, rng, with_keys=True)]
        merged.update(merge_weighted(shards, 3))
    chi = sum((merged[i] - single[i]) ** 2 / (merged[i] + single[i]) for i, _ in items)
    report("merging per-shard A-Res samples == sampling the whole stream",
           chi < chi_square_critical(9), f"two-sample chi-square {chi:.1f}")


def check_similarity():
    print("\n8. MinHash, LSH and SimHash")
    rng = random.Random(51)
    mh = MinHash(100, seed=2)
    within, pairs = 0, 0
    for s in (0.1, 0.3, 0.5, 0.7, 0.9):
        for _ in range(20):
            a, b = set_pair_with_jaccard(s, 60, rng)
            j = jaccard(a, b)
            est = MinHash.estimate(mh.signature(a), mh.signature(b))
            within += abs(est - j) <= 4 * math.sqrt(j * (1 - j) / mh.k) + 1e-9
            pairs += 1
    report("MinHash estimate within 4 sigma of exact Jaccard", within == pairs,
           f"{within}/{pairs} pairs, k = {mh.k}")

    bands, rows = 8, 4
    mh = MinHash(bands * rows, seed=3)
    worst, details = 0.0, []
    for s in (0.2, 0.4, 0.6, 0.8):
        hits, tries = 0, 200
        for _ in range(tries):
            a, b = set_pair_with_jaccard(s, 20, rng)
            sa, sb = mh.signature(a), mh.signature(b)
            hits += any(sa[i * rows:(i + 1) * rows] == sb[i * rows:(i + 1) * rows]
                        for i in range(bands))
        theory = candidate_probability(s, bands, rows)
        sigma = math.sqrt(theory * (1 - theory) / tries) + 0.01
        worst = max(worst, abs(hits / tries - theory) / sigma)
        details.append(f"s={s}: {hits / tries:.2f} vs {theory:.2f}")
    report("LSH candidate rate == 1 - (1 - s^r)^b", worst <= 4.0,
           f"b = {bands}, r = {rows}; " + "; ".join(details))

    mh = MinHash(100, seed=4)
    index = LSHIndex(bands=20, rows=5)
    docs = {}
    for d in range(30):
        docs[f"d{d}"] = random_document(rng, 150)
        docs[f"d{d}-copy"] = mutate(docs[f"d{d}"], 3, rng)
    sigs = {key: mh.signature(shingles(text)) for key, text in docs.items()}
    for key, sig in sigs.items():
        index.insert(key, sig)
    sets = {key: shingles(text) for key, text in docs.items()}
    truth = {(a, b) for a in docs for b in docs if a < b and jaccard(sets[a], sets[b]) >= 0.8}
    found = {(a, b) for a in docs for b in index.query(sigs[a]) if a < b}
    report("LSH index (20 x 5) finds every pair with J >= 0.8 without comparing all pairs",
           truth <= found and len(found) < 2 * len(truth) + 5,
           f"{len(truth)} true pairs, {len(found)} candidates of "
           f"{len(docs) * (len(docs) - 1) // 2} pairs")

    gaps = []
    base = random_document(rng, 300)
    for edits in range(0, 300, 6):
        other = mutate(base, edits, rng) if edits else random_document(rng, 300)
        fa, fb = features(base), features(other)
        predicted = math.acos(min(1.0, cosine(fa, fb))) / math.pi
        gaps.append(hamming(simhash(fa), simhash(fb)) / 64 - predicted)
    report("SimHash: fraction of differing bits ~ angle / pi", abs(statistics.mean(gaps)) < 0.02
           and statistics.pstdev(gaps) < 0.08,
           f"mean gap {statistics.mean(gaps):+.3f}, sd {statistics.pstdev(gaps):.3f}, "
           f"{len(gaps)} pairs")


def main():
    t0 = time.time()
    check_hashing()
    check_bloom()
    check_cuckoo()
    check_cms()
    check_heavy_hitters()
    check_hll()
    check_sampling()
    check_similarity()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Probabilistic check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
