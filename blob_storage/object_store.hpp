#pragma once
/// @file
/// A toy object store (S3-shaped) built from the other headers in this folder: a metadata service
/// plus a content-addressed, erasure-coded chunk store spread over simulated data nodes.
///
/// What it builds:
///   - DataNode: a "server" holding shards. It can die (fail()), be unreachable for a while
///     (outage() / restore(), e.g. a whole AZ losing power) or rot (corrupt()).
///   - ChunkStore: content addressing (key = SHA-256 of the chunk, so identical chunks are stored
///     once). Each chunk is Reed-Solomon coded into k + m shards, placed on distinct nodes by
///     rendezvous hashing. A CRC32 per shard turns a rotten shard into an erasure, reads are
///     verified end to end with SHA-256, and there are scrub() + repair(), refcounts and a GC with a
///     grace period. With zones > 1, nodes belong to availability zones: placement caps every zone
///     at ceil(n / zones) shards of a chunk (so with cap <= m an AZ loss is survivable), repair
///     keeps the cap and counts the bytes it reads across zones, and read_data_shard() counts the
///     shards a range read touches when it has to decode (a degraded read).
///   - ObjectStore: buckets with a flat key namespace (prefix listing, no directories), PUT/GET (incl.
///     byte ranges)/DELETE, conditional create (If-None-Match), versioning, multipart upload (parts
///     uploaded independently and in any order, retried idempotently, completed by concatenating
///     part manifests: no data copy), presigned URLs (HMAC-SHA256 with an expiry), lifecycle tiers
///     with a cost model, and mark-and-sweep as the reference for refcounting.
///
/// Key idea: metadata and data scale differently. Metadata (bucket, key, version -> manifest of
/// chunk digests) is small, hot and needs strong consistency; data (chunks) is huge, immutable and
/// content-addressed, so it can be deduplicated, erasure-coded, cached and garbage-collected
/// independently. Every real object store (S3, Azure Blob, GCS, Colossus, Magic Pocket, Ceph RGW)
/// is some version of this split.
///
///     ./run blob_storage/object_store

#include <algorithm>
#include <charconv>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "blob_storage/chunking.hpp"
#include "blob_storage/reed_solomon.hpp"
#include "common/dict.hpp"

namespace blob_storage {

struct NotFound : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct PreconditionFailed : std::runtime_error {
    using std::runtime_error::runtime_error;
};
/// The store cannot give the right bytes: a chunk is missing or fails its final verification.
struct IoError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Simulated time in seconds (deterministic; tests advance it explicitly).
struct Clock {
    double now = 0;
    void advance(double seconds) { now += seconds; }
};

// ====================================================================== data plane

using ShardKey = std::pair<std::string, int>;  ///< (chunk digest, shard number)

struct DataNode {
    int id = 0;
    bool alive = true;
    std::map<ShardKey, Bytes> shards;

    /// A dead disk: its contents are gone.
    void fail() {
        alive = false;
        shards.clear();
    }
    /// Unreachable, but the contents are intact (power, network).
    void outage() { alive = false; }
    void restore() { alive = true; }
    /// Flip one random bit of a stored shard (bit rot, a bad DMA, a firmware bug).
    void corrupt(const ShardKey& key, Random& rng) {
        Bytes& data = shards.at(key);
        const auto pos = static_cast<std::size_t>(rng.randrange(static_cast<i64>(data.size())));
        data[pos] = static_cast<char>(data[pos] ^ (1 << rng.randrange(8)));
    }
};

struct ChunkInfo {
    std::size_t size = 0;
    std::vector<int> placement;  ///< placement[i] = node holding shard i
    std::vector<u32> crcs;       ///< CRC32 per shard, kept in the metadata
    double last_touch = 0;       ///< protects freshly staged chunks from GC
    int refcount = 0;
};

struct ChunkStoreOptions {
    int num_nodes = 8, k = 4, m = 2;
    int zones = 1;  ///< node i is in availability zone i % zones
};

class ChunkStore {
  public:
    explicit ChunkStore(const ChunkStoreOptions& o = {})
        : code(o.k, o.m), zones(o.zones), zone_cap((code.n + zones - 1) / zones) {
        if (code.n > o.num_nodes) throw std::invalid_argument("each shard needs its own node");
        for (int i = 0; i < o.num_nodes; ++i) nodes.push_back({i, true, {}});
    }

    int zone_of(int node) const { return node % zones; }
    void zone_outage(int zone) {
        for (DataNode& n : nodes)
            if (zone_of(n.id) == zone) n.outage();
    }
    void zone_restore(int zone) {
        for (DataNode& n : nodes)
            if (zone_of(n.id) == zone) n.restore();
    }

    // -------------------------------------------------------------- placement
    /// Rendezvous (highest-random-weight) hashing: rank the alive nodes by hash(digest, node), best
    /// first. Deterministic, no central table, and losing a node only moves the shards that were on it.
    std::vector<int> ranked_nodes(const std::string& digest) const {
        std::vector<std::pair<std::string, int>> scored;
        for (const DataNode& n : nodes)
            if (n.alive) scored.emplace_back(sha256(f("{}:{}", digest, n.id)), n.id);
        std::sort(scored.begin(), scored.end(), std::greater<>());
        std::vector<int> ids;
        for (const auto& [score, id] : scored) ids.push_back(id);
        return ids;
    }

    /// The top `count` nodes of the ranking, skipping zones that already hold zone_cap shards.
    std::vector<int> place(const std::string& digest, int count) const {
        const std::vector<int> ranked = ranked_nodes(digest);
        if (static_cast<int>(ranked.size()) < count)
            throw std::runtime_error("not enough alive nodes to place every shard on its own node");
        std::vector<int> chosen, per_zone(zones, 0);
        for (const int id : ranked) {
            if (per_zone[zone_of(id)] == zone_cap) continue;
            ++per_zone[zone_of(id)];
            chosen.push_back(id);
            if (static_cast<int>(chosen.size()) == count) return chosen;
        }
        throw std::runtime_error("not enough alive nodes to respect the per-zone cap");
    }

    // -------------------------------------------------------------- write / read
    struct PutResult {
        std::string digest;
        bool newly_written = false;
    };
    /// Store a chunk once; a chunk that exists already is only touched.
    PutResult put(const Bytes& chunk) {
        const std::string name = digest(chunk);
        if (chunks.contains(name)) {
            chunks.at(name).last_touch = clock.now;
            return {name, false};
        }
        const std::vector<Bytes> shards = code.encode(split(chunk, code.k));
        ChunkInfo info{chunk.size(), place(name, code.n), {}, clock.now};
        for (int i = 0; i < code.n; ++i) {
            nodes[info.placement[i]].shards[{name, i}] = shards[i];
            info.crcs.push_back(crc32(shards[i]));
        }
        chunks[name] = info;
        bytes_written += static_cast<i64>(chunk.size());
        return {name, true};
    }

    Bytes get(const std::string& name) const {
        if (!chunks.contains(name)) throw NotFound("chunk " + name.substr(0, 12) + " does not exist");
        const Bytes data = join(code.decode(healthy_shards(name)), chunks.at(name).size);
        if (digest(data) != name)  // end-to-end check, belt and braces
            throw IoError("chunk " + name.substr(0, 12) + " failed end-to-end verification");
        return data;
    }

    struct ShardRead {
        Bytes data;
        int shards_read = 0;
    };
    /// A range read that falls inside data shard j. Healthy: 1 shard read. Unavailable or rotten:
    /// decode from k survivors (a degraded read), k shards read.
    ShardRead read_data_shard(const std::string& name, int j) const {
        const Shards healthy = healthy_shards(name);
        if (healthy.count(j)) return {healthy.at(j), 1};
        return {code.decode(healthy).at(j), code.k};
    }

    // -------------------------------------------------------------- integrity
    /// Read every shard and compare it with its CRC: returns the (digest, shard) pairs that are
    /// missing or rotten. Real systems scrub all the time, so that latent errors are found before a
    /// second failure turns them into data loss.
    std::vector<ShardKey> scrub() const {
        std::vector<ShardKey> bad;
        for (const auto& [name, info] : chunks) {
            const Shards healthy = healthy_shards(name);
            for (int i = 0; i < code.n; ++i)
                if (!healthy.count(i)) bad.emplace_back(name, i);
        }
        return bad;
    }

    /// Rebuild every missing or rotten shard onto an alive node. Returns the number of shards
    /// rebuilt; throws DecodeError if a chunk lost more than m shards.
    int repair() {
        int rebuilt = 0;
        for (auto& [name, info] : chunks) {
            const Shards healthy = healthy_shards(name);
            if (static_cast<int>(healthy.size()) == code.n) continue;
            const std::vector<Bytes> full = code.reconstruct(healthy);
            const std::vector<int> spares = ranked_nodes(name);
            std::set<int> used;
            std::vector<int> per_zone(zones, 0);
            for (const int id : info.placement)
                if (nodes[id].alive) used.insert(id);
            for (const auto& [i, shard] : healthy) ++per_zone[zone_of(info.placement[i])];

            for (int i = 0; i < code.n; ++i) {
                if (healthy.count(i)) continue;
                int id = info.placement[i];  // a rotten shard is rewritten in place
                if (!nodes[id].alive) {      // the shard of a dead node moves to a spare node
                    const auto spare = std::find_if(spares.begin(), spares.end(), [&](int s) {
                        return !used.count(s) && per_zone[zone_of(s)] < zone_cap;
                    });
                    if (spare == spares.end())
                        throw std::runtime_error("no alive node in a zone under its cap (zone down?)");
                    id = *spare;
                }
                used.insert(id);
                const int zone = zone_of(id);
                ++per_zone[zone];
                // The rebuilder reads k helper shards, those in its own zone first; the rest cross zones.
                int local = 0;
                for (const auto& [j, shard] : healthy) local += zone_of(info.placement[j]) == zone;
                const auto shard_bytes = static_cast<i64>(full[i].size());
                repair_read_bytes += code.k * shard_bytes;
                cross_zone_repair_bytes += (code.k - std::min(code.k, local)) * shard_bytes;

                info.placement[i] = id;
                info.crcs[i] = crc32(full[i]);
                nodes[id].shards[{name, i}] = full[i];
                ++rebuilt;
            }
        }
        return rebuilt;
    }

    // -------------------------------------------------------------- refcounts and GC
    void incref(const std::string& name) { ++chunks.at(name).refcount; }
    void decref(const std::string& name) {
        ChunkInfo& info = chunks.at(name);
        if (--info.refcount < 0) throw std::logic_error("refcount went negative: a double free");
        info.last_touch = clock.now;
    }

    /// Garbage collection: delete every chunk with refcount 0 that nobody touched for `grace_s`
    /// seconds (last_touch <= now - grace_s), from the chunk table and from its nodes; returns the
    /// digests of the deleted chunks. Chunks that are referenced or touched recently must stay: the
    /// grace period is what makes dedup safe against a concurrent upload that found the chunk already
    /// present and has not committed yet (the race in README section 9). Graded by blob_check
    /// section 4 ("GC frees exactly the unreferenced chunks", "GC with a grace period is safe").
    std::vector<std::string> gc(double grace_s) {
        const double cutoff = clock.now - grace_s;
        std::vector<std::string> dead;
        for (const auto& [name, info] : chunks)
            if (info.refcount == 0 && info.last_touch <= cutoff) dead.push_back(name);
        for (const std::string& name : dead) {
            const ChunkInfo info = chunks.pop(name);
            for (int i = 0; i < code.n; ++i) nodes[info.placement[i]].shards.erase({name, i});
        }
        return dead;
    }

    i64 physical_bytes() const {
        i64 total = 0;
        for (const DataNode& n : nodes)
            for (const auto& [key, shard] : n.shards) total += static_cast<i64>(shard.size());
        return total;
    }
    i64 logical_bytes() const {
        i64 total = 0;
        for (const auto& [name, info] : chunks) total += static_cast<i64>(info.size);
        return total;
    }

    ReedSolomon code;
    std::vector<DataNode> nodes;
    int zones;
    int zone_cap;                         ///< at most this many shards of a chunk per zone
    Dict<std::string, ChunkInfo> chunks;  ///< the chunk table: digest -> where its shards are
    Clock clock;
    i64 bytes_written = 0;            ///< logical bytes actually uploaded (after dedup)
    i64 repair_read_bytes = 0;        ///< all helper bytes read by repair()
    i64 cross_zone_repair_bytes = 0;  ///< helper bytes that repair() read from another zone

  private:
    /// The shards that can be read and match their CRC: a rotten shard counts as lost.
    Shards healthy_shards(const std::string& name) const {
        const ChunkInfo& info = chunks.at(name);
        Shards healthy;
        for (int i = 0; i < code.n; ++i) {
            const DataNode& node = nodes[info.placement[i]];
            if (!node.alive) continue;
            const auto it = node.shards.find({name, i});
            if (it != node.shards.end() && crc32(it->second) == info.crcs[i]) healthy[i] = it->second;
        }
        return healthy;
    }
};

// ====================================================================== metadata plane

struct ChunkRef {
    std::string digest;
    std::size_t size = 0;
};
using Manifest = std::vector<ChunkRef>;  ///< the chunks of an object (or of a part), in order
inline std::size_t total_size(const Manifest& manifest) {
    std::size_t size = 0;
    for (const ChunkRef& c : manifest) size += c.size;
    return size;
}

struct ObjectVersion {
    std::string version_id;
    Manifest manifest;
    std::string etag;
    double created = 0;
    bool delete_marker = false;
    std::string tier = "STANDARD";

    std::size_t size() const { return total_size(manifest); }
};

struct Part {
    Manifest manifest;
    std::string etag;
};
struct Upload {
    std::string bucket, key;
    std::map<int, Part> parts;  ///< by part number
};

struct ObjectStoreOptions {
    std::size_t min_part_size = 5 << 20;  ///< of every part but the last: 5 MiB, as in S3
    ChunkStoreOptions chunk_store{};
    Chunker chunker = [](const Bytes& d) { return fastcdc_chunks(d, 4096, 1024, 16384); };
    std::string secret = "server-side-signing-key";
};

class ObjectStore {
  public:
    explicit ObjectStore(const ObjectStoreOptions& o = {}) : chunks(o.chunk_store), options(o) {}

    void create_bucket(const std::string& bucket, bool versioned = false) {
        buckets[bucket];
        versioning[bucket] = versioned;
    }

    // -------------------------------------------------------------- PUT = stage + commit
    /// Data path: chunk, hash, upload only the chunks the store does not have yet.
    Manifest stage(const Bytes& data) {
        Manifest manifest;
        for (const Bytes& chunk : options.chunker(data)) manifest.push_back({chunks.put(chunk).digest, chunk.size()});
        return manifest;
    }

    /// Metadata path: one atomic step that makes the new version visible, or changes nothing and
    /// throws. A real system does this as a single conditional write in a strongly consistent
    /// metadata store.
    ObjectVersion commit(const std::string& bucket, const std::string& key, const Manifest& manifest,
                         const std::string& etag, bool if_none_match = false) {
        auto& keys = buckets.at(bucket);
        if (if_none_match && keys.contains(key) && !keys.at(key).back().delete_marker)
            throw PreconditionFailed(bucket + "/" + key + " already exists");
        for (const ChunkRef& c : manifest)
            if (!chunks.chunks.contains(c.digest))
                throw IoError("commit references missing chunk " + c.digest.substr(0, 12));
        for (const ChunkRef& c : manifest) chunks.incref(c.digest);
        std::vector<ObjectVersion>& versions = keys[key];
        if (!versioning.at(bucket)) {
            for (const ObjectVersion& old : versions) release(old.manifest);
            versions.clear();
        }
        versions.push_back({next_id("v"), manifest, etag, now()});
        return versions.back();
    }

    ObjectVersion put_object(const std::string& bucket, const std::string& key, const Bytes& data,
                             bool if_none_match = false) {
        return commit(bucket, key, stage(data), hex(md5(data)), if_none_match);
    }

    // -------------------------------------------------------------- GET / HEAD / LIST
    struct ByteRange {
        std::size_t start, end;  ///< bytes [start, end)
    };
    /// The whole object, or a byte range, fetching only the chunks that overlap it.
    Bytes get_object(const std::string& bucket, const std::string& key,
                     const std::optional<std::string>& version_id = std::nullopt,
                     const std::optional<ByteRange>& range = std::nullopt) const {
        const ObjectVersion& v = version(bucket, key, version_id);
        const auto [start, end] = range.value_or(ByteRange{0, v.size()});
        Bytes out;
        std::size_t lo = 0;  // where the current chunk starts in the object
        for (const ChunkRef& c : v.manifest) {
            const std::size_t hi = lo + c.size;
            if (hi > start && lo < end) {
                const std::size_t from = std::max(start, lo) - lo, to = std::min(end, hi) - lo;
                out += chunks.get(c.digest).substr(from, to - from);
            }
            lo = hi;
            if (lo >= end) break;
        }
        return out;
    }

    const ObjectVersion& head_object(const std::string& bucket, const std::string& key) const {
        return version(bucket, key, std::nullopt);
    }

    struct Listing {
        std::vector<std::string> keys, common_prefixes;
    };
    /// Flat namespace: keys are just sorted strings. "Folders" are an illusion made by grouping keys
    /// on a delimiter (CommonPrefixes in S3).
    Listing list_objects(const std::string& bucket, const std::string& prefix = "", const std::string& start_after = "",
                         std::size_t max_keys = 1000, const std::string& delimiter = "") const {
        const auto& keys = buckets.at(bucket);
        std::vector<std::string> sorted = keys.keys();
        std::sort(sorted.begin(), sorted.end());
        Listing out;
        for (const std::string& key : sorted) {
            if (!key.starts_with(prefix) || key <= start_after || keys.at(key).back().delete_marker) continue;
            const std::size_t cut = delimiter.empty() ? std::string::npos : key.find(delimiter, prefix.size());
            if (cut != std::string::npos) {
                const std::string folder = key.substr(0, cut) + delimiter;
                // Keys of the same folder are neighbours in sorted order.
                if (out.common_prefixes.empty() || out.common_prefixes.back() != folder)
                    out.common_prefixes.push_back(folder);
                continue;
            }
            out.keys.push_back(key);
            if (out.keys.size() + out.common_prefixes.size() >= max_keys) break;
        }
        return out;
    }

    /// DELETE is idempotent: a missing key is not an error.
    void delete_object(const std::string& bucket, const std::string& key) {
        auto& keys = buckets.at(bucket);
        if (!keys.contains(key)) return;
        if (versioning.at(bucket)) {
            ObjectVersion marker{next_id("d"), {}, "", now()};
            marker.delete_marker = true;
            keys.at(key).push_back(marker);
            return;
        }
        for (const ObjectVersion& v : keys.at(key)) release(v.manifest);
        keys.erase(key);
    }

    // -------------------------------------------------------------- multipart upload
    std::string create_multipart_upload(const std::string& bucket, const std::string& key) {
        const std::string id = next_id("u");
        uploads[id] = {bucket, key, {}};
        return id;
    }

    /// Parts can arrive in any order, in parallel, and be retried: uploading a part number again
    /// replaces the previous attempt (idempotent). Returns the part's ETag (MD5).
    std::string upload_part(const std::string& upload_id, int part_number, const Bytes& data) {
        Upload& upload = uploads.at(upload_id);
        if (part_number < 1 || part_number > 10'000) throw std::invalid_argument("part numbers are 1..10,000");
        const Part part{stage(data), hex(md5(data))};
        for (const ChunkRef& c : part.manifest) chunks.incref(c.digest);  // an unfinished part holds references
        if (upload.parts.count(part_number)) release(upload.parts.at(part_number).manifest);
        upload.parts[part_number] = part;
        return part.etag;
    }

    struct PartRef {
        int number;
        std::string etag;
    };
    /// Stitch the parts (ascending part numbers, matching ETags) into one object by concatenating
    /// their manifests. ETag = MD5 of the concatenated part MD5s + "-N".
    ObjectVersion complete_multipart_upload(const std::string& upload_id, const std::vector<PartRef>& parts) {
        const Upload upload = uploads.at(upload_id);
        for (std::size_t i = 1; i < parts.size(); ++i)
            if (parts[i].number <= parts[i - 1].number)
                throw std::invalid_argument("parts must be listed in strictly ascending order");
        Manifest manifest;
        Bytes md5s;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const auto it = upload.parts.find(parts[i].number);
            if (it == upload.parts.end() || it->second.etag != parts[i].etag)
                throw std::invalid_argument(f("part {}: unknown part or ETag mismatch", parts[i].number));
            const Manifest& part = it->second.manifest;
            const std::size_t size = total_size(part);
            if (i + 1 < parts.size() && size < options.min_part_size)
                throw std::invalid_argument(
                    f("part {} is {} bytes, below the minimum part size", parts[i].number, size));
            manifest.insert(manifest.end(), part.begin(), part.end());
            md5s += unhex(parts[i].etag);
        }
        const ObjectVersion v = commit(upload.bucket, upload.key, manifest, f("{}-{}", hex(md5(md5s)), parts.size()));
        drop_upload(upload_id);  // the object holds its own references now
        return v;
    }

    void abort_multipart_upload(const std::string& upload_id) { drop_upload(upload_id); }

    // -------------------------------------------------------------- presigned URLs
    /// A URL anyone can use until it expires, without credentials: the server signs (method, bucket,
    /// key, expiry) with its secret. Clients upload and download straight to the storage tier, so
    /// your API servers never proxy the bytes.
    std::string presign(const std::string& method, const std::string& bucket, const std::string& key,
                        double expires_in) const {
        const auto expires = static_cast<i64>(now() + expires_in);
        return f("/{}/{}?X-Expires={}&X-Signature={}", bucket, key, expires, sign(method, bucket, key, expires));
    }

    bool verify_presigned(const std::string& method, const std::string& url) const {
        const std::size_t question = url.find('?');
        if (question == std::string::npos) return false;
        const std::string path = lstrip(url.substr(0, question), "/");
        const std::size_t slash = std::min(path.find('/'), path.size());
        const std::string bucket = path.substr(0, slash), key = path.substr(std::min(slash + 1, path.size()));
        std::map<std::string, std::string> params;
        for (const std::string& p : lab::split(url.substr(question + 1), "&"))
            if (const auto eq = p.find('='); eq != std::string::npos) params[p.substr(0, eq)] = p.substr(eq + 1);

        i64 expires = 0;
        const std::string& text = params["X-Expires"];
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), expires);
        if (error != std::errc() || end != text.data() + text.size() || now() > static_cast<double>(expires))
            return false;
        return constant_time_equal(sign(method, bucket, key, expires), params["X-Signature"]);
    }

    // -------------------------------------------------------------- GC reference
    /// Mark phase of mark-and-sweep: count references by walking ALL metadata. This is the slow,
    /// obviously correct reference for the incremental refcounts.
    Dict<std::string, int> referenced_digests() const {
        Dict<std::string, int> refs;
        for (const auto& [bucket, keys] : buckets)
            for (const auto& [key, versions] : keys)
                for (const ObjectVersion& v : versions)
                    for (const ChunkRef& c : v.manifest) ++refs[c.digest];
        for (const auto& [id, upload] : uploads)
            for (const auto& [number, part] : upload.parts)
                for (const ChunkRef& c : part.manifest) ++refs[c.digest];
        return refs;
    }

    // -------------------------------------------------------------- lifecycle
    struct LifecycleRule {
        double age_days;
        std::string tier;
    };
    /// Rules sorted by age: move each version to the coldest tier whose age it has reached. Returns
    /// the number of versions moved.
    int apply_lifecycle(const std::string& bucket, const std::vector<LifecycleRule>& rules) {
        int moved = 0;
        for (auto& [key, versions] : buckets.at(bucket))
            for (ObjectVersion& v : versions) {
                std::string target = v.tier;
                for (const LifecycleRule& rule : rules)
                    if ((now() - v.created) / 86400 >= rule.age_days) target = rule.tier;
                if (target != v.tier) v.tier = target, ++moved;
            }
        return moved;
    }

    double now() const { return chunks.clock.now; }

    ChunkStore chunks;
    ObjectStoreOptions options;
    /// The metadata: bucket -> key -> versions, oldest first.
    Dict<std::string, Dict<std::string, std::vector<ObjectVersion>>> buckets;
    Dict<std::string, bool> versioning;  ///< per bucket
    Dict<std::string, Upload> uploads;   ///< multipart uploads in progress, by upload id

  private:
    std::string next_id(const std::string& prefix) { return f("{}{:08d}", prefix, ++seq_); }

    void release(const Manifest& manifest) {
        for (const ChunkRef& c : manifest) chunks.decref(c.digest);
    }
    /// Forget an upload and release the references of its parts.
    void drop_upload(const std::string& upload_id) {
        const Upload upload = uploads.pop(upload_id);
        for (const auto& [number, part] : upload.parts) release(part.manifest);
    }

    /// The version a reader sees: the newest one, or a given one. Throws NotFound.
    const ObjectVersion& version(const std::string& bucket, const std::string& key,
                                 const std::optional<std::string>& version_id) const {
        const auto b = buckets.find(bucket);
        if (b == buckets.end() || !b->second.contains(key)) throw NotFound(bucket + "/" + key);
        const std::vector<ObjectVersion>& versions = b->second.at(key);
        if (!version_id) {
            if (versions.back().delete_marker) throw NotFound(bucket + "/" + key + " (deleted)");
            return versions.back();
        }
        for (const ObjectVersion& v : versions)
            if (v.version_id == *version_id && !v.delete_marker) return v;
        throw NotFound(bucket + "/" + key + "?versionId=" + *version_id);
    }

    std::string sign(const std::string& method, const std::string& bucket, const std::string& key, i64 expires) const {
        return hex(hmac(sha256, options.secret, f("{}\n{}\n{}\n{}", method, bucket, key, expires)));
    }

    int seq_ = 0;
};

// ====================================================================== storage tiers

struct Tier {
    std::string name;
    double storage;          ///< $ per GB-month
    double retrieval;        ///< $ per GB read
    int min_days;            ///< minimum billed duration
    std::string first_byte;  ///< typical time to the first byte
};
/// Amazon S3 list prices, us-east-1, first pricing band (public pricing page; they change, so treat
/// them as orders of magnitude).
inline const std::vector<Tier> TIERS = {{"S3 Standard", 0.023, 0.0, 0, "milliseconds"},
                                        {"S3 Standard-IA", 0.0125, 0.01, 30, "milliseconds"},
                                        {"Glacier Instant Retrieval", 0.004, 0.03, 90, "milliseconds"},
                                        {"Glacier Flexible Retrieval", 0.0036, 0.01, 90, "minutes to hours"},
                                        {"Glacier Deep Archive", 0.00099, 0.02, 180, "within 12 hours"}};

/// $ per TB-month = storage + retrieval of the fraction of the data read each month (request
/// charges and minimum-duration penalties ignored).
inline double monthly_cost_per_tb(const Tier& t, double read_fraction_per_month) {
    return 1000 * t.storage + 1000 * t.retrieval * read_fraction_per_month;
}

inline std::string cheapest_tier(double read_fraction_per_month) {
    const auto cost = [&](const Tier& t) { return monthly_cost_per_tb(t, read_fraction_per_month); };
    const auto cheaper = [&](const Tier& a, const Tier& b) { return cost(a) < cost(b); };
    return std::min_element(TIERS.begin(), TIERS.end(), cheaper)->name;
}

}  // namespace blob_storage
