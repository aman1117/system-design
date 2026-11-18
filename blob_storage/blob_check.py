"""
Correctness checks for everything in blob_storage/: every fast or clever implementation is
compared with a brute-force reference, a closed-form formula or an invariant, over seeded
random trials, and each idea has a negative control that must FAIL the same test.

  1. GF(256): table multiply == shift-and-XOR multiply for all 65,536 pairs; every non-zero
     element has an inverse; multiplication distributes over XOR (exhaustively, via linearity);
     2 generates the whole multiplicative group; matrix inverse
  2. Reed-Solomon: every k-subset of n shards rebuilds the data exactly (RS(4,2), RS(6,3)
     exhaustive; RS(10,4) all 1,001 patterns by rank + sampled decodes); any > n - k losses
     fail cleanly; naive [I ; Vandermonde] is NOT MDS (negative control); LRC(12,2,2) survives
     every 3-loss pattern, 86% of 4-loss patterns, and repairs one shard from 6 reads
  3. Chunking: lossless; CDC re-synchronises after an insertion while fixed-size chunking
     shifts everything after the edit (negative control); FastCDC narrows the size spread
  4. Object store: dedup stores each unique chunk once; refcounts == mark-and-sweep after a
     random workload; GC frees exactly the unreferenced chunks; multipart == original; range
     reads; m node failures survived, m + 1 fail cleanly; bit rot found by scrub and repaired;
     GC without a grace period races with dedup (negative control); presigned URLs
  5. Durability: Markov MTTDL == closed form for 2 replicas; the MDS approximation; the
     Monte-Carlo simulation agrees with the Markov chain; correlated-failure formula == sim
  6. Availability zones: AZ-aware placement keeps <= ceil(n/z) shards per zone, so RS(6,3) over
     3 AZs reads every chunk through each AZ outage, while zone-blind placement loses chunks
     (negative control); the AZ-loss margin formula == brute force over loss patterns; with an
     AZ down one more failure loses data (margin 0); repair reads k - (n/z - 1) shards across
     zones; degraded range reads cost 1 + (k - 1)/z shards on average

Run:
    python blob_storage/blob_check.py
"""
from __future__ import annotations

import itertools
import random
import time

import gf256
from chunking import (fastcdc_chunks, fixed_chunks, gear_chunks, make_corpus, rabin_chunks,
                      size_stats, dedup_stats, chunk_digests, edit)
from durability import (Scheme, az_extra_failures, brute_az_extra_failures,
                        cross_az_repair_reads, degraded_read_amplification, mds, mttdl,
                        mttdl_approx, mttdl_two_replicas, replication, simulate_mttdl,
                        simulate_simultaneous_loss, simultaneous_loss_prob)
from object_store import ChunkStore, Clock, NotFound, ObjectStore
from reed_solomon import LRC, DecodeError, ReedSolomon, join, recoverable_fraction, split

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


# ====================================================================== 1. GF(256)

def check_field() -> None:
    print("\n1. GF(256) field arithmetic")
    bad = sum(gf256.mul(a, b) != gf256.mul_slow(a, b) for a in range(256) for b in range(256))
    report("log/exp table multiply == shift-and-XOR multiply", bad == 0,
           f"{bad} mismatches over all 65,536 pairs")

    inv_ok = all(gf256.mul(a, gf256.inv(a)) == 1 for a in range(1, 256))
    div_ok = all(gf256.mul(gf256.div(a, b), b) == a for a in range(256) for b in range(1, 256))
    powers = {gf256.EXP[i] for i in range(255)}
    report("every non-zero byte has an inverse; (a / b) * b == a; 2 generates all 255",
           inv_ok and div_ok and len(powers) == 255 and 0 not in powers,
           f"{len(powers)} distinct powers of 2")

    # x -> a*x distributes over XOR for ALL b, c  <=>  it is GF(2)-linear  <=>  a*b equals the
    # XOR of a*(bit) over the set bits of b. Checking that for every (a, b) is exhaustive.
    basis = [[gf256.mul(a, 1 << j) for j in range(8)] for a in range(256)]
    bad = 0
    for a in range(256):
        for b in range(256):
            acc = 0
            for j in range(8):
                if b >> j & 1:
                    acc ^= basis[a][j]
            bad += acc != gf256.mul(a, b)
    rng = random.Random(1)
    assoc = all(gf256.mul(gf256.mul(a, b), c) == gf256.mul(a, gf256.mul(b, c))
                for a, b, c in ((rng.randrange(256), rng.randrange(256), rng.randrange(256))
                                for _ in range(100_000)))
    report("a*(b+c) == a*b + a*c for all a,b,c (via linearity); (ab)c == a(bc)",
           bad == 0 and assoc, f"{bad} failures over 65,536 (a,b); 100,000 random triples")

    ok = 0
    for n in (2, 4, 8, 12):
        for _ in range(10):
            m = [[rng.randrange(256) for _ in range(n)] for _ in range(n)]
            if gf256.rank(m) < n:
                continue
            ok += gf256.mat_mul(m, gf256.mat_inv(m)) == gf256.identity(n)
    shard = rng.randbytes(1000)
    vec_ok = all(gf256.mul_bytes(c, shard) == bytes(gf256.mul(c, x) for x in shard)
                 for c in range(256))
    report("M * inv(M) == I; mul_bytes (bytes.translate) == elementwise mul",
           ok >= 35 and vec_ok, f"{ok} random invertible matrices up to 12x12")


# ====================================================================== 2. Reed-Solomon

def check_reed_solomon() -> None:
    print("\n2. Reed-Solomon and LRC")
    rng = random.Random(2)
    for k, m in ((4, 2), (6, 3)):
        for kind in ("cauchy", "vandermonde"):
            code = ReedSolomon(k, m, kind)
            subsets = 0
            exact = True
            for keep in itertools.combinations(range(code.n), k):
                data = rng.randbytes(rng.randrange(1, 3000))
                shards = code.encode(split(data, k)[0])
                got = join(code.decode({i: shards[i] for i in keep}), len(data))
                exact &= got == data
                subsets += 1
            report(f"RS({k},{m}) {kind}: every k-subset of shards rebuilds the data", exact,
                   f"{subsets} of {subsets} subsets exact")

    code = ReedSolomon(10, 4)
    patterns = list(itertools.combinations(range(14), 4))
    all_rank = all(code.recoverable(set(p)) for p in patterns)
    data = rng.randbytes(50_000)
    shards = code.encode(split(data, 10)[0])
    sampled = rng.sample(patterns, 60)
    decodes = all(join(code.decode({i: s for i, s in enumerate(shards) if i not in lost}),
                       len(data)) == data for lost in sampled)
    report("RS(10,4): all 1,001 four-loss patterns full rank; sampled decodes exact",
           all_rank and decodes, "1,001 rank tests, 60 decodes of 50 KB")

    code = ReedSolomon(6, 3)
    shards = code.encode(split(b"x" * 600, 6)[0])
    clean = 0
    for lost in itertools.combinations(range(9), 4):
        try:
            code.decode({i: s for i, s in enumerate(shards) if i not in lost})
        except DecodeError:
            clean += 1
    report("RS(6,3): every 4-loss pattern raises DecodeError (no silent garbage)", clean == 126,
           f"{clean} of 126 patterns rejected")

    naive_bad = 1001 - recoverable_fraction(ReedSolomon(10, 4, "naive"), 4)[0]
    report("negative control: naive [I ; Vandermonde] RS(10,4) is NOT MDS", naive_bad > 0,
           f"{naive_bad} of 1,001 four-loss patterns unrecoverable")

    lrc = LRC(12, 2, 2)
    three = recoverable_fraction(lrc, 3)
    four = recoverable_fraction(lrc, 4)
    report("LRC(12,2,2): all 3-loss patterns recoverable, 86% of 4-loss patterns (the maximum)",
           three[0] == three[1] and four[0] == 1568,
           f"{three[0]}/{three[1]} and {four[0]}/{four[1]} = {four[0] / four[1]:.1%}")
    data = rng.randbytes(12 * 1000)
    shards = lrc.encode(split(data, 12)[0])
    local_ok = all(lrc.local_repair(i, {j: s for j, s in enumerate(shards) if j != i})
                   == shards[i] for i in range(14))
    reads = [lrc.repair_reads(i) for i in range(16)]
    report("LRC local repair: XOR of 6 group members == the lost shard", local_ok
           and reads[:14] == [6] * 14, f"reads per lost shard {sorted(set(reads))}; RS(12,4): 12")


# ====================================================================== 3. chunking

def check_chunking() -> None:
    print("\n3. Chunking and deduplication")
    data = make_corpus(192 * 1024, seed=5)
    chunkers = {"fixed": lambda d: fixed_chunks(d, 4096),
                "rabin": lambda d: rabin_chunks(d, 4096, 1024, 16384),
                "gear": lambda d: gear_chunks(d, 4096, 1024, 16384),
                "fastcdc": lambda d: fastcdc_chunks(d, 4096, 1024, 16384)}
    bounds_ok = True
    for name, fn in chunkers.items():
        chunks = fn(data)
        bounds_ok &= b"".join(chunks) == data
        if name != "fixed":
            bounds_ok &= all(1024 <= len(c) <= 16384 for c in chunks[:-1])
    report("every chunker is lossless; CDC chunk sizes within [min, max]", bounds_ok)

    rng = random.Random(4)
    new = edit(data, rng, "insert", length=16, pos=len(data) // 2)
    reuse = {}
    for name, fn in chunkers.items():
        frac, fresh, total = dedup_stats(chunk_digests(data, fn), new, fn)
        reuse[name] = (frac, fresh)
    cdc_ok = all(reuse[n][1] <= 2 for n in ("rabin", "gear", "fastcdc"))
    report("CDC re-synchronises: one insertion changes at most 2 chunks", cdc_ok,
           ", ".join(f"{n} {reuse[n][0]:.1%} reused, {reuse[n][1]} new"
                     for n in ("rabin", "gear", "fastcdc")))
    report("negative control: fixed-size chunking shifts every block after the edit",
           not reuse["fixed"][1] <= 2,
           f"fixed {reuse['fixed'][0]:.1%} reused, {reuse['fixed'][1]} new chunks")

    big = make_corpus(512 * 1024, seed=6)
    g = size_stats(gear_chunks(big, 4096, 1024, 16384)[:-1])
    f = size_stats(fastcdc_chunks(big, 4096, 1024, 16384)[:-1])
    report("FastCDC normalized chunking narrows the chunk-size distribution",
           f[1] < 0.7 * g[1], f"stdev {f[1]:.0f} vs Gear {g[1]:.0f} bytes; means "
                              f"{f[0]:.0f} vs {g[0]:.0f}")


# ====================================================================== 4. object store

def check_object_store() -> None:
    print("\n4. Object store")
    rng = random.Random(7)
    store = ObjectStore(min_part_size=8 * 1024)
    store.create_bucket("b")
    blob = rng.randbytes(60_000)
    for i in range(5):
        store.put_object("b", f"copy-{i}", blob)
    cs = store.chunks
    report("dedup: 5 identical objects store their chunks once",
           cs.bytes_written == len(blob) and cs.logical_bytes() == len(blob),
           f"{5 * len(blob):,} bytes PUT, {cs.bytes_written:,} written, physical "
           f"{cs.physical_bytes():,} = {cs.physical_bytes() / len(blob):.2f}x (RS(4,2))")

    # A random workload against a shadow dict; then refcounts must equal mark-and-sweep.
    store = ObjectStore(min_part_size=4 * 1024)
    store.create_bucket("b")
    shadow = {}
    pool = [rng.randbytes(rng.randrange(1, 30_000)) for _ in range(6)]
    open_uploads = []
    for step in range(300):
        op = rng.random()
        key = f"k{rng.randrange(12)}"
        if op < 0.4:
            base = rng.choice(pool)
            data = edit(base, rng, rng.choice(["insert", "delete", "overwrite"]), 8)
            store.put_object("b", key, data)
            shadow[key] = data
        elif op < 0.55:
            store.delete_object("b", key)
            shadow.pop(key, None)
        elif op < 0.65:
            uid = store.create_multipart_upload("b", key)
            open_uploads.append((uid, key, {}))
        elif open_uploads:
            uid, key, parts = rng.choice(open_uploads)
            if rng.random() < 0.7 or len(parts) < 2:
                n = rng.randrange(1, 4)
                parts[n] = rng.choice(pool)[:rng.randrange(4096, 20_000)]
                parts[n] = parts[n] if len(parts[n]) >= 4096 else parts[n] + bytes(4096)
                store.upload_part(uid, n, parts[n])
            else:
                open_uploads.remove((uid, key, parts))
                if rng.random() < 0.3:
                    store.abort_multipart_upload(uid)
                else:
                    order = sorted(parts)
                    etags = [(n, store.uploads[uid].parts[n][1]) for n in order]
                    store.complete_multipart_upload(uid, etags)
                    shadow[key] = b"".join(parts[n] for n in order)
        if step % 50 == 0:
            store.clock.advance(10)
    refs = store.referenced_digests()
    counts_ok = all(info.refcount == refs.get(d, 0) for d, info in cs_items(store))
    reads_ok = all(store.get_object("b", k) == v for k, v in shadow.items())
    report("after 300 random ops: refcounts == mark-and-sweep, every object == shadow copy",
           counts_ok and reads_ok, f"{len(shadow)} live objects, {len(refs)} referenced "
                                   f"chunks, {len(open_uploads)} uploads in flight")
    store.clock.advance(3600)
    before = set(store.chunks.chunks)
    freed = set(store.chunks.gc(grace_s=60))
    report("GC frees exactly the unreferenced chunks, and nothing live breaks",
           freed == before - set(refs) and set(store.chunks.chunks) == set(refs)
           and all(store.get_object("b", k) == v for k, v in shadow.items()),
           f"freed {len(freed)}, kept {len(store.chunks.chunks)}")

    store = ObjectStore(min_part_size=64 * 1024)
    store.create_bucket("b")
    blob = rng.randbytes(250_000)
    uid = store.create_multipart_upload("b", "big")
    parts = [blob[i:i + 100_000] for i in range(0, len(blob), 100_000)]
    etags = {}
    for n in (2, 3, 1, 2):                    # out of order, plus one retry of part 2
        etags[n] = store.upload_part(uid, n, parts[n - 1])
    v = store.complete_multipart_upload(uid, [(n, etags[n]) for n in (1, 2, 3)])
    whole = store.get_object("b", "big")
    ranges_ok = all(store.get_object("b", "big", byte_range=(a, a + ln)) == blob[a:a + ln]
                    for a, ln in ((rng.randrange(250_000), rng.randrange(1, 40_000))
                                  for _ in range(30)))
    report("multipart (out of order + retried part) == original; range reads == slices",
           whole == blob and v.etag.endswith("-3") and ranges_ok and not store.uploads,
           f"ETag {v.etag[:10]}...-3, 30 random ranges")
    uid = store.create_multipart_upload("b", "bad")
    e1 = store.upload_part(uid, 1, b"tiny")
    e2 = store.upload_part(uid, 2, b"tail")
    rejected = 0
    for plan in ([(2, e2), (1, e1)], [(1, e1), (2, e2)], [(1, "0" * 32)]):
        try:
            store.complete_multipart_upload(uid, plan)
        except ValueError:
            rejected += 1
    report("multipart rejects out-of-order lists, undersized parts, wrong ETags",
           rejected == 3, f"{rejected} of 3 rejected")

    store = ObjectStore()
    store.create_bucket("b")
    objs = {f"o{i}": rng.randbytes(rng.randrange(1000, 40_000)) for i in range(20)}
    for k, d in objs.items():
        store.put_object("b", k, d)
    for nid in (1, 6):
        store.chunks.nodes[nid].fail()
    survived = all(store.get_object("b", k) == d for k, d in objs.items())
    store.chunks.nodes[3].fail()
    failed_cleanly = 0
    for k in objs:
        try:
            store.get_object("b", k)
        except DecodeError:
            failed_cleanly += 1
    report("RS(4,2) over 8 nodes: 2 dead nodes survived; a 3rd fails reads cleanly",
           survived and failed_cleanly > 0,
           f"{len(objs)} objects readable with 2 dead; {failed_cleanly} raise DecodeError with 3")

    store = ObjectStore()
    store.create_bucket("b")
    for k, d in objs.items():
        store.put_object("b", k, d)
    cs = store.chunks
    rotten = set()
    for digest, info in list(cs.chunks.items()):
        for i in rng.sample(range(6), rng.randrange(0, 3)):      # at most m = 2 per chunk
            cs.nodes[info.placement[i]].corrupt((digest, i), rng)
            rotten.add((digest, i))
    reads_ok = all(store.get_object("b", k) == d for k, d in objs.items())
    found = set(cs.scrub())
    fixed = cs.repair()
    report("bit rot: CRC turns rotten shards into erasures; scrub finds all; repair heals",
           reads_ok and found == rotten and fixed == len(rotten) and not cs.scrub(),
           f"{len(rotten)} flipped shards, {len(found)} found, {fixed} rebuilt")

    def race(grace_s: float) -> bool:
        """Upload B finds its chunk already stored (dedup, no upload); meanwhile object A,
        the chunk's only owner, is deleted and GC runs; then B commits."""
        st = ObjectStore()
        st.create_bucket("b")
        data = rng.randbytes(3000)
        st.put_object("b", "A", data)
        st.clock.advance(3600)
        manifest = st.stage(data)                  # dedup hit: touches, uploads nothing
        st.delete_object("b", "A")
        st.chunks.gc(grace_s=grace_s)
        try:
            st.commit("b", "B", manifest, "etag")
            return st.get_object("b", "B") == data
        except (IOError, NotFound):
            return False
    report("GC with a grace period is safe against the dedup race", race(grace_s=600))
    report("negative control: GC with no grace period loses the racing upload",
           not race(grace_s=0), "commit finds its deduplicated chunk already collected")

    store = ObjectStore()
    store.create_bucket("b")
    url = store.presign("GET", "b", "photo.jpg", expires_in=300)
    ok_now = store.verify_presigned("GET", url)
    tampered = store.verify_presigned("GET", url.replace("photo.jpg", "other.jpg"))
    wrong_method = store.verify_presigned("PUT", url)
    store.clock.advance(301)
    expired = store.verify_presigned("GET", url)
    report("presigned URL: valid until expiry; tampered key, wrong method, expired rejected",
           ok_now and not tampered and not wrong_method and not expired)


def cs_items(store: ObjectStore):
    return list(store.chunks.chunks.items())


# ====================================================================== 5. durability

def check_durability() -> None:
    print("\n5. Durability")
    afr, mttr = 0.02, 12.0
    exact = mttdl(replication(2), afr, mttr)
    closed = mttdl_two_replicas(afr, mttr)
    report("Markov MTTDL == (3 lam + mu) / (2 lam^2) for 2 replicas",
           abs(exact / closed - 1) < 1e-9, f"{exact / 8766:.4g} years both")

    errs = []
    for s in (replication(3), mds("RS(6,3)", 9, 6), mds("RS(10,4)", 14, 10)):
        errs.append(abs(mttdl_approx(s, afr, mttr) / mttdl(s, afr, mttr) - 1))
    report("closed-form f! mu^f (n-f-1)! / (n! lam^(f+1)) within 1% of exact (lam << mu)",
           max(errs) < 0.01, f"max relative error {max(errs):.2e}")

    for scheme, a, h in ((replication(3), 0.5, 1500.0), (mds("RS(4,2)", 6, 4), 0.5, 1500.0),
                         (Scheme("LRC-like", 6, 4, [1.0, 1.0, 0.6, 0.0], 4), 0.5, 1500.0)):
        exact = mttdl(scheme, a, h)
        sims = simulate_mttdl(scheme, a, h, trials=3000, seed=12)
        mean = sum(sims) / len(sims)
        se = (sum((x - mean) ** 2 for x in sims) / (len(sims) - 1)) ** 0.5 / len(sims) ** 0.5
        z = (mean - exact) / se
        report(f"Monte-Carlo MTTDL == Markov for {scheme.name}", abs(z) < 3,
               f"sim {mean:,.0f} h vs exact {exact:,.0f} h, z = {z:+.2f}, 3,000 runs")

    nines = [mttdl(replication(3), afr, h) for h in (1, 4, 16, 64)]
    report("shorter MTTR -> longer MTTDL; ~mu^2 scaling for 3 replicas",
           all(a > b for a, b in zip(nines, nines[1:])) and 13 < nines[0] / nines[1] < 17,
           f"MTTR 1 h vs 4 h: MTTDL ratio {nines[0] / nines[1]:.1f} (theory 16)")

    errs = []
    for placement in ("random", "copyset"):
        p = simultaneous_loss_prob(30, 3, 6, 40, placement)
        sim = simulate_simultaneous_loss(30, 3, 6, 40, placement, trials=4000, seed=3)
        se = max((p * (1 - p) / 4000) ** 0.5, 1e-9)
        errs.append((placement, p, sim, abs(sim - p) / se))
    report("correlated failure: P(loss) formula == simulation (random and copyset)",
           all(z < 3 for *_, z in errs),
           "; ".join(f"{n} {p:.3f} vs {s:.3f}" for n, p, s, _ in errs))


# ====================================================================== 6. zones

def zone_store(zones: int, seed: int = 21):
    """RS(6,3) over 12 nodes (node i in AZ i % 3), 60 random 6,000-byte chunks."""
    store = ChunkStore(num_nodes=12, k=6, m=3, zones=zones)
    rng = random.Random(seed)
    data = {}
    for _ in range(60):
        chunk = bytes(rng.randrange(256) for _ in range(6000))
        digest, _ = store.put(chunk)
        data[digest] = chunk
    return store, data


def readable(store, data) -> int:
    ok = 0
    for digest, chunk in data.items():
        try:
            ok += store.get(digest) == chunk
        except DecodeError:
            pass
    return ok


def check_zones() -> None:
    print("\n6. Availability zones (RS(6,3) over 3 AZs x 4 nodes)")
    store, data = zone_store(3)
    per_zone = max(sum(1 for nid in info.placement if nid % 3 == z)
                   for info in store.chunks.values() for z in range(3))
    reads = []
    for z in range(3):
        store.zone_outage(z)
        reads.append(readable(store, data))
        store.zone_restore(z)
    report("AZ-aware placement: <= ceil(9/3) = 3 = m shards per AZ; every chunk reads back "
           "through each AZ outage", per_zone == 3 and reads == [60, 60, 60],
           f"max {per_zone} shards in one AZ; readable during each outage {reads}")

    blind, bdata = zone_store(1)
    worst, lost = 0, []
    for z in range(3):
        worst = max([worst] + [sum(1 for nid in info.placement if nid % 3 == z)
                               for info in blind.chunks.values()])
        for n in blind.nodes:
            if n.id % 3 == z:
                n.outage()
        lost.append(60 - readable(blind, bdata))
        for n in blind.nodes:
            n.restore()
    report("negative control: zone-blind rendezvous placement loses chunks in an AZ outage",
           worst > 3 and sum(lost) > 0,
           f"up to {worst} shards in one AZ; unreadable per AZ outage {lost}")

    cases = [(k, m, z) for k, m, z in ((1, 2, 3), (4, 2, 3), (6, 3, 3), (10, 4, 3), (6, 6, 3),
                                       (9, 3, 4), (8, 4, 4), (10, 5, 3))]
    got = [(brute_az_extra_failures(ReedSolomon(k, m), z), az_extra_failures(k, m, z))
           for k, m, z in cases]
    report("survives AZ loss + d more iff m >= ceil(n/z) + d: formula == brute force (rank "
           "test over every loss pattern)", all(a == max(b, -1) for a, b in got),
           ", ".join(f"{'3x' if k == 1 else f'RS({k},{m})'}/{z} AZ: {a:+d}"
                     for (k, m, z), (a, _) in zip(cases, got)))

    store.zone_outage(0)
    victim = next(n for n in store.nodes if n.id % 3 == 1)
    victim.fail()
    left = readable(store, data)
    report("with an AZ down the margin is 0: one more disk failure makes chunks unreadable",
           az_extra_failures(6, 3, 3) == 0 and left < 60,
           f"{60 - left} of 60 chunks unreadable after AZ 0 + node {victim.id}")
    store, data = zone_store(3)

    store.nodes[4].fail()
    rebuilt = store.repair()
    per_zone = max(sum(1 for nid in info.placement if nid % 3 == z)
                   for info in store.chunks.values() for z in range(3))
    shard = 1000
    want = cross_az_repair_reads(6, 3, 3) * shard * rebuilt
    report("repair keeps the zone cap and reads k - (n/z - 1) = 4 of its 6 helper shards "
           "across AZs", store.cross_zone_repair_bytes == want and per_zone == 3
           and readable(store, data) == 60,
           f"{rebuilt} shards rebuilt, {store.cross_zone_repair_bytes:,} of "
           f"{store.repair_read_bytes:,} helper bytes cross-AZ (formula {want:,})")

    total = count = 0
    for z in range(3):
        store.zone_outage(z)
        for digest, chunk in data.items():
            for j in range(6):
                piece, cost = store.read_data_shard(digest, j)
                assert piece == chunk[j * shard:(j + 1) * shard]
                total += cost
                count += 1
        store.zone_restore(z)
    amp = total / count
    report("degraded range reads during an AZ outage cost 1 + (k - 1)/z shards on average",
           abs(amp - degraded_read_amplification(6, 3)) < 1e-9,
           f"{amp:.3f} shard reads per range read vs {degraded_read_amplification(6, 3):.3f}; "
           f"healthy: 1")


def main():
    t0 = time.time()
    check_field()
    check_reed_solomon()
    check_chunking()
    check_object_store()
    check_durability()
    check_zones()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Blob storage check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
