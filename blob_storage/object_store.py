"""
A toy object store (S3-shaped) built from the other files in this folder: a metadata service
plus a content-addressed, erasure-coded chunk store spread over simulated data nodes.

What it builds:
  - DataNode: a "server" holding shards; it can die (fail()), be unreachable for a while
    (outage() / restore(), e.g. a whole AZ losing power) or rot (corrupt()).
  - ChunkStore: content addressing (key = SHA-256 of the chunk, so identical chunks are stored
    once), each chunk Reed-Solomon coded into k + m shards placed on distinct nodes by
    rendezvous hashing, per-shard CRC32 so a rotten shard is treated as an erasure, end-to-end
    SHA-256 verification on read, scrub() + repair(), refcounts and a grace-period GC.
    With zones > 1, nodes belong to availability zones, placement caps every zone at
    ceil(n / zones) shards of a chunk (so with cap <= m an AZ loss is survivable), repair keeps
    the cap and counts the bytes it reads across zones, and read_data_shard() counts the shards a
    range read touches when it has to decode (a degraded read).
  - ObjectStore: buckets with a flat key namespace (prefix listing, no directories), PUT/GET
    (incl. byte ranges)/DELETE, conditional create (If-None-Match), versioning, multipart upload
    (parts uploaded independently and in any order, retried idempotently, completed by
    concatenating part manifests: no data copy), presigned URLs (HMAC-SHA256 with an expiry),
    lifecycle tiers with a cost model, and mark-and-sweep as the reference for refcounting.

Key idea: metadata and data scale differently. Metadata (bucket, key, version -> manifest of
chunk digests) is small, hot and needs strong consistency; data (chunks) is huge, immutable
and content-addressed, so it can be deduplicated, erasure-coded, cached and garbage-collected
independently. Every real object store (S3, Azure Blob, GCS, Colossus, Magic Pocket, Ceph RGW)
is some version of this split.

Run:
    python blob_storage/object_store.py
"""
from __future__ import annotations

import hashlib
import hmac
import random
import zlib
from typing import Callable, Dict, List, Optional, Set, Tuple

from chunking import fastcdc_chunks
from reed_solomon import DecodeError, ReedSolomon, join, split


class NotFound(Exception):
    pass


class PreconditionFailed(Exception):
    pass


class Clock:
    """Simulated time in seconds (deterministic; tests advance it explicitly)."""

    def __init__(self) -> None:
        self.now = 0.0

    def advance(self, seconds: float) -> None:
        self.now += seconds


# ====================================================================== data plane

class DataNode:
    def __init__(self, node_id: int):
        self.id = node_id
        self.alive = True
        self.shards: Dict[Tuple[str, int], bytes] = {}

    def fail(self) -> None:
        self.alive = False
        self.shards.clear()                  # a dead disk: its contents are gone

    def outage(self) -> None:
        self.alive = False                   # unreachable, contents intact (power, network)

    def restore(self) -> None:
        self.alive = True

    def corrupt(self, key: Tuple[str, int], rng: random.Random) -> None:
        """Flip one random bit of a stored shard (bit rot / a bad DMA / a firmware bug)."""
        data = bytearray(self.shards[key])
        pos = rng.randrange(len(data))
        data[pos] ^= 1 << rng.randrange(8)
        self.shards[key] = bytes(data)


class ChunkInfo:
    def __init__(self, size: int, placement: List[int], crcs: List[int], now: float):
        self.size = size
        self.placement = placement          # placement[i] = node holding shard i
        self.crcs = crcs                    # CRC32 per shard, kept in metadata
        self.refcount = 0
        self.last_touch = now               # protects freshly staged chunks from GC


class ChunkStore:
    def __init__(self, num_nodes: int = 8, k: int = 4, m: int = 2,
                 clock: Optional[Clock] = None, zones: int = 1):
        assert k + m <= num_nodes, "each shard needs its own node"
        self.code = ReedSolomon(k, m)
        self.nodes = [DataNode(i) for i in range(num_nodes)]
        self.zones = zones                  # node i is in availability zone i % zones
        self.zone_cap = -(-(k + m) // zones)  # at most this many shards of a chunk per zone
        self.chunks: Dict[str, ChunkInfo] = {}
        self.clock = clock or Clock()
        self.bytes_written = 0              # logical bytes actually uploaded (after dedup)
        self.cross_zone_repair_bytes = 0    # helper bytes read from another zone by repair()
        self.repair_read_bytes = 0          # all helper bytes read by repair()

    def zone_of(self, nid: int) -> int:
        return nid % self.zones

    def zone_outage(self, zone: int) -> None:
        for n in self.nodes:
            if self.zone_of(n.id) == zone:
                n.outage()

    def zone_restore(self, zone: int) -> None:
        for n in self.nodes:
            if self.zone_of(n.id) == zone:
                n.restore()

    # -------------------------------------------------------------- placement
    def place(self, digest: str, count: int) -> List[int]:
        """Rendezvous (highest-random-weight) hashing: rank alive nodes by
        hash(digest, node) and take the top `count`. Deterministic, no central table, and
        losing a node only moves the shards that were on it."""
        alive = [n.id for n in self.nodes if n.alive]
        if len(alive) < count:
            raise RuntimeError("not enough alive nodes to place every shard on its own node")
        score = lambda nid: hashlib.sha256(f"{digest}:{nid}".encode()).digest()
        ranked = sorted(alive, key=score, reverse=True)
        if self.zones == 1:
            return ranked[:count]
        chosen, per_zone = [], [0] * self.zones
        for nid in ranked:                   # same ranking, skipping zones already at the cap
            z = self.zone_of(nid)
            if per_zone[z] < self.zone_cap:
                chosen.append(nid)
                per_zone[z] += 1
                if len(chosen) == count:
                    return chosen
        raise RuntimeError("not enough alive nodes to respect the per-zone cap")

    # -------------------------------------------------------------- write / read
    def put(self, chunk: bytes) -> Tuple[str, bool]:
        """Store a chunk once. Returns (digest, newly_written)."""
        digest = hashlib.sha256(chunk).hexdigest()
        info = self.chunks.get(digest)
        if info is not None:
            info.last_touch = self.clock.now
            return digest, False
        data_shards, _ = split(chunk, self.code.k)
        shards = self.code.encode(data_shards)
        placement = self.place(digest, self.code.n)
        for i, (nid, shard) in enumerate(zip(placement, shards)):
            self.nodes[nid].shards[(digest, i)] = shard
        self.chunks[digest] = ChunkInfo(len(chunk), placement,
                                        [zlib.crc32(s) for s in shards], self.clock.now)
        self.bytes_written += len(chunk)
        return digest, True

    def _healthy_shards(self, digest: str) -> Dict[int, bytes]:
        info = self.chunks[digest]
        out = {}
        for i, nid in enumerate(info.placement):
            node = self.nodes[nid]
            shard = node.shards.get((digest, i)) if node.alive else None
            if shard is not None and zlib.crc32(shard) == info.crcs[i]:
                out[i] = shard                 # a shard failing its CRC is an erasure
        return out

    def get(self, digest: str) -> bytes:
        if digest not in self.chunks:
            raise NotFound(f"chunk {digest[:12]} does not exist")
        info = self.chunks[digest]
        shards = self._healthy_shards(digest)
        data = join(self.code.decode(shards), info.size)
        if hashlib.sha256(data).hexdigest() != digest:   # end-to-end check, belt and braces
            raise IOError(f"chunk {digest[:12]} failed end-to-end verification")
        return data

    def read_data_shard(self, digest: str, j: int) -> Tuple[bytes, int]:
        """A range read that falls inside data shard j: (its bytes, shards read). Healthy: 1
        read. Unavailable or rotten: decode from k survivors (a degraded read): k reads."""
        healthy = self._healthy_shards(digest)
        if j in healthy:
            return healthy[j], 1
        return self.code.decode(healthy)[j], self.code.k

    # -------------------------------------------------------------- integrity
    def scrub(self) -> List[Tuple[str, int]]:
        """Read every shard, compare with its CRC: the (digest, shard) pairs that are missing
        or rotten. Real systems scrub continuously so latent errors are found before a second
        failure turns them into data loss."""
        bad = []
        for digest, info in self.chunks.items():
            healthy = self._healthy_shards(digest)
            bad.extend((digest, i) for i in range(len(info.placement)) if i not in healthy)
        return bad

    def repair(self) -> int:
        """Rebuild every missing/rotten shard onto an alive node. Returns shards rebuilt."""
        rebuilt = 0
        for digest, info in self.chunks.items():
            healthy = self._healthy_shards(digest)
            if len(healthy) == self.code.n:
                continue
            full = self.code.reconstruct(healthy)        # raises DecodeError if > m lost
            used = {nid for nid in info.placement if self.nodes[nid].alive}
            alive = [n.id for n in self.nodes if n.alive]
            score = lambda nid: hashlib.sha256(f"{digest}:{nid}".encode()).digest()
            spares = [nid for nid in sorted(alive, key=score, reverse=True) if nid not in used]
            per_zone = [0] * self.zones
            for j in healthy:
                per_zone[self.zone_of(info.placement[j])] += 1
            for i in range(self.code.n):
                if i in healthy:
                    continue
                nid = info.placement[i]
                if not self.nodes[nid].alive:        # dead node: move the shard elsewhere
                    nid = next((s for s in spares if s not in used
                                and per_zone[self.zone_of(s)] < self.zone_cap), None)
                    if nid is None:
                        raise RuntimeError("no alive node in a zone under its cap (zone down?)")
                used.add(nid)                        # (a rotten shard is rewritten in place)
                z = self.zone_of(nid)
                per_zone[z] += 1
                # The rebuilder reads k helpers, same-zone ones first: the rest cross zones.
                local = sum(1 for j in healthy if self.zone_of(info.placement[j]) == z)
                shard_bytes = len(full[i])
                self.repair_read_bytes += self.code.k * shard_bytes
                self.cross_zone_repair_bytes += (self.code.k - min(self.code.k, local)) * shard_bytes
                info.placement[i] = nid
                info.crcs[i] = zlib.crc32(full[i])
                self.nodes[nid].shards[(digest, i)] = full[i]
                rebuilt += 1
        return rebuilt

    # -------------------------------------------------------------- refcounts and GC
    def incref(self, digest: str) -> None:
        self.chunks[digest].refcount += 1

    def decref(self, digest: str) -> None:
        info = self.chunks[digest]
        info.refcount -= 1
        assert info.refcount >= 0, "refcount went negative: a double free"
        info.last_touch = self.clock.now

    def gc(self, grace_s: float) -> List[str]:
        """Delete chunks with no references that nobody touched for `grace_s` seconds.
        The grace period is what makes dedup safe against a concurrent upload that found the
        chunk already present (see the race in the README, section 9)."""
        cutoff = self.clock.now - grace_s
        dead = [d for d, info in self.chunks.items()
                if info.refcount == 0 and info.last_touch <= cutoff]
        for d in dead:
            info = self.chunks.pop(d)
            for i, nid in enumerate(info.placement):
                self.nodes[nid].shards.pop((d, i), None)
        return dead

    def physical_bytes(self) -> int:
        return sum(len(s) for n in self.nodes for s in n.shards.values())

    def logical_bytes(self) -> int:
        return sum(info.size for info in self.chunks.values())


# ====================================================================== metadata plane

Manifest = List[Tuple[str, int]]          # [(chunk digest, chunk size), ...]


class ObjectVersion:
    def __init__(self, version_id: str, manifest: Manifest, etag: str, created: float,
                 delete_marker: bool = False):
        self.version_id = version_id
        self.manifest = manifest
        self.etag = etag
        self.created = created
        self.delete_marker = delete_marker
        self.tier = "STANDARD"

    @property
    def size(self) -> int:
        return sum(s for _, s in self.manifest)


class Upload:
    def __init__(self, bucket: str, key: str):
        self.bucket, self.key = bucket, key
        self.parts: Dict[int, Tuple[Manifest, str]] = {}   # part number -> (manifest, md5)


class ObjectStore:
    def __init__(self, chunk_store: Optional[ChunkStore] = None,
                 chunker: Callable[[bytes], List[bytes]] = None,     # type: ignore[assignment]
                 secret: bytes = b"server-side-signing-key", min_part_size: int = 5 * 2 ** 20):
        self.chunks = chunk_store or ChunkStore()
        self.clock = self.chunks.clock
        self.chunker = chunker or (lambda d: fastcdc_chunks(d, avg=4096, min_size=1024,
                                                            max_size=16384))
        self.secret = secret
        self.min_part_size = min_part_size
        self.buckets: Dict[str, Dict[str, List[ObjectVersion]]] = {}
        self.versioning: Dict[str, bool] = {}
        self.uploads: Dict[str, Upload] = {}
        self._seq = 0

    def _next_id(self, prefix: str) -> str:
        self._seq += 1
        return f"{prefix}{self._seq:08d}"

    def create_bucket(self, bucket: str, versioning: bool = False) -> None:
        self.buckets.setdefault(bucket, {})
        self.versioning[bucket] = versioning

    # -------------------------------------------------------------- PUT = stage + commit
    def stage(self, data: bytes) -> Manifest:
        """Data path: chunk, hash, upload only chunks the store does not have yet."""
        manifest = []
        for chunk in self.chunker(data) if data else []:
            digest, _ = self.chunks.put(chunk)
            manifest.append((digest, len(chunk)))
        return manifest

    def commit(self, bucket: str, key: str, manifest: Manifest, etag: str,
               if_none_match: bool = False) -> ObjectVersion:
        """Metadata path: one atomic step that makes the new version visible. A real system
        does this as a single conditional write in a strongly consistent metadata store."""
        versions = self.buckets[bucket].setdefault(key, [])
        live = versions and not versions[-1].delete_marker
        if if_none_match and live:
            raise PreconditionFailed(f"{bucket}/{key} already exists")
        for digest, _ in manifest:
            if digest not in self.chunks.chunks:
                raise IOError(f"commit references missing chunk {digest[:12]}")
            self.chunks.incref(digest)
        version = ObjectVersion(self._next_id("v"), manifest, etag, self.clock.now)
        if not self.versioning[bucket]:
            for old in versions:
                self._release(old)
            versions.clear()
        versions.append(version)
        return version

    def put_object(self, bucket: str, key: str, data: bytes,
                   if_none_match: bool = False) -> ObjectVersion:
        manifest = self.stage(data)
        return self.commit(bucket, key, manifest, hashlib.md5(data).hexdigest(), if_none_match)

    def _release(self, version: ObjectVersion) -> None:
        for digest, _ in version.manifest:
            self.chunks.decref(digest)

    # -------------------------------------------------------------- GET / HEAD / LIST
    def _version(self, bucket: str, key: str, version_id: Optional[str]) -> ObjectVersion:
        versions = self.buckets.get(bucket, {}).get(key)
        if not versions:
            raise NotFound(f"{bucket}/{key}")
        if version_id is None:
            v = versions[-1]
            if v.delete_marker:
                raise NotFound(f"{bucket}/{key} (deleted)")
            return v
        for v in versions:
            if v.version_id == version_id and not v.delete_marker:
                return v
        raise NotFound(f"{bucket}/{key}?versionId={version_id}")

    def get_object(self, bucket: str, key: str, version_id: Optional[str] = None,
                   byte_range: Optional[Tuple[int, int]] = None) -> bytes:
        """Whole object, or bytes [start, end) fetching only the chunks that overlap."""
        v = self._version(bucket, key, version_id)
        start, end = byte_range if byte_range else (0, v.size)
        out, offset = [], 0
        for digest, size in v.manifest:
            lo, hi = offset, offset + size
            if hi > start and lo < end:
                chunk = self.chunks.get(digest)
                out.append(chunk[max(start, lo) - lo:min(end, hi) - lo])
            offset = hi
            if offset >= end:
                break
        return b"".join(out)

    def head_object(self, bucket: str, key: str) -> ObjectVersion:
        return self._version(bucket, key, None)

    def list_objects(self, bucket: str, prefix: str = "", start_after: str = "",
                     max_keys: int = 1000, delimiter: str = "") -> Tuple[List[str], List[str]]:
        """Flat namespace: keys are just sorted strings. 'Folders' are an illusion created by
        grouping keys on a delimiter (CommonPrefixes in S3). Returns (keys, common_prefixes)."""
        keys, prefixes = [], []
        for key in sorted(self.buckets[bucket]):
            if not key.startswith(prefix) or key <= start_after:
                continue
            if self.buckets[bucket][key][-1].delete_marker:
                continue
            if delimiter:
                rest = key[len(prefix):]
                if delimiter in rest:
                    p = prefix + rest.split(delimiter, 1)[0] + delimiter
                    if p not in prefixes:
                        prefixes.append(p)
                    continue
            keys.append(key)
            if len(keys) + len(prefixes) >= max_keys:
                break
        return keys, prefixes

    def delete_object(self, bucket: str, key: str) -> None:
        versions = self.buckets[bucket].get(key)
        if not versions:
            return                                   # DELETE is idempotent
        if self.versioning[bucket]:
            versions.append(ObjectVersion(self._next_id("d"), [], "", self.clock.now,
                                          delete_marker=True))
            return
        for v in versions:
            self._release(v)
        del self.buckets[bucket][key]

    # -------------------------------------------------------------- multipart upload
    def create_multipart_upload(self, bucket: str, key: str) -> str:
        upload_id = self._next_id("u")
        self.uploads[upload_id] = Upload(bucket, key)
        return upload_id

    def upload_part(self, upload_id: str, part_number: int, data: bytes) -> str:
        """Parts can arrive in any order, in parallel, and be retried: re-uploading a part
        number replaces the previous attempt (idempotent). Returns the part's ETag (MD5)."""
        upload = self.uploads[upload_id]
        if not 1 <= part_number <= 10_000:
            raise ValueError("part numbers are 1..10,000")
        manifest = self.stage(data)
        for digest, _ in manifest:
            self.chunks.incref(digest)              # an in-progress part holds references
        old = upload.parts.get(part_number)
        if old is not None:
            for digest, _ in old[0]:
                self.chunks.decref(digest)
        etag = hashlib.md5(data).hexdigest()
        upload.parts[part_number] = (manifest, etag)
        return etag

    def complete_multipart_upload(self, upload_id: str,
                                  parts: List[Tuple[int, str]]) -> ObjectVersion:
        """Stitch parts (ascending part numbers, matching ETags) into one object by
        concatenating their manifests. ETag = MD5 of the concatenated part MD5s + '-N'."""
        upload = self.uploads[upload_id]
        numbers = [p for p, _ in parts]
        if numbers != sorted(set(numbers)):
            raise ValueError("parts must be listed in strictly ascending order")
        manifest: Manifest = []
        md5s = b""
        for i, (number, etag) in enumerate(parts):
            if number not in upload.parts or upload.parts[number][1] != etag:
                raise ValueError(f"part {number}: unknown part or ETag mismatch")
            part_manifest, _ = upload.parts[number]
            size = sum(s for _, s in part_manifest)
            if i < len(parts) - 1 and size < self.min_part_size:
                raise ValueError(f"part {number} is {size} bytes, below the minimum part size")
            manifest.extend(part_manifest)
            md5s += bytes.fromhex(etag)
        etag = f"{hashlib.md5(md5s).hexdigest()}-{len(parts)}"
        version = self.commit(upload.bucket, upload.key, manifest, etag)
        self._drop_upload(upload_id)                # parts' references are released
        return version

    def abort_multipart_upload(self, upload_id: str) -> None:
        self._drop_upload(upload_id)

    def _drop_upload(self, upload_id: str) -> None:
        upload = self.uploads.pop(upload_id)
        for manifest, _ in upload.parts.values():
            for digest, _ in manifest:
                self.chunks.decref(digest)

    # -------------------------------------------------------------- presigned URLs
    def presign(self, method: str, bucket: str, key: str, expires_in: float) -> str:
        """A URL anyone can use until it expires, without credentials: the server signs
        (method, bucket, key, expiry) with its secret. Clients upload/download straight to
        the storage tier, so your API servers never proxy the bytes."""
        expires = int(self.clock.now + expires_in)
        sig = self._sign(method, bucket, key, expires)
        return f"/{bucket}/{key}?X-Expires={expires}&X-Signature={sig}"

    def _sign(self, method: str, bucket: str, key: str, expires: int) -> str:
        msg = f"{method}\n{bucket}\n{key}\n{expires}".encode()
        return hmac.new(self.secret, msg, hashlib.sha256).hexdigest()

    def verify_presigned(self, method: str, url: str) -> bool:
        path, _, query = url.partition("?")
        bucket, _, key = path.lstrip("/").partition("/")
        params = dict(p.split("=", 1) for p in query.split("&") if "=" in p)
        try:
            expires = int(params["X-Expires"])
        except (KeyError, ValueError):
            return False
        if self.clock.now > expires:
            return False
        good = self._sign(method, bucket, key, expires)
        return hmac.compare_digest(good, params.get("X-Signature", ""))

    # -------------------------------------------------------------- GC reference
    def referenced_digests(self) -> Dict[str, int]:
        """Mark phase of mark-and-sweep: count references by walking ALL metadata. This is
        the slow, obviously-correct reference for the incremental refcounts."""
        refs: Dict[str, int] = {}
        for bucket in self.buckets.values():
            for versions in bucket.values():
                for v in versions:
                    for d, _ in v.manifest:
                        refs[d] = refs.get(d, 0) + 1
        for upload in self.uploads.values():
            for manifest, _ in upload.parts.values():
                for d, _ in manifest:
                    refs[d] = refs.get(d, 0) + 1
        return refs

    # -------------------------------------------------------------- lifecycle
    def apply_lifecycle(self, bucket: str, rules: List[Tuple[float, str]]) -> int:
        """rules = [(age_days, tier), ...] sorted by age; move each version to the coldest
        tier whose age it has reached. Returns versions moved."""
        moved = 0
        for versions in self.buckets[bucket].values():
            for v in versions:
                age_days = (self.clock.now - v.created) / 86400
                target = v.tier
                for days, tier in rules:
                    if age_days >= days:
                        target = tier
                if target != v.tier:
                    v.tier, moved = target, moved + 1
        return moved


# ====================================================================== storage tiers

# Amazon S3 list prices, us-east-1, first pricing band (public pricing page; they change, so
# treat them as orders of magnitude). storage $/GB-month, retrieval $/GB, minimum billed days,
# typical time to first byte.
TIERS = [
    ("S3 Standard", 0.023, 0.0, 0, "milliseconds"),
    ("S3 Standard-IA", 0.0125, 0.01, 30, "milliseconds"),
    ("Glacier Instant Retrieval", 0.004, 0.03, 90, "milliseconds"),
    ("Glacier Flexible Retrieval", 0.0036, 0.01, 90, "minutes to hours"),
    ("Glacier Deep Archive", 0.00099, 0.02, 180, "within 12 hours"),
]


def monthly_cost_per_tb(tier: Tuple[str, float, float, int, str],
                        read_fraction_per_month: float) -> float:
    """$ per TB-month = storage + retrieval of the fraction of the data read each month
    (request charges and minimum-duration penalties ignored)."""
    _, storage, retrieval, _, _ = tier
    return 1000 * storage + 1000 * retrieval * read_fraction_per_month


def cheapest_tier(read_fraction_per_month: float) -> str:
    return min(TIERS, key=lambda t: monthly_cost_per_tb(t, read_fraction_per_month))[0]


def main() -> None:
    rng = random.Random(1)
    store = ObjectStore(min_part_size=64 * 1024)
    store.create_bucket("photos")
    base = bytes(rng.getrandbits(8) for _ in range(200_000))
    v1 = store.put_object("photos", "2024/cat.jpg", base)
    edited = base[:100_000] + b"EDIT" + base[100_000:]
    store.put_object("photos", "2024/cat-edited.jpg", edited)
    cs = store.chunks
    print("Two near-identical 200 KB objects (one 4-byte insertion):")
    print(f"  logical bytes PUT: {len(base) + len(edited):,}; unique chunk bytes stored: "
          f"{cs.logical_bytes():,}; physical bytes on nodes (RS(4,2)): {cs.physical_bytes():,}")
    print(f"  ETag of v1: {v1.etag}, chunks: {len(v1.manifest)}")

    uid = store.create_multipart_upload("photos", "video.mp4")
    blob = bytes(rng.getrandbits(8) for _ in range(300_000))
    parts = [blob[i:i + 100_000] for i in range(0, len(blob), 100_000)]
    etags = {n: store.upload_part(uid, n, parts[n - 1]) for n in (3, 1, 2)}   # any order
    etags[2] = store.upload_part(uid, 2, parts[1])                             # a retry
    v = store.complete_multipart_upload(uid, [(n, etags[n]) for n in (1, 2, 3)])
    print(f"\nMultipart upload of 3 parts (uploaded 3, 1, 2, then 2 again): ETag {v.etag}")
    print("  reassembled == original:", store.get_object("photos", "video.mp4") == blob)

    store.chunks.nodes[0].fail()
    store.chunks.nodes[5].fail()
    print("\nTwo of 8 data nodes die. Every object still readable:",
          all(store.get_object("photos", k) is not None for k in store.buckets["photos"]))
    print("  scrub finds", len(cs.scrub()), "missing shards; repair rebuilt", cs.repair(),
          "; scrub after repair:", len(cs.scrub()))

    url = store.presign("GET", "photos", "2024/cat.jpg", expires_in=900)
    print(f"\nPresigned URL: {url[:60]}...")
    print("  valid now:", store.verify_presigned("GET", url),
          "| as PUT:", store.verify_presigned("PUT", url), end="")
    store.clock.advance(901)
    print(" | after 15 min:", store.verify_presigned("GET", url))

    print("\nKeys and 'folders' with delimiter '/':", store.list_objects("photos", delimiter="/"))
    print("\n$ per TB-month by tier (storage + retrieval) for a given monthly read fraction:")
    print(f"  {'tier':<28}" + "".join(f"{f:>9.0%}" for f in (0.0, 0.1, 1.0)))
    for t in TIERS:
        print(f"  {t[0]:<28}" + "".join(f"{monthly_cost_per_tb(t, f):>9.2f}"
                                        for f in (0.0, 0.1, 1.0)))


if __name__ == "__main__":
    main()
