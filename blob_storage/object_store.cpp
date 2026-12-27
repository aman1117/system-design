/// A tour of the toy object store: dedup of two near-identical objects, a multipart upload with a
/// retried part, two dead nodes and their repair, a presigned URL that expires, "folders", and what
/// each storage tier costs (object_store.hpp explains the design).
///
///     ./run blob_storage/object_store
#include "blob_storage/object_store.hpp"

using namespace blob_storage;

int main() {
    Random rng(1);
    const auto random_bytes = [&](int n) {
        Bytes b;
        for (int i = 0; i < n; ++i) b += static_cast<char>(rng.getrandbits(8));
        return b;
    };
    ObjectStore store({.min_part_size = 64 * 1024});
    ChunkStore& cs = store.chunks;
    store.create_bucket("photos");

    const Bytes base = random_bytes(200'000), edited = base.substr(0, 100'000) + "EDIT" + base.substr(100'000);
    const ObjectVersion v1 = store.put_object("photos", "2024/cat.jpg", base);
    store.put_object("photos", "2024/cat-edited.jpg", edited);
    print("Two near-identical 200 KB objects (one 4-byte insertion):");
    print("  logical bytes PUT: {:,}; unique chunk bytes stored: {:,}; physical bytes on nodes (RS(4,2)): {:,}",
          base.size() + edited.size(), cs.logical_bytes(), cs.physical_bytes());
    print("  ETag of v1: {}, chunks: {}", v1.etag, v1.manifest.size());

    const std::string upload = store.create_multipart_upload("photos", "video.mp4");
    const Bytes video = random_bytes(300'000);
    std::map<int, std::string> etags;
    for (const int part : {3, 1, 2, 2})
        etags[part] =
            store.upload_part(upload, part, video.substr((part - 1) * 100'000, 100'000));  // any order, one retry
    const ObjectVersion v = store.complete_multipart_upload(upload, {{1, etags[1]}, {2, etags[2]}, {3, etags[3]}});
    print("\nMultipart upload of 3 parts (uploaded 3, 1, 2, then 2 again): ETag {}", v.etag);
    print("  reassembled == original: {}", store.get_object("photos", "video.mp4") == video);

    cs.nodes[0].fail();
    cs.nodes[5].fail();
    const bool readable = store.get_object("photos", "2024/cat.jpg") == base &&
                          store.get_object("photos", "2024/cat-edited.jpg") == edited &&
                          store.get_object("photos", "video.mp4") == video;
    print("\nTwo of 8 data nodes die. Every object still readable: {}", readable);
    const std::size_t missing = cs.scrub().size();
    const int rebuilt = cs.repair();
    print("  scrub finds {} missing shards; repair rebuilt {} ; scrub after repair: {}", missing, rebuilt,
          cs.scrub().size());

    const std::string url = store.presign("GET", "photos", "2024/cat.jpg", 900);
    print("\nPresigned URL: {}...", url.substr(0, 60));
    out("  valid now: {} | as PUT: {}", store.verify_presigned("GET", url), store.verify_presigned("PUT", url));
    cs.clock.advance(901);
    print(" | after 15 min: {}", store.verify_presigned("GET", url));

    const ObjectStore::Listing listing = store.list_objects("photos", "", "", 1000, "/");
    print("\nKeys and 'folders' with delimiter '/': {}", std::pair(listing.keys, listing.common_prefixes));

    print("\n$ per TB-month by tier (storage + retrieval) for a given monthly read fraction:");
    print("  {:<28}{:>9.0%}{:>9.0%}{:>9.0%}", "tier", 0.0, 0.1, 1.0);
    for (const Tier& t : TIERS)
        print("  {:<28}{:>9.2f}{:>9.2f}{:>9.2f}", t.name, monthly_cost_per_tb(t, 0.0), monthly_cost_per_tb(t, 0.1),
              monthly_cost_per_tb(t, 1.0));
}
