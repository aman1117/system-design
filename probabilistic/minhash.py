"""
Similarity sketches: MinHash, LSH banding and SimHash for near-duplicate detection.

A web crawler fetches billions of pages and a large fraction are near-copies (mirrors,
boilerplate, the same article with a different ad). Comparing every pair is impossible
(10^9 pages = 5 x 10^17 pairs). These sketches make "find everything similar to X" cost
about the same as a hash-table lookup.

Builds, from scratch:

  shingles(text, w)           the set of w-word windows of a document, hashed to 64 bits
  jaccard(A, B)               |A n B| / |A u B|, the exact similarity (the reference)
  MinHash(num_perm)           for each of k random hash functions h_i (a_i x + b_i mod
                              2^61 - 1) keep min h_i over the set. P[min_i(A) == min_i(B)]
                              = J(A, B) (Broder 1997), so the fraction of equal slots
                              estimates J with standard error sqrt(J (1 - J) / k)
  LSHIndex(bands b, rows r)   cut the k = b r signature into b bands of r rows; two docs
                              become candidates if ANY band is identical. P(candidate) =
                              1 - (1 - s^r)^b: an S-curve with threshold ~ (1/b)^(1/r)
  simhash(features)           Charikar 2002: each feature votes +-w on each of 64 bits;
                              the fingerprint is the sign vector. P(bit differs) =
                              angle / pi, so near-duplicates differ in few bits (Google
                              used 64-bit simhashes with Hamming distance <= 3)

Key idea: design a hash where SIMILAR inputs COLLIDE (locality-sensitive hashing), the
opposite of a cryptographic hash.

Run:
    python probabilistic/minhash.py      MinHash accuracy, LSH S-curve, SimHash distances
"""
from __future__ import annotations

import math
import random
from collections import defaultdict

from hashing import MASK64, hash64

MERSENNE61 = (1 << 61) - 1


def shingles(text: str, w: int = 4):
    words = text.lower().split()
    if len(words) < w:
        return {hash64(" ".join(words))}
    return {hash64(" ".join(words[i:i + w])) for i in range(len(words) - w + 1)}


def jaccard(a, b) -> float:
    if not a and not b:
        return 1.0
    return len(a & b) / len(a | b)


class MinHash:
    def __init__(self, num_perm: int = 128, seed: int = 0):
        rng = random.Random(seed)
        self.k = num_perm
        self.coeffs = [(rng.randrange(1, MERSENNE61), rng.randrange(MERSENNE61))
                       for _ in range(num_perm)]

    def signature(self, items):
        xs = [x & MERSENNE61 for x in items]  # 61-bit inputs for the a x + b mod p family
        p = MERSENNE61
        return [min((a * x + b) % p for x in xs) for a, b in self.coeffs]

    @staticmethod
    def estimate(sig_a, sig_b) -> float:
        return sum(1 for x, y in zip(sig_a, sig_b) if x == y) / len(sig_a)


def candidate_probability(s: float, bands: int, rows: int) -> float:
    return 1.0 - (1.0 - s ** rows) ** bands


def lsh_threshold(bands: int, rows: int) -> float:
    """Similarity where the S-curve is steepest, approximately (1/b)^(1/r)."""
    return (1.0 / bands) ** (1.0 / rows)


class LSHIndex:
    def __init__(self, bands: int, rows: int):
        self.b, self.r = bands, rows
        self.tables = [defaultdict(list) for _ in range(bands)]

    def _band_keys(self, sig):
        r = self.r
        return [hash64(repr(tuple(sig[i * r:(i + 1) * r]))) for i in range(self.b)]

    def insert(self, key, sig) -> None:
        if len(sig) < self.b * self.r:
            raise ValueError("signature shorter than bands * rows")
        for table, band_key in zip(self.tables, self._band_keys(sig)):
            table[band_key].append(key)

    def query(self, sig):
        out = set()
        for table, band_key in zip(self.tables, self._band_keys(sig)):
            out.update(table.get(band_key, ()))
        return out


def features(text: str):
    """Bag of words with counts: the weighted features SimHash votes with."""
    f = defaultdict(int)
    for word in text.lower().split():
        f[word] += 1
    return f


def simhash(feats, bits: int = 64) -> int:
    """Charikar's SimHash of a {feature: weight} dict: returns a `bits`-bit int fingerprint.
    Each feature adds +weight to position i if bit i of hash64(feature) is 1, else -weight;
    bit i of the output is 1 iff that total is > 0. Pure function, so P(bit differs) = angle/pi.
    README section 10. Graded by probabilistic_check.py section 8: "SimHash: fraction of
    differing bits ~ angle / pi"."""
    v = [0] * bits
    for feat, weight in feats.items():
        h = hash64(feat)
        for i in range(bits):
            v[i] += weight if (h >> i) & 1 else -weight
    out = 0
    for i in range(bits):
        if v[i] > 0:
            out |= 1 << i
    return out & MASK64


def hamming(a: int, b: int) -> int:
    return bin(a ^ b).count("1")


def cosine(fa, fb) -> float:
    dot = sum(w * fb.get(k, 0) for k, w in fa.items())
    na = math.sqrt(sum(w * w for w in fa.values()))
    nb = math.sqrt(sum(w * w for w in fb.values()))
    return dot / (na * nb)


def random_document(rng: random.Random, n_words: int = 200, vocab: int = 5000) -> str:
    """Synthetic text: words drawn from a Zipf-like vocabulary, so documents share common
    words (like real text) but rarely share 4-word windows unless copied."""
    return " ".join(f"w{int(vocab ** rng.random())}" for _ in range(n_words))


def mutate(text: str, edits: int, rng: random.Random) -> str:
    """A near-duplicate: replace `edits` random words."""
    words = text.split()
    for _ in range(edits):
        words[rng.randrange(len(words))] = f"x{rng.randrange(10**6)}"
    return " ".join(words)


def set_pair_with_jaccard(s: float, union: int, rng: random.Random):
    """Two sets of random 64-bit ints with Jaccard exactly round(s * union) / union."""
    inter = round(s * union)
    pool = [rng.getrandbits(64) for _ in range(union)]
    shared, rest = pool[:inter], pool[inter:]
    half = len(rest) // 2
    return set(shared + rest[:half]), set(shared + rest[half:])


def main():
    rng = random.Random(11)
    mh = MinHash(128, seed=1)
    base = random_document(rng)
    print("MinHash (k = 128, std error <= 0.044) on near-duplicates of a 200-word document;")
    print("SimHash on word counts, with the predicted Hamming distance 64 * angle / pi:")
    fb = features(base)
    for edits in (0, 2, 5, 10, 20, 50):
        other = mutate(base, edits, rng)
        a, b = shingles(base), shingles(other)
        est = MinHash.estimate(mh.signature(a), mh.signature(b))
        fo = features(other)
        pred = 64 * math.acos(min(1.0, cosine(fb, fo))) / math.pi
        print(f"  {edits:>2} words changed: exact J = {jaccard(a, b):.3f}  MinHash = {est:.3f}  "
              f"SimHash Hamming = {hamming(simhash(fb), simhash(fo)):>2} / 64 "
              f"(predicted {pred:4.1f})")
    unrelated = random_document(rng)
    fu = features(unrelated)
    pred = 64 * math.acos(cosine(fb, fu)) / math.pi
    print(f"  unrelated doc:   exact J = {jaccard(shingles(base), shingles(unrelated)):.3f}"
          f"                  SimHash Hamming = {hamming(simhash(fb), simhash(fu))} / 64 "
          f"(predicted {pred:4.1f}; cosine {cosine(fb, fu):.2f}: common words are shared)")
    print("\nLSH S-curve, b = 20 bands x r = 5 rows: P(candidate) = 1 - (1 - s^5)^20")
    for s in (0.2, 0.4, 0.5, 0.6, 0.8, 0.9):
        print(f"  s = {s:.1f}: {candidate_probability(s, 20, 5):.3f}")
    print(f"  threshold ~ (1/b)^(1/r) = {lsh_threshold(20, 5):.3f}")


if __name__ == "__main__":
    main()
