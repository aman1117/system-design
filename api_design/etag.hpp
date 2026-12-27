#pragma once
/// @file
/// Optimistic concurrency over HTTP from scratch: ETags, If-Match, 412 and the lost update.
///
/// The lost update: two clients GET the same document, each changes a different field, each PUTs
/// the whole document back. The second PUT silently erases the first change. Nobody gets an error.
/// HTTP's fix is optimistic concurrency control without locks:
///
///     GET  /docs/1                    -> 200, ETag: "v7-3f2a..."      (a version validator)
///     PUT  /docs/1  If-Match: "v7-…"  -> 200, ETag: "v8-…"   if the doc is still at v7
///                                     -> 412 Precondition Failed if someone wrote first:
///                                        re-GET, re-apply your change, retry
///     PUT  /docs/1  (no If-Match)     -> 428 Precondition Required, if the server insists
///     GET  /docs/1  If-None-Match: "v8-…" -> 304 Not Modified (no body: saves bandwidth)
///
/// It is the HTTP spelling of `UPDATE docs SET ..., version = version + 1 WHERE id = 1 AND
/// version = 7` (0 rows updated = conflict). No lock is held between read and write, so a client
/// that walks away blocks nobody; the cost is retries under contention.
///
///     ./run api_design/etag     (the demo, etag.cpp)

#include <stdexcept>
#include <string>

#include "api_design/scheduler.hpp"
#include "common/dict.hpp"
#include "common/hash.hpp"
#include "common/json.hpp"

namespace api_design {

struct DocResponse {
    int status = 0;
    Json body = {};  ///< null when the answer has no body
    std::string etag = {};
    std::size_t nbytes = 0;  ///< size of the body on the wire
};

/// Strong validator: changes whenever the representation changes. Including the version (not only
/// a content hash) avoids ABA: content A -> B -> A gets a NEW etag each time.
inline std::string make_etag(i64 version, const Json& body) {
    const std::string bytes = body.dump({-1, ", ", ": ", true, true});  // sorted keys: equal bodies give equal bytes
    return f("\"v{}-{}\"", version, hex(sha256(bytes)).substr(0, 12));
}

/// A tiny resource server for /docs/{id}.
class DocumentStore {
  public:
    explicit DocumentStore(bool require_if_match = false) : require_if_match_(require_if_match) {}

    DocResponse create(const std::string& id, const Json& body) {
        docs[id] = {body, 1};
        return {201, body, current_etag(id)};
    }
    std::string current_etag(const std::string& id) const { return make_etag(docs.at(id).version, docs.at(id).body); }

    DocResponse get(const std::string& id, const std::string& if_none_match = "") const {
        if (!docs.contains(id)) return {404};
        const std::string tag = current_etag(id);
        if (if_none_match == tag) return {304, {}, tag};
        const Json& body = docs.at(id).body;
        return {200, body, tag, body.dump().size()};
    }
    DocResponse put(const std::string& id, const Json& body, const std::string& if_match = "") {
        if (!docs.contains(id)) return {404};
        if (if_match.empty() && require_if_match_) return {428, Json::object({{"error", "If-Match header required"}})};
        if (!if_match.empty() && if_match != "*" && if_match != current_etag(id))
            return {412, Json::object({{"error", "resource changed since you read it"}}), current_etag(id)};
        // In a real database the compare above and this write are one atomic statement.
        docs[id] = {body, docs.at(id).version + 1};
        ++writes;
        return {200, body, current_etag(id)};
    }

    struct Document {
        Json body;
        i64 version = 0;
    };
    Dict<std::string, Document> docs;
    i64 writes = 0;

  private:
    bool require_if_match_;
};

// ---------------------------------------------------------------- clients that edit the same document

struct EditStats {
    i64 requests = 0, conflicts = 0, done = 0;
};

/// Read-modify-write `count += 1` and append a tag, `times` times. Each HTTP call is a yield point:
/// another client may run between our GET and our PUT.
inline Task<> increment_client(DocumentStore& store, std::string id, int times, bool use_if_match, EditStats& stats,
                               int max_retries = 1000) {
    for (int i = 0; i < times; ++i) {
        for (int tries = 0;; ++tries) {
            if (tries == max_retries) throw std::runtime_error("gave up after max_retries conflicts");
            const DocResponse read = store.get(id);
            ++stats.requests;
            co_await yield();
            Json body = read.body;
            body["count"] = body["count"].integer() + 1;
            body["log"].push_back(body["log"].size());
            const DocResponse write = store.put(id, body, use_if_match ? read.etag : "");
            ++stats.requests;
            co_await yield();
            if (write.status == 200) break;
            ++stats.conflicts;  // 412: someone wrote first; start over
        }
        ++stats.done;
    }
}

struct EditRun {
    i64 expected = 0, final_count = 0, lost = 0, conflicts = 0, requests = 0;
    double requests_per_write = 0;
    bool log_ok = false;  ///< the log is 0, 1, 2, ... with nothing missing or repeated
};
/// n_clients increment one counter `increments` times each, in a random interleaving.
inline EditRun simulate_edits(int n_clients, int increments, bool use_if_match, u64 seed) {
    Scheduler sched(seed);
    DocumentStore store;
    store.create("d1", Json::object({{"count", 0}, {"log", Json::array()}}));
    EditStats stats;
    for (int i = 0; i < n_clients; ++i) sched.spawn(increment_client(store, "d1", increments, use_if_match, stats));
    sched.run();

    const Json& doc = store.docs.at("d1").body;
    EditRun r;
    r.expected = i64{n_clients} * increments;
    r.final_count = doc["count"].integer();
    r.lost = r.expected - r.final_count;
    r.conflicts = stats.conflicts;
    r.requests = stats.requests;
    r.requests_per_write = static_cast<double>(r.requests) / static_cast<double>(r.expected);
    r.log_ok = static_cast<i64>(doc["log"].size()) == r.final_count;
    for (i64 i = 0; r.log_ok && i < r.final_count; ++i) r.log_ok = doc["log"][i] == Json(i);
    return r;
}

}  // namespace api_design
