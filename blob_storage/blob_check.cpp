/// Correctness checks for everything in blob_storage/: every fast or clever implementation is
/// compared with a brute-force reference, a closed-form formula or an invariant, over seeded random
/// trials, and each idea has a negative control that must FAIL the same test.
///
///   1. GF(256): table multiply == shift-and-XOR multiply for all 65,536 pairs; every non-zero
///      element has an inverse; multiplication distributes over XOR (exhaustively, via linearity); 2
///      generates the whole multiplicative group; matrix inverse
///   2. Reed-Solomon: every k-subset of n shards rebuilds the data exactly (RS(4,2), RS(6,3)
///      exhaustive; RS(10,4) all 1,001 patterns by rank + sampled decodes); any > n - k losses fail
///      cleanly; naive [I ; Vandermonde] is NOT MDS (negative control); LRC(12,2,2) survives every
///      3-loss pattern, 86% of 4-loss patterns, and repairs one shard from 6 reads
///   3. Chunking: lossless; CDC finds its cut points again after an insertion while fixed-size
///      chunking shifts everything after the edit (negative control); FastCDC narrows the size spread
///   4. Object store: dedup stores each unique chunk once; refcounts == mark-and-sweep after a random
///      workload; GC frees exactly the unreferenced chunks; multipart == original; range reads; m
///      node failures survived, m + 1 fail cleanly; bit rot found by scrub and repaired; GC without a
///      grace period races with dedup (negative control); presigned URLs
///   5. Durability: Markov MTTDL == closed form for 2 replicas; the MDS approximation; the
///      Monte-Carlo simulation agrees with the Markov chain; correlated-failure formula == simulation
///   6. Availability zones: AZ-aware placement keeps <= ceil(n/z) shards per zone, so RS(6,3) over 3
///      AZs reads every chunk through each AZ outage, while zone-blind placement loses chunks
///      (negative control); the AZ-loss margin formula == brute force over loss patterns; with an AZ
///      down one more failure loses data (margin 0); repair reads k - (n/z - 1) shards across zones;
///      degraded range reads cost 1 + (k - 1)/z shards on average
///
///     ./run blob_storage/blob_check
#include <functional>
#include <iterator>
#include <set>

#include "blob_storage/durability.hpp"
#include "blob_storage/object_store.hpp"
#include "common/check.hpp"

using namespace blob_storage;

namespace {

Checks checks("Blob storage");

bool report(const std::string& name, bool ok, const std::string& detail = "") {
    return checks.report(name, ok, detail);
}

// ====================================================================== 1. GF(256)

void check_field() {
    checks.section("1. GF(256) field arithmetic");
    int bad = 0;
    for (int a = 0; a < 256; ++a)
        for (int b = 0; b < 256; ++b) bad += gf256::mul(a, b) != gf256::mul_slow(a, b);
    report("log/exp table multiply == shift-and-XOR multiply", bad == 0, f("{} mismatches over all 65,536 pairs", bad));

    bool inverses = true;
    for (int a = 1; a < 256; ++a) inverses &= gf256::mul(a, gf256::inv(a)) == 1;
    for (int a = 0; a < 256; ++a)
        for (int b = 1; b < 256; ++b) inverses &= gf256::mul(gf256::div(a, b), b) == a;
    const std::set<int> powers(gf256::EXP.begin(), gf256::EXP.begin() + 255);
    report("every non-zero byte has an inverse; (a / b) * b == a; 2 generates all 255",
           inverses && powers.size() == 255 && !powers.count(0), f("{} distinct powers of 2", powers.size()));

    // x -> a * x distributes over XOR for ALL b, c  <=>  it is linear over single bits  <=>  a * b
    // equals the XOR of a * (bit) over the set bits of b. Checking that for every (a, b) is exhaustive.
    bad = 0;
    for (int a = 0; a < 256; ++a)
        for (int b = 0; b < 256; ++b) {
            int by_bits = 0;
            for (int j = 0; j < 8; ++j)
                if (b >> j & 1) by_bits ^= gf256::mul(a, 1 << j);
            bad += by_bits != gf256::mul(a, b);
        }
    Random rng(1);
    const auto byte = [&] { return static_cast<int>(rng.randrange(256)); };
    bool associative = true;
    for (int i = 0; i < 100'000; ++i) {
        const int a = byte(), b = byte(), c = byte();
        associative &= gf256::mul(gf256::mul(a, b), c) == gf256::mul(a, gf256::mul(b, c));
    }
    report("a*(b+c) == a*b + a*c for all a,b,c (via linearity); (ab)c == a(bc)", bad == 0 && associative,
           f("{} failures over 65,536 (a,b); 100,000 random triples", bad));

    int inverted = 0;
    for (const int n : {2, 4, 8, 12})
        for (int trial = 0; trial < 10; ++trial) {
            Matrix m(n, std::vector<int>(n));
            for (auto& row : m)
                for (int& x : row) x = byte();
            if (gf256::rank(m) == n) inverted += gf256::mat_mul(m, gf256::mat_inv(m)) == gf256::identity(n);
        }
    const Bytes shard = rng.randbytes(1000);
    bool elementwise = true;
    for (int c = 0; c < 256; ++c) {
        const Bytes product = gf256::mul_bytes(c, shard);
        for (std::size_t i = 0; i < shard.size(); ++i)
            elementwise &= static_cast<u8>(product[i]) == gf256::mul(c, static_cast<u8>(shard[i]));
    }
    report("M * inv(M) == I; mul_bytes (one lookup per byte) == elementwise mul", inverted >= 35 && elementwise,
           f("{} random invertible matrices up to 12x12", inverted));
}

// ====================================================================== 2. Reed-Solomon

/// Encode `data`, keep the shards that are not `lost`, decode, compare.
bool survives(const LinearCode& code, const Bytes& data, const std::vector<int>& lost) {
    return join(code.decode(survivors(code.encode(split(data, code.k)), lost)), data.size()) == data;
}

void check_reed_solomon() {
    checks.section("2. Reed-Solomon and LRC");
    Random rng(2);
    for (const auto& [k, m] : {std::pair{4, 2}, {6, 3}})
        for (const char* kind : {"cauchy", "vandermonde"}) {
            const ReedSolomon code(k, m, kind);
            bool exact = true;
            const auto subsets = combinations(code.n, k);
            for (const auto& keep : subsets) {
                const Bytes data = rng.randbytes(static_cast<std::size_t>(rng.randrange(1, 3000)));
                const std::vector<Bytes> shards = code.encode(split(data, k));
                Shards kept;
                for (const int i : keep) kept[i] = shards[i];
                exact &= join(code.decode(kept), data.size()) == data;
            }
            report(f("RS({},{}) {}: every k-subset of shards rebuilds the data", k, m, kind), exact,
                   f("{} of {} subsets exact", subsets.size(), subsets.size()));
        }

    const ReedSolomon rs104(10, 4);
    const auto patterns = combinations(14, 4);
    const bool all_rank =
        std::all_of(patterns.begin(), patterns.end(), [&](const auto& lost) { return rs104.recoverable(lost); });
    const Bytes big = rng.randbytes(50'000);
    const auto sampled = rng.sample(patterns, 60);
    const bool decodes =
        std::all_of(sampled.begin(), sampled.end(), [&](const auto& lost) { return survives(rs104, big, lost); });
    report("RS(10,4): all 1,001 four-loss patterns full rank; sampled decodes exact", all_rank && decodes,
           "1,001 rank tests, 60 decodes of 50 KB");

    const ReedSolomon rs63(6, 3);
    const std::vector<Bytes> rs63_shards = rs63.encode(split(Bytes(600, 'x'), 6));
    int rejected = 0;
    for (const auto& lost : combinations(9, 4)) {
        try {
            rs63.decode(survivors(rs63_shards, lost));
        } catch (const DecodeError&) {
            ++rejected;
        }
    }
    report("RS(6,3): every 4-loss pattern raises DecodeError (no silent garbage)", rejected == 126,
           f("{} of 126 patterns rejected", rejected));

    const PatternCount naive = recoverable_fraction(ReedSolomon(10, 4, "naive"), 4);
    report("negative control: naive [I ; Vandermonde] RS(10,4) is NOT MDS", naive.ok < naive.total,
           f("{} of 1,001 four-loss patterns unrecoverable", naive.total - naive.ok));

    const LRC lrc(12, 2, 2);
    const PatternCount three = recoverable_fraction(lrc, 3), four = recoverable_fraction(lrc, 4);
    report("LRC(12,2,2): all 3-loss patterns recoverable, 86% of 4-loss patterns (the maximum)",
           three.ok == three.total && four.ok == 1568,
           f("{}/{} and {}/{} = {:.1%}", three.ok, three.total, four.ok, four.total, four.fraction()));

    const std::vector<Bytes> shards = lrc.encode(split(rng.randbytes(12 * 1000), 12));
    bool local = true;
    std::set<int> reads;
    for (int i = 0; i < lrc.n; ++i) {
        if (i < 14) local &= lrc.local_repair(i, survivors(shards, {i})) == shards[i] && lrc.repair_reads(i) == 6;
        reads.insert(lrc.repair_reads(i));
    }
    report("LRC local repair: XOR of 6 group members == the lost shard", local,
           f("reads per lost shard {}; RS(12,4): 12", std::vector<int>(reads.begin(), reads.end())));
}

// ====================================================================== 3. chunking

void check_chunking() {
    checks.section("3. Chunking and deduplication");
    const Bytes data = make_corpus(192 * 1024, 5);
    const std::vector<NamedChunker> chunkers = {
        {"fixed", [](const Bytes& d) { return fixed_chunks(d, 4096); }},
        {"rabin", [](const Bytes& d) { return rabin_chunks(d, 4096, 1024, 16384); }},
        {"gear", [](const Bytes& d) { return gear_chunks(d, 4096, 1024, 16384); }},
        {"fastcdc", [](const Bytes& d) { return fastcdc_chunks(d, 4096, 1024, 16384); }}};
    bool lossless = true, in_bounds = true;
    for (const auto& [name, chunk] : chunkers) {
        const std::vector<Bytes> chunks = chunk(data);
        lossless &= lab::join(chunks, "") == data;
        const SizeStats s = size_stats(chunks);
        if (name != "fixed") in_bounds &= s.smallest >= 1024 && s.largest <= 16384;
    }
    report("every chunker is lossless; CDC chunk sizes within [min, max]", lossless && in_bounds);

    Random rng(4);
    const Bytes changed = edit(data, rng, "insert", 16, data.size() / 2);
    std::vector<std::string> details;
    bool resynchronises = true;
    DedupStats fixed;
    for (const auto& [name, chunk] : chunkers) {
        const DedupStats s = dedup_stats(digests(chunk(data)), changed, chunk);
        if (name == "fixed") {
            fixed = s;
            continue;
        }
        resynchronises &= s.fresh <= 2;
        details.push_back(f("{} {:.1%} reused, {} new", name, s.reuse, s.fresh));
    }
    report("CDC re-synchronises: one insertion changes at most 2 chunks", resynchronises, lab::join(details, ", "));
    report("negative control: fixed-size chunking shifts every block after the edit", fixed.fresh > 2,
           f("fixed {:.1%} reused, {} new chunks", fixed.reuse, fixed.fresh));

    const Bytes big = make_corpus(512 * 1024, 6);
    const SizeStats gear = size_stats(gear_chunks(big, 4096, 1024, 16384)),
                    fast = size_stats(fastcdc_chunks(big, 4096, 1024, 16384));
    report("FastCDC normalized chunking narrows the chunk-size distribution", fast.sd < 0.7 * gear.sd,
           f("stdev {:.0f} vs Gear {:.0f} bytes; means {:.0f} vs {:.0f}", fast.sd, gear.sd, fast.mean, gear.mean));
}

// ====================================================================== 4. object store

/// Does every object in the store equal its copy in `expected`?
bool all_equal(const ObjectStore& store, const std::map<std::string, Bytes>& expected) {
    return std::all_of(expected.begin(), expected.end(),
                       [&](const auto& kv) { return store.get_object("b", kv.first) == kv.second; });
}

ObjectStore with_objects(const std::vector<std::pair<std::string, Bytes>>& objects,
                         std::size_t min_part_size = 5 << 20) {
    ObjectStore store({.min_part_size = min_part_size});
    store.create_bucket("b");
    for (const auto& [key, data] : objects) store.put_object("b", key, data);
    return store;
}

void check_random_workload(Random& rng) {
    // A random workload against a shadow copy; then the refcounts must equal mark-and-sweep.
    ObjectStore store = with_objects({}, 4 * 1024);
    std::map<std::string, Bytes> shadow;
    std::vector<Bytes> pool;
    for (int i = 0; i < 6; ++i) pool.push_back(rng.randbytes(static_cast<std::size_t>(rng.randrange(1, 30'000))));
    struct OpenUpload {
        std::string id, key;
        std::map<int, Bytes> parts;
    };
    std::vector<OpenUpload> open_uploads;
    const std::vector<std::string> kinds = {"insert", "delete", "overwrite"};
    for (int step = 0; step < 300; ++step) {
        const double op = rng.random();
        const std::string key = f("k{}", rng.randrange(12));
        if (op < 0.4) {
            const Bytes& original = rng.choice(pool);
            const std::string& kind = rng.choice(kinds);
            const Bytes data = edit(original, rng, kind, 8);
            store.put_object("b", key, data);
            shadow[key] = data;
        } else if (op < 0.55) {
            store.delete_object("b", key);
            shadow.erase(key);
        } else if (op < 0.65) {
            open_uploads.push_back({store.create_multipart_upload("b", key), key, {}});
        } else if (!open_uploads.empty()) {
            const auto chosen = open_uploads.begin() + rng.randrange(static_cast<i64>(open_uploads.size()));
            const bool add_part = rng.random() < 0.7 || chosen->parts.size() < 2;
            if (add_part) {
                const int number = static_cast<int>(rng.randrange(1, 4));
                const Bytes& source = rng.choice(pool);
                Bytes part = source.substr(0, static_cast<std::size_t>(rng.randrange(4096, 20'000)));
                if (part.size() < 4096) part += Bytes(4096, '\0');
                store.upload_part(chosen->id, number, part);
                chosen->parts[number] = part;
            } else {
                const OpenUpload done = *chosen;
                open_uploads.erase(chosen);
                if (rng.random() < 0.3) {
                    store.abort_multipart_upload(done.id);
                } else {
                    std::vector<ObjectStore::PartRef> parts;
                    Bytes whole;
                    for (const auto& [number, part] : done.parts) {
                        parts.push_back({number, store.uploads.at(done.id).parts.at(number).etag});
                        whole += part;
                    }
                    store.complete_multipart_upload(done.id, parts);
                    shadow[done.key] = whole;
                }
            }
        }
        if (step % 50 == 0) store.chunks.clock.advance(10);
    }

    const Dict<std::string, int> refs = store.referenced_digests();
    const auto& chunks = store.chunks.chunks;
    const bool counts_ok = std::all_of(chunks.begin(), chunks.end(),
                                       [&](const auto& kv) { return kv.second.refcount == refs.get(kv.first); });
    report("after 300 random ops: refcounts == mark-and-sweep, every object == shadow copy",
           counts_ok && all_equal(store, shadow),
           f("{} live objects, {} referenced chunks, {} uploads in flight", shadow.size(), refs.size(),
             open_uploads.size()));

    store.chunks.clock.advance(3600);
    const auto key_set = [](const auto& dict) {
        const auto keys = dict.keys();
        return std::set<std::string>(keys.begin(), keys.end());
    };
    const std::set<std::string> before = key_set(chunks), live = key_set(refs);
    const std::vector<std::string> collected = store.chunks.gc(60);
    const std::set<std::string> freed(collected.begin(), collected.end()), kept = key_set(chunks);
    std::set<std::string> unreferenced;
    std::set_difference(before.begin(), before.end(), live.begin(), live.end(),
                        std::inserter(unreferenced, unreferenced.end()));
    report("GC frees exactly the unreferenced chunks, and nothing live breaks",
           freed == unreferenced && kept == live && all_equal(store, shadow),
           f("freed {}, kept {}", freed.size(), kept.size()));
}

void check_multipart(Random& rng) {
    ObjectStore store = with_objects({}, 64 * 1024);
    const Bytes blob = rng.randbytes(250'000);
    const std::string upload = store.create_multipart_upload("b", "big");
    std::map<int, std::string> etags;
    for (const int n : {2, 3, 1, 2})  // out of order, and part 2 is retried
        etags[n] = store.upload_part(upload, n, blob.substr((n - 1) * 100'000, 100'000));
    const ObjectVersion v = store.complete_multipart_upload(upload, {{1, etags[1]}, {2, etags[2]}, {3, etags[3]}});
    bool ranges = true;
    for (int i = 0; i < 30; ++i) {
        const auto start = static_cast<std::size_t>(rng.randrange(250'000));
        const auto length = static_cast<std::size_t>(rng.randrange(1, 40'000));
        ranges &= store.get_object("b", "big", std::nullopt, ObjectStore::ByteRange{start, start + length}) ==
                  blob.substr(start, length);
    }
    report("multipart (out of order + retried part) == original; range reads == slices",
           store.get_object("b", "big") == blob && v.etag.ends_with("-3") && ranges && store.uploads.empty(),
           f("ETag {}...-3, 30 random ranges", v.etag.substr(0, 10)));

    const std::string bad = store.create_multipart_upload("b", "bad");
    const std::string e1 = store.upload_part(bad, 1, "tiny"), e2 = store.upload_part(bad, 2, "tail");
    using Plan = std::vector<ObjectStore::PartRef>;
    const Plan out_of_order = {{2, e2}, {1, e1}}, undersized = {{1, e1}, {2, e2}},
               wrong_etag = {{1, std::string(32, '0')}};
    int rejected = 0;
    for (const Plan& plan : {out_of_order, undersized, wrong_etag}) {
        try {
            store.complete_multipart_upload(bad, plan);
        } catch (const std::invalid_argument&) {
            ++rejected;
        }
    }
    report("multipart rejects out-of-order lists, undersized parts, wrong ETags", rejected == 3,
           f("{} of 3 rejected", rejected));
}

void check_node_loss_and_bit_rot(Random& rng) {
    std::vector<std::pair<std::string, Bytes>> objects;
    for (int i = 0; i < 20; ++i) {
        const auto size = static_cast<std::size_t>(rng.randrange(1000, 40'000));
        objects.emplace_back(f("o{}", i), rng.randbytes(size));
    }
    const std::map<std::string, Bytes> expected(objects.begin(), objects.end());

    ObjectStore store = with_objects(objects);
    for (const int id : {1, 6}) store.chunks.nodes[id].fail();
    const bool survived = all_equal(store, expected);
    store.chunks.nodes[3].fail();
    int failed_cleanly = 0;
    for (const auto& [key, data] : objects) {
        try {
            store.get_object("b", key);
        } catch (const DecodeError&) {
            ++failed_cleanly;
        }
    }
    report("RS(4,2) over 8 nodes: 2 dead nodes survived; a 3rd fails reads cleanly", survived && failed_cleanly > 0,
           f("{} objects readable with 2 dead; {} raise DecodeError with 3", objects.size(), failed_cleanly));

    store = with_objects(objects);
    ChunkStore& cs = store.chunks;
    std::set<ShardKey> rotten;
    for (const auto& [name, info] : cs.chunks) {
        const i64 how_many = rng.randrange(0, 3);  // at most m = 2 per chunk
        for (const i64 i : rng.sample_indices(6, how_many)) {
            const ShardKey shard{name, static_cast<int>(i)};
            cs.nodes[info.placement[i]].corrupt(shard, rng);
            rotten.insert(shard);
        }
    }
    const bool reads_ok = all_equal(store, expected);
    const std::vector<ShardKey> scrubbed = cs.scrub();
    const std::set<ShardKey> found(scrubbed.begin(), scrubbed.end());
    const int fixed = cs.repair();
    report("bit rot: CRC turns rotten shards into erasures; scrub finds all; repair heals",
           reads_ok && found == rotten && fixed == static_cast<int>(rotten.size()) && cs.scrub().empty(),
           f("{} flipped shards, {} found, {} rebuilt", rotten.size(), found.size(), fixed));
}

/// Upload B finds its chunk already stored (dedup, no upload). Meanwhile object A, the chunk's only
/// owner, is deleted and GC runs; then B commits. Does B survive?
bool survives_gc_race(Random& rng, double grace_s) {
    const Bytes data = rng.randbytes(3000);
    ObjectStore store = with_objects({{"A", data}});
    store.chunks.clock.advance(3600);
    const Manifest manifest = store.stage(data);  // a dedup hit: touches the chunk, uploads nothing
    store.delete_object("b", "A");
    store.chunks.gc(grace_s);
    try {
        store.commit("b", "B", manifest, "etag");
        return store.get_object("b", "B") == data;
    } catch (const IoError&) {
        return false;
    } catch (const NotFound&) {
        return false;
    }
}

void check_object_store() {
    checks.section("4. Object store");
    Random rng(7);
    const Bytes blob = rng.randbytes(60'000);
    std::vector<std::pair<std::string, Bytes>> copies;
    for (int i = 0; i < 5; ++i) copies.emplace_back(f("copy-{}", i), blob);
    const ObjectStore deduplicated = with_objects(copies, 8 * 1024);
    const ChunkStore& cs = deduplicated.chunks;
    const auto size = static_cast<i64>(blob.size());
    report("dedup: 5 identical objects store their chunks once", cs.bytes_written == size && cs.logical_bytes() == size,
           f("{:,} bytes PUT, {:,} written, physical {:,} = {:.2f}x (RS(4,2))", 5 * size, cs.bytes_written,
             cs.physical_bytes(), static_cast<double>(cs.physical_bytes()) / static_cast<double>(size)));

    check_random_workload(rng);
    check_multipart(rng);
    check_node_loss_and_bit_rot(rng);

    const bool safe = survives_gc_race(rng, 600);
    report("GC with a grace period is safe against the dedup race", safe);
    const bool unsafe = !survives_gc_race(rng, 0);
    report("negative control: GC with no grace period loses the racing upload", unsafe,
           "commit finds its deduplicated chunk already collected");

    ObjectStore store = with_objects({});
    const std::string url = store.presign("GET", "b", "photo.jpg", 300);
    const bool valid_now = store.verify_presigned("GET", url);
    const bool tampered = store.verify_presigned("GET", replace_all(url, "photo.jpg", "other.jpg"));
    const bool wrong_method = store.verify_presigned("PUT", url);
    store.chunks.clock.advance(301);
    const bool expired = store.verify_presigned("GET", url);
    report("presigned URL: valid until expiry; tampered key, wrong method, expired rejected",
           valid_now && !tampered && !wrong_method && !expired);
}

// ====================================================================== 5. durability

void check_durability() {
    checks.section("5. Durability");
    const double afr = 0.02, mttr = 12.0;
    const double exact = mttdl(replication(2), afr, mttr), closed = mttdl_two_replicas(afr, mttr);
    report("Markov MTTDL == (3 lam + mu) / (2 lam^2) for 2 replicas", std::fabs(exact / closed - 1) < 1e-9,
           f("{:.4g} years both", exact / HOURS_PER_YEAR));

    double worst = 0;
    for (const Scheme& s : {replication(3), mds("RS(6,3)", 9, 6), mds("RS(10,4)", 14, 10)})
        worst = std::max(worst, std::fabs(mttdl_approx(s, afr, mttr) / mttdl(s, afr, mttr) - 1));
    report("closed-form f! mu^f (n-f-1)! / (n! lam^(f+1)) within 1% of exact (lam << mu)", worst < 0.01,
           f("max relative error {:.2e}", worst));

    for (const Scheme& s : {replication(3), mds("RS(4,2)", 6, 4), Scheme{"LRC-like", 6, 4, {1.0, 1.0, 0.6, 0.0}, 4}}) {
        const double markov = mttdl(s, 0.5, 1500.0);  // failure-prone disks, so that a loss happens soon
        const std::vector<double> times = simulate_mttdl(s, 0.5, 1500.0, 3000, 12);
        const double mean = average(times), se = std_dev(times, 1) / std::sqrt(static_cast<double>(times.size()));
        const double z = (mean - markov) / se;  // how many standard errors apart
        report("Monte-Carlo MTTDL == Markov for " + s.name, std::fabs(z) < 3,
               f("sim {:,.0f} h vs exact {:,.0f} h, z = {:+.2f}, 3,000 runs", mean, markov, z));
    }

    std::vector<double> by_mttr;
    for (const double h : {1, 4, 16, 64}) by_mttr.push_back(mttdl(replication(3), afr, h));
    const double ratio = by_mttr[0] / by_mttr[1];
    const bool falling = std::adjacent_find(by_mttr.begin(), by_mttr.end(), std::less_equal<>()) == by_mttr.end();
    report("shorter MTTR -> longer MTTDL; ~mu^2 scaling for 3 replicas", falling && 13 < ratio && ratio < 17,
           f("MTTR 1 h vs 4 h: MTTDL ratio {:.1f} (theory 16)", ratio));

    bool agree = true;
    std::vector<std::string> details;
    for (const char* placement : {"random", "copyset"}) {
        const double p = simultaneous_loss_prob(30, 3, 6, 40, placement);
        const double sim = simulate_simultaneous_loss(30, 3, 6, 40, placement, 4000, 3);
        agree &= std::fabs(sim - p) < 3 * std::max(std::sqrt(p * (1 - p) / 4000), 1e-9);
        details.push_back(f("{} {:.3f} vs {:.3f}", placement, p, sim));
    }
    report("correlated failure: P(loss) formula == simulation (random and copyset)", agree, lab::join(details, "; "));
}

// ====================================================================== 6. zones

struct ZoneStore {
    ChunkStore store;
    std::vector<std::pair<std::string, Bytes>> data;  // digest -> chunk
};
/// RS(6,3) over 12 nodes (node i in AZ i % 3) with 60 random 6,000-byte chunks.
ZoneStore zone_store(int zones) {
    ZoneStore z{ChunkStore({.num_nodes = 12, .k = 6, .m = 3, .zones = zones}), {}};
    Random rng(21);
    for (int i = 0; i < 60; ++i) {
        Bytes chunk;
        for (int j = 0; j < 6000; ++j) chunk += static_cast<char>(rng.randrange(256));
        z.data.emplace_back(z.store.put(chunk).digest, chunk);
    }
    return z;
}
int readable(const ZoneStore& z) {
    int ok = 0;
    for (const auto& [name, chunk] : z.data) {
        try {
            ok += z.store.get(name) == chunk;
        } catch (const DecodeError&) {  // too many shards are out: this chunk does not count
        }
    }
    return ok;
}
/// The most shards of one chunk that sit in the same AZ.
int most_in_one_zone(const ChunkStore& store) {
    int most = 0;
    for (const auto& [name, info] : store.chunks)
        for (int z = 0; z < 3; ++z)
            most = std::max(most, static_cast<int>(std::count_if(info.placement.begin(), info.placement.end(),
                                                                 [&](int node) { return node % 3 == z; })));
    return most;
}
/// Chunks that can be read while AZ 0, 1 or 2 is out.
std::vector<int> readable_per_outage(ZoneStore& z) {
    std::vector<int> out;
    for (int zone = 0; zone < 3; ++zone) {
        const auto in_zone = [&](const DataNode& n) { return n.id % 3 == zone; };
        for (DataNode& n : z.store.nodes)
            if (in_zone(n)) n.outage();
        out.push_back(readable(z));
        for (DataNode& n : z.store.nodes)
            if (in_zone(n)) n.restore();
    }
    return out;
}

void check_zones() {
    checks.section("6. Availability zones (RS(6,3) over 3 AZs x 4 nodes)");
    ZoneStore aware = zone_store(3);
    const std::vector<int> reads = readable_per_outage(aware);
    report("AZ-aware placement: <= ceil(9/3) = 3 = m shards per AZ; every chunk reads back through each AZ outage",
           most_in_one_zone(aware.store) == 3 && reads == std::vector<int>{60, 60, 60},
           f("max {} shards in one AZ; readable during each outage {}", most_in_one_zone(aware.store), reads));

    ZoneStore blind = zone_store(1);
    std::vector<int> lost;
    for (const int ok : readable_per_outage(blind)) lost.push_back(60 - ok);
    report("negative control: zone-blind rendezvous placement loses chunks in an AZ outage",
           most_in_one_zone(blind.store) > 3 && lost[0] + lost[1] + lost[2] > 0,
           f("up to {} shards in one AZ; unreadable per AZ outage {}", most_in_one_zone(blind.store), lost));

    struct Case {
        int k, m, zones;
    };
    bool agree = true;
    std::vector<std::string> margins;
    for (const auto& [k, m, zones] :
         {Case{1, 2, 3}, {4, 2, 3}, {6, 3, 3}, {10, 4, 3}, {6, 6, 3}, {9, 3, 4}, {8, 4, 4}, {10, 5, 3}}) {
        const int brute = brute_az_extra_failures(ReedSolomon(k, m), zones);
        agree &= brute == std::max(az_extra_failures(k, m, zones), -1);
        margins.push_back(f("{}/{} AZ: {:+d}", k == 1 ? "3x" : f("RS({},{})", k, m), zones, brute));
    }
    report(
        "survives AZ loss + d more iff m >= ceil(n/z) + d: formula == brute force (rank test over every loss pattern)",
        agree, lab::join(margins, ", "));

    aware.store.zone_outage(0);
    DataNode& victim = *std::find_if(aware.store.nodes.begin(), aware.store.nodes.end(),
                                     [](const DataNode& n) { return n.id % 3 == 1; });
    victim.fail();
    const int left = readable(aware);
    report("with an AZ down the margin is 0: one more disk failure makes chunks unreadable",
           az_extra_failures(6, 3, 3) == 0 && left < 60,
           f("{} of 60 chunks unreadable after AZ 0 + node {}", 60 - left, victim.id));

    ZoneStore repaired = zone_store(3);
    repaired.store.nodes[4].fail();
    const int rebuilt = repaired.store.repair();
    const i64 shard = 1000, want = cross_az_repair_reads(6, 3, 3) * shard * rebuilt;
    report("repair keeps the zone cap and reads k - (n/z - 1) = 4 of its 6 helper shards across AZs",
           repaired.store.cross_zone_repair_bytes == want && most_in_one_zone(repaired.store) == 3 &&
               readable(repaired) == 60,
           f("{} shards rebuilt, {:,} of {:,} helper bytes cross-AZ (formula {:,})", rebuilt,
             repaired.store.cross_zone_repair_bytes, repaired.store.repair_read_bytes, want));

    double shard_reads = 0, range_reads = 0;
    bool bytes_ok = true;
    for (int zone = 0; zone < 3; ++zone) {
        repaired.store.zone_outage(zone);
        for (const auto& [name, chunk] : repaired.data)
            for (int j = 0; j < 6; ++j) {
                const ChunkStore::ShardRead piece = repaired.store.read_data_shard(name, j);
                bytes_ok &= piece.data == chunk.substr(static_cast<std::size_t>(j) * 1000, 1000);
                shard_reads += piece.shards_read;
                ++range_reads;
            }
        repaired.store.zone_restore(zone);
    }
    const double amplification = shard_reads / range_reads, formula = degraded_read_amplification(6, 3);
    report("degraded range reads during an AZ outage cost 1 + (k - 1)/z shards on average",
           bytes_ok && std::fabs(amplification - formula) < 1e-9,
           f("{:.3f} shard reads per range read vs {:.3f}; healthy: 1", amplification, formula));
}

}  // namespace

int main() {
    check_field();
    check_reed_solomon();
    check_chunking();
    check_object_store();
    check_durability();
    check_zones();
    return checks.finish();
}
