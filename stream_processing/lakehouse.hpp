#pragma once
/// @file
/// A lakehouse table format from scratch: immutable data files on a simulated object store plus an
/// ordered transaction log committed with put-if-absent (Delta Lake), or a compare-and-swap of a
/// catalog pointer to immutable metadata (Apache Iceberg).
///
/// The key idea (Armbrust et al., "Delta Lake: High-Performance ACID Table Storage over Cloud
/// Object Stores", VLDB 2020): the table is not the directory listing, it is the log. Version v is
/// the set of data files you get by replaying log records 0..v (each a list of `add` and `remove`
/// actions), starting from the newest checkpoint at or below v. A writer
///   1. reads the latest version r (and whatever data it needs),
///   2. writes new data files under fresh unique names (invisible: nothing references them yet),
///   3. tries to create log record r + 1 with an atomic put-if-absent.
/// If another writer created r + 1 first, the loser reads the winning commit and checks whether it
/// conflicts with what the loser read or deleted. No conflict: retry as r + 2 without rewriting any
/// data. Conflict: the operation fails and is re-run on a fresh snapshot. Readers never block: a
/// snapshot is a fixed list of immutable files.
///
/// Conflict rules implemented (Delta Lake's "Concurrency control" documentation):
///   ConcurrentAppend        the winner added data files in a partition this transaction read
///                           (under WriteSerializable, files from *blind appends* are ignored)
///   ConcurrentDeleteRead    the winner removed a file this transaction read
///   ConcurrentDeleteDelete  the winner removed a file this transaction also removes
///   ConcurrentTransaction   the winner committed for the same streaming appId
///   MetadataChanged         the winner changed the schema (a `metaData` action): every concurrent
///                           writer fails, even a blind append (ProtocolChanged likewise)
///
/// Also here: a checkpoint every 10 commits (Delta's default) plus a `_last_checkpoint` hint; time
/// travel; compaction (OPTIMIZE: rewrite small files with dataChange = false); vacuum (delete files
/// the latest version does not reference AND older than a retention threshold, 7 days by default,
/// because an in-flight writer's staged files are unreferenced too); idempotent streaming writes
/// with (appId, version) `txn` actions; per-file min/max statistics for data skipping; Z-order
/// clustering; and an Iceberg-style table whose commit moves a mutable "current metadata" pointer:
/// safe with compare-and-swap, losing commits with a plain PUT (last writer wins).
///
/// lakehouse.cpp runs all of it: ./run stream_processing/lakehouse

#include <algorithm>
#include <coroutine>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/json.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace stream_processing {

using namespace lab;

// ---------------------------------------------------------------- interleaving concurrent writers

/// `co_await yield()`: another writer or reader may run here.
inline std::suspend_always yield() { return {}; }

/// A routine that pauses at every `co_await yield()` and continues when next() is called: a C++20
/// coroutine. A race is an unlucky interleaving of such steps, so a scheduler that picks the next
/// routine with a seeded generator makes every race reproducible.
class Steps {
  public:
    struct promise_type {
        std::exception_ptr error;
        Steps get_return_object() { return Steps(std::coroutine_handle<promise_type>::from_promise(*this)); }
        std::suspend_always initial_suspend() noexcept { return {}; }  // nothing runs before the first next()
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() { error = std::current_exception(); }
    };
    Steps(Steps&& other) noexcept : routine_(std::exchange(other.routine_, nullptr)) {}
    Steps& operator=(Steps&& other) noexcept {
        std::swap(routine_, other.routine_);
        return *this;
    }
    ~Steps() {
        if (routine_) routine_.destroy();
    }

    /// Run to the next pause. False if the routine has ended instead.
    bool next() {
        routine_.resume();
        if (routine_.promise().error) std::rethrow_exception(routine_.promise().error);
        return !routine_.done();
    }
    /// Run to the end with nobody else in between.
    void finish() {
        bool more = true;
        while (more) more = next();
    }

  private:
    explicit Steps(std::coroutine_handle<promise_type> routine) : routine_(routine) {}
    std::coroutine_handle<promise_type> routine_;
};

/// Run all routines to their end, one random step at a time.
inline void interleave(std::vector<Steps> routines, Random rng) {
    while (!routines.empty()) {
        const i64 i = rng.below(static_cast<i64>(routines.size()));
        if (!routines[i].next()) routines.erase(routines.begin() + i);
    }
}

// ---------------------------------------------------------------- the object store

struct Row {
    std::string day;  ///< the partition column
    i64 id, x, y, v;
    auto operator<=>(const Row&) const = default;
};
inline const std::vector<std::string> COLUMNS = {"day", "id", "x", "y", "v"};
/// Columns with min/max statistics.
inline const std::map<std::string, i64 Row::*> STAT_COLUMNS = {{"id", &Row::id}, {"x", &Row::x}, {"y", &Row::y}};
/// x and y are in [0, 1024): 10 bits each.
inline constexpr i64 XY_RANGE = 1024;

struct FileNotFound : std::runtime_error {
    explicit FileNotFound(const std::string& key) : std::runtime_error("no object " + key) {}
};

/// An S3-like store: whole-object PUT/GET/DELETE/LIST, strongly consistent, plus the two
/// conditional writes table formats rely on. Counts requests: they are what you pay for.
class ObjectStore {
  public:
    /// A text (log records, metadata) or a data file: an immutable list of rows.
    using Object = std::variant<std::string, std::vector<Row>>;

    double clock = 0;  ///< simulated hours; experiments advance it
    struct Requests {
        i64 put = 0, get = 0, list = 0, del = 0;
    } requests;

    void put(const std::string& key, Object value) {
        ++requests.put;
        objects_[key] = {std::move(value), clock};
    }
    /// Create the object unless it exists (HTTP If-None-Match: *). Did we create it?
    bool put_if_absent(const std::string& key, Object value) {
        ++requests.put;
        return objects_.try_emplace(key, Stored{std::move(value), clock}).second;
    }
    /// Compare-and-swap (HTTP If-Match): replace the object only if it still is `expected`.
    bool put_if_match(const std::string& key, const Object& expected, Object value) {
        ++requests.put;
        const auto it = objects_.find(key);
        if (it == objects_.end() || it->second.value != expected) return false;
        it->second = {std::move(value), clock};
        return true;
    }
    const std::string& text(const std::string& key) { return std::get<std::string>(get(key)); }
    const std::vector<Row>& rows(const std::string& key) { return std::get<std::vector<Row>>(get(key)); }

    /// Keys that start with `prefix`, sorted.
    std::vector<std::string> list(const std::string& prefix) {
        ++requests.list;
        std::vector<std::string> keys;
        for (auto it = objects_.lower_bound(prefix); it != objects_.end() && it->first.starts_with(prefix); ++it)
            keys.push_back(it->first);
        return keys;
    }
    void erase(const std::string& key) {
        ++requests.del;
        objects_.erase(key);
    }
    /// Last-modified time in hours.
    double created(const std::string& key) const { return objects_.at(key).created; }

  private:
    const Object& get(const std::string& key) {
        ++requests.get;
        const auto it = objects_.find(key);
        if (it == objects_.end()) throw FileNotFound(key);
        return it->second.value;
    }
    struct Stored {
        Object value;
        double created = 0;
    };
    std::map<std::string, Stored> objects_;
};

inline std::vector<Row> read_rows(ObjectStore& store, const std::vector<std::string>& paths) {
    std::vector<Row> all;
    for (const std::string& p : paths) {
        const std::vector<Row>& rows = store.rows(p);
        all.insert(all.end(), rows.begin(), rows.end());
    }
    return all;
}

// ---------------------------------------------------------------- the log: actions and commits

using Numbers = std::map<std::string, i64>;

/// Per-file statistics written into the `add` action: what data skipping reads.
struct FileStats {
    i64 rows = 0;
    Numbers min, max;  ///< per column
};
inline FileStats file_stats(const std::vector<Row>& rows) {
    FileStats s{static_cast<i64>(rows.size()), {}, {}};
    for (const auto& [column, value] : STAT_COLUMNS) {
        i64 lo = rows.front().*value, hi = lo;
        for (const Row& r : rows) {
            lo = std::min(lo, r.*value);
            hi = std::max(hi, r.*value);
        }
        s.min[column] = lo;
        s.max[column] = hi;
    }
    return s;
}

struct AddFile {
    std::string path, day;
    bool data_change = true;  ///< false: compaction, the same rows in another file
    FileStats stats;
};
/// "Streaming job `app` has committed everything up to `epoch`."
struct StreamEpoch {
    std::string app;
    i64 epoch;
};

/// WriteSerializable is Delta's default: a blind append (an INSERT that read nothing) may take its
/// place in the serial order after a transaction that did not see it. Serializable: the serial
/// order is the log order.
enum class Isolation { WriteSerializable, Serializable };
inline std::string name(Isolation i) { return i == Isolation::Serializable ? "serializable" : "write_serializable"; }

struct CommitInfo {
    std::string operation;
    i64 op_id = 0;  ///< which Op of an experiment made this commit; 0 = none
    std::string day;
    Isolation isolation = Isolation::WriteSerializable;
    i64 read_version = -1;
    bool blind_append = true;
    double timestamp = 0;
};

/// One log record: the actions of one commit.
struct Commit {
    std::optional<std::vector<std::string>> schema;  ///< `metaData`: the new columns
    std::optional<i64> protocol;       ///< `protocol`: a table upgrade, the writer version it now requires
    std::vector<std::string> removes;  ///< paths
    std::vector<AddFile> adds;
    std::optional<StreamEpoch> txn;
    CommitInfo info;
};

inline Json to_json(const Numbers& m) {
    Json j = Json::object();
    for (const auto& [k, v] : m) j[k] = v;
    return j;
}
inline Numbers to_numbers(const Json& j) {
    Numbers m;
    for (const auto& [k, v] : j.members()) m[k] = v.integer();
    return m;
}
inline Json to_json(const AddFile& a) {
    const Json stats = Json::object(
        {{"numRecords", a.stats.rows}, {"minValues", to_json(a.stats.min)}, {"maxValues", to_json(a.stats.max)}});
    return Json::object({{"path", a.path},
                         {"partitionValues", Json::object({{"day", a.day}})},
                         {"dataChange", a.data_change},
                         {"stats", stats}});
}
inline AddFile to_add_file(const Json& j) {
    const Json& s = j["stats"];
    return {j["path"].str(),
            j["partitionValues"]["day"].str(),
            j["dataChange"].boolean(),
            {s["numRecords"].integer(), to_numbers(s["minValues"]), to_numbers(s["maxValues"])}};
}
/// Sorted keys: equal content gives equal bytes.
inline std::string to_text(const Json& j) { return j.dump({-1, ", ", ": ", true, true}); }

/// One JSON action per line, like the records of a real `_delta_log`.
inline std::string encode(const Commit& c) {
    std::vector<std::string> lines;
    const auto action = [&](const std::string& kind, const Json& body) {
        lines.push_back(to_text(Json::object({{kind, body}})));
    };
    if (c.schema) action("metaData", Json::object({{"partitionColumns", Json::array({"day"})}, {"schema", *c.schema}}));
    if (c.protocol) action("protocol", Json::object({{"minWriterVersion", *c.protocol}}));
    for (const std::string& path : c.removes) action("remove", Json::object({{"path", path}}));
    for (const AddFile& a : c.adds) action("add", to_json(a));
    if (c.txn) action("txn", Json::object({{"appId", c.txn->app}, {"version", c.txn->epoch}}));
    action("commitInfo", Json::object({{"operation", c.info.operation},
                                       {"opId", c.info.op_id},
                                       {"day", c.info.day},
                                       {"isolationLevel", name(c.info.isolation)},
                                       {"readVersion", c.info.read_version},
                                       {"isBlindAppend", c.info.blind_append},
                                       {"timestamp", c.info.timestamp}}));
    return join(lines, "\n");
}
inline Commit decode(const std::string& record) {
    Commit c;
    for (const Json& line : Json::parse_lines(record)) {
        const auto& [kind, body] = line.members().front();
        if (kind == "metaData") {
            c.schema.emplace();
            for (const Json& column : body["schema"].items()) c.schema->push_back(column.str());
        } else if (kind == "protocol") {
            c.protocol = body["minWriterVersion"].integer();
        } else if (kind == "remove") {
            c.removes.push_back(body["path"].str());
        } else if (kind == "add") {
            c.adds.push_back(to_add_file(body));
        } else if (kind == "txn") {
            c.txn = {body["appId"].str(), body["version"].integer()};
        } else if (kind == "commitInfo") {
            const Isolation level = body["isolationLevel"].str() == name(Isolation::Serializable)
                                        ? Isolation::Serializable
                                        : Isolation::WriteSerializable;
            c.info = {body["operation"].str(),       body["opId"].integer(),          body["day"].str(),         level,
                      body["readVersion"].integer(), body["isBlindAppend"].boolean(), body["timestamp"].number()};
        }
    }
    return c;
}

/// The table at one version: the result of replaying the log up to it.
struct Snapshot {
    i64 version = -1;
    std::map<std::string, AddFile> files;  ///< the live files, by path
    Numbers epochs;                        ///< streaming appId -> last committed epoch
    Numbers removed_at;                    ///< tombstones: path -> version that removed it

    void apply(const Commit& c, i64 v) {
        for (const std::string& path : c.removes) {
            files.erase(path);
            removed_at[path] = v;
        }
        for (const AddFile& a : c.adds) {
            files[a.path] = a;
            removed_at.erase(a.path);
        }
        if (c.txn) epochs[c.txn->app] = c.txn->epoch;
        version = v;
    }
    std::vector<std::string> paths() const {
        std::vector<std::string> out;
        for (const auto& [path, add] : files) out.push_back(path);
        return out;
    }
};

// ---------------------------------------------------------------- the table

class Transaction;

/// A Delta-style table: `<root>/_delta_log/<20-digit version>.json` holds newline-delimited JSON
/// actions; data files live under `<root>/day=<d>/`. Creating it writes version 0.
class DeltaTable {
  public:
    explicit DeltaTable(std::string root = "sales", i64 checkpoint_every = 10)
        : root(std::move(root)), log_folder(this->root + "/_delta_log/"), checkpoint_every(checkpoint_every) {
        Commit first;
        first.schema = COLUMNS;
        first.info.operation = "CREATE";
        store.put_if_absent(log_key(0), encode(first));
    }

    std::string log_key(i64 v) const { return f("{}{:020d}.json", log_folder, v); }
    std::string checkpoint_key(i64 v) const { return f("{}{:020d}.checkpoint.json", log_folder, v); }
    /// A name nobody else uses (real writers put a random UUID here).
    std::string new_data_key(const std::string& day) {
        return f("{}/day={}/part-{:05d}.parquet", root, day, ++files_named_);
    }

    Commit read_commit(i64 v) { return decode(store.text(log_key(v))); }

    /// List the log. Real clients first read the `_last_checkpoint` hint and list only from that
    /// version on: zero-padded names sort by version, so it is one LIST request.
    i64 latest_version() { return listed_versions(false).back(); }

    /// The table at `version` (default: the latest): the newest checkpoint at or below it, plus the
    /// log records after that checkpoint.
    Snapshot snapshot(std::optional<i64> version = {}, bool use_checkpoints = true) {
        const i64 last = version ? *version : latest_version();
        Snapshot snap;
        if (use_checkpoints) {
            std::vector<i64> saved = listed_versions(true);
            std::erase_if(saved, [&](i64 v) { return v > last; });
            if (!saved.empty()) {
                const Json state = Json::parse(store.text(checkpoint_key(saved.back())));
                snap = {state["version"].integer(), {}, to_numbers(state["txns"]), to_numbers(state["removed_at"])};
                for (const Json& add : state["files"].items()) snap.files[add["path"].str()] = to_add_file(add);
            }
        }
        for (i64 v = snap.version + 1; v <= last; ++v) snap.apply(read_commit(v), v);
        return snap;
    }

    /// Any client may write checkpoint v: it is a deterministic summary, so racing writers produce
    /// the same bytes. `_last_checkpoint` is only a hint, so a plain PUT is fine.
    void maybe_checkpoint(i64 v) {
        if (v % checkpoint_every) return;
        const Snapshot s = snapshot(v);
        Json files = Json::array();
        for (const auto& [path, add] : s.files) files.push_back(to_json(add));
        store.put(checkpoint_key(v), to_text(Json::object({{"version", v},
                                                           {"files", files},
                                                           {"txns", to_json(s.epochs)},
                                                           {"removed_at", to_json(s.removed_at)}})));
        store.put(log_folder + "_last_checkpoint", to_text(Json::object({{"version", v}})));
    }

    Transaction begin(const std::string& operation, i64 op_id, const std::string& day,
                      Isolation isolation = Isolation::WriteSerializable);

    /// The commitInfo of every version, oldest first.
    std::vector<CommitInfo> history() {
        std::vector<CommitInfo> out;
        for (i64 v = 0, last = latest_version(); v <= last; ++v) out.push_back(read_commit(v).info);
        return out;
    }

    ObjectStore store;
    const std::string root, log_folder;
    const i64 checkpoint_every;

  private:
    /// Versions that have a log record (or a checkpoint), in increasing order.
    std::vector<i64> listed_versions(bool checkpoints) {
        std::vector<i64> out;
        for (const std::string& key : store.list(log_folder))
            if (key.ends_with(".json") && key.ends_with(".checkpoint.json") == checkpoints)
                out.push_back(std::stoll(key.substr(log_folder.size(), 20)));
        return out;
    }
    int files_named_ = 0;
};

/// Optimistic transaction: read a snapshot, stage files, then commit with put-if-absent.
class Transaction {
  public:
    Transaction(DeltaTable& table, const CommitInfo& info) : table(table), snap(table.snapshot()) {
        staged.info = info;
        staged.info.read_version = snap.version;
    }

    /// The files of a partition. `predicate` = true records a read of the whole partition (UPDATE,
    /// overwrite); compaction reads only the specific files it rewrites.
    std::vector<std::string> files_in(const std::string& day, bool predicate = true) {
        if (predicate) read_partitions.insert(day);
        std::vector<std::string> paths;
        for (const auto& [path, add] : snap.files)
            if (add.day == day) paths.push_back(path);
        read_files.insert(paths.begin(), paths.end());
        return paths;
    }
    /// Write a data file now; it becomes part of the table only if the commit succeeds.
    void write_file(const std::vector<Row>& rows, bool data_change = true) {
        const std::string path = table.new_data_key(rows.front().day);
        table.store.put(path, rows);
        staged.adds.push_back({path, rows.front().day, data_change, file_stats(rows)});
    }
    void remove(const std::vector<std::string>& paths) {
        staged.removes.insert(staged.removes.end(), paths.begin(), paths.end());
    }
    /// Commit a new table schema (a `metaData` action), like ALTER TABLE ADD COLUMNS.
    void set_schema(const std::vector<std::string>& columns) { staged.schema = columns; }

    /// `winner` is the commit that took the version this transaction tried. Returns the name of the
    /// first Delta conflict rule it violates (rules and names: top of this file, in the order
    /// MetadataChanged, ProtocolChanged, then as listed), or nothing if the transaction may move to
    /// the next version without re-executing. Must honour WriteSerializable (ignore the files of the
    /// winner's blind appends) vs Serializable, and ignore added files with data_change = false.
    /// Graded by streaming_check.cpp section 6 (README section 6.2).
    std::optional<std::string> conflict_with(const Commit& winner) const {
        if (winner.schema) return "MetadataChanged";  // a schema change invalidates every concurrent write
        if (winner.protocol) return "ProtocolChanged";
        const bool may_follow_us = winner.info.blind_append && staged.info.isolation == Isolation::WriteSerializable;
        if (!may_follow_us)
            for (const AddFile& a : winner.adds)
                if (a.data_change && read_partitions.count(a.day)) return "ConcurrentAppend";
        for (const std::string& path : winner.removes)
            if (read_files.count(path)) return "ConcurrentDeleteRead";
        for (const std::string& path : winner.removes)
            if (std::find(staged.removes.begin(), staged.removes.end(), path) != staged.removes.end())
                return "ConcurrentDeleteDelete";
        if (staged.txn && winner.txn && staged.txn->app == winner.txn->app) return "ConcurrentTransaction";
        return std::nullopt;
    }

    /// Write the staged actions as log record read version + 1 with put-if-absent. If that record
    /// exists, read it: on a conflict set `status` to its name and stop; otherwise try the next
    /// version with the same data files. On success set `status` = "committed" and `version`, and
    /// call table.maybe_checkpoint(version). `attempts` counts the put-if-absent requests.
    /// A coroutine: `co_await yield()` after every store request, so that writers interleave.
    /// Graded by streaming_check.cpp section 6 (README section 6.2).
    Steps commit(bool check_conflicts = true) {
        staged.info.blind_append =
            read_partitions.empty() && read_files.empty() && staged.removes.empty() && !staged.schema;
        staged.info.timestamp = table.store.clock;
        const std::string record = encode(staged);
        for (i64 v = staged.info.read_version + 1;; ++v) {  // ++v is the rebase: no data file is rewritten
            ++attempts;
            const bool won = table.store.put_if_absent(table.log_key(v), record);
            co_await yield();
            if (won) {
                status = "committed";
                version = v;
                table.maybe_checkpoint(v);
                co_return;
            }
            const Commit winner = table.read_commit(v);  // someone else is version v
            co_await yield();
            const std::optional<std::string> conflict = check_conflicts ? conflict_with(winner) : std::nullopt;
            if (conflict) {
                status = *conflict;
                co_return;
            }
        }
    }

    DeltaTable& table;
    const Snapshot snap;
    std::set<std::string> read_partitions, read_files;
    Commit staged;  ///< the log record this transaction wants to write
    int attempts = 0;
    std::string status = "open";
    i64 version = -1;
};

inline Transaction DeltaTable::begin(const std::string& operation, i64 op_id, const std::string& day,
                                     Isolation isolation) {
    return Transaction(*this, {operation, op_id, day, isolation});
}

/// Write `rows` as files of up to `rows_per_file` rows.
inline void write_files(Transaction& txn, const std::vector<Row>& rows, std::size_t rows_per_file,
                        bool data_change = true) {
    for (std::size_t begin = 0; begin < rows.size(); begin += rows_per_file) {
        const std::size_t end = std::min(rows.size(), begin + rows_per_file);
        txn.write_file(std::vector<Row>(rows.data() + begin, rows.data() + end), data_change);
    }
}

/// All rows of a version, sorted.
inline std::vector<Row> table_rows(DeltaTable& table, std::optional<i64> version = {}, bool use_checkpoints = true) {
    std::vector<Row> rows = read_rows(table.store, table.snapshot(version, use_checkpoints).paths());
    std::sort(rows.begin(), rows.end());
    return rows;
}

// ---------------------------------------------------------------- concurrent writers

enum class OpKind { Append, Update, Overwrite, Compact };
inline std::string name(OpKind k) {
    static const std::vector<std::string> names = {"append", "update", "overwrite", "compact"};
    return names[static_cast<std::size_t>(k)];
}
struct Op {
    i64 id;
    OpKind kind;
    std::string day;
    std::vector<Row> rows;  ///< what an append or overwrite writes
};
struct OpStats {
    i64 committed = 0;
    i64 log_writes = 0;  ///< put-if-absent attempts
    i64 reexecutions = 0;
    i64 compactions_skipped = 0;  ///< fewer than two files to merge
    Dict<std::string, i64> conflicts;
};

/// UPDATE t SET v = v + 1: replace `paths`, whose rows are `rows`, by one new file.
inline void stage_update(Transaction& txn, const std::vector<std::string>& paths, std::vector<Row> rows) {
    txn.remove(paths);
    for (Row& r : rows) ++r.v;
    if (!rows.empty()) txn.write_file(rows);
}

/// One table operation, re-run from a fresh snapshot after every conflict.
inline Steps run_op(DeltaTable& table, const Op& op, Isolation isolation, OpStats& stats, bool check_conflicts) {
    for (;;) {
        Transaction txn = table.begin(name(op.kind), op.id, op.day, isolation);
        co_await yield();
        if (op.kind == OpKind::Append) {
            txn.write_file(op.rows);
        } else if (op.kind == OpKind::Update) {  // UPDATE t SET v = v + 1 WHERE day = :day
            const std::vector<std::string> paths = txn.files_in(op.day);
            const std::vector<Row> rows = read_rows(table.store, paths);
            co_await yield();
            stage_update(txn, paths, rows);
        } else if (op.kind == OpKind::Overwrite) {  // INSERT OVERWRITE ... PARTITION (day = :day)
            txn.remove(txn.files_in(op.day));
            txn.write_file(op.rows);
        } else {  // OPTIMIZE ... WHERE day = :day
            const std::vector<std::string> paths = txn.files_in(op.day, false);
            if (paths.size() < 2) {
                ++stats.compactions_skipped;
                co_return;
            }
            const std::vector<Row> rows = read_rows(table.store, paths);
            co_await yield();
            txn.remove(paths);
            txn.write_file(rows, false);
        }
        co_await yield();
        for (Steps commit = txn.commit(check_conflicts); commit.next();) co_await yield();
        stats.log_writes += txn.attempts;
        if (txn.status == "committed") {
            ++stats.committed;
            co_return;
        }
        ++stats.conflicts[txn.status];
        ++stats.reexecutions;
    }
}
inline Steps writer(DeltaTable& table, const std::vector<Op>& plan, Isolation isolation, OpStats& stats,
                    bool check_conflicts = true) {
    for (const Op& op : plan)
        for (Steps s = run_op(table, op, isolation, stats, check_conflicts); s.next();) co_await yield();
}

/// How often each kind of operation is drawn.
using Mix = std::vector<std::pair<OpKind, double>>;
inline std::vector<std::vector<Op>> make_ops(int n_writers, int ops_per_writer, const Mix& mix, i64 seed,
                                             const std::vector<std::string>& days = {"d0", "d1"}, int rows_per_op = 4) {
    Random rng(seed);
    std::vector<OpKind> kinds;
    std::vector<double> weights;
    for (const auto& [kind, weight] : mix) kinds.push_back(kind), weights.push_back(weight);
    std::vector<std::vector<Op>> plans(static_cast<std::size_t>(n_writers));
    i64 id = 0;
    for (std::vector<Op>& plan : plans)
        for (int k = 0; k < ops_per_writer; ++k) {
            const OpKind kind = rng.choices(kinds, weights)[0];
            Op op{++id, kind, rng.choice(days), {}};
            if (kind == OpKind::Append || kind == OpKind::Overwrite)
                for (int j = 0; j < rows_per_op; ++j) {
                    const i64 x = rng.randrange(XY_RANGE), y = rng.randrange(XY_RANGE);
                    op.rows.push_back({op.day, id * 100 + j, x, y, 0});
                }
            plan.push_back(op);
        }
    return plans;
}

struct ConcurrentOptions {
    int n_writers = 6, ops_per_writer = 6;
    i64 seed = 0;
    Isolation isolation = Isolation::Serializable;
    Mix mix = {{OpKind::Append, 0.5}, {OpKind::Update, 0.25}, {OpKind::Overwrite, 0.1}, {OpKind::Compact, 0.15}};
    int n_readers = 0;
    bool check_conflicts = true;
};
struct ConcurrentRun {
    struct Read {  ///< what one reader saw
        i64 version;
        std::vector<Row> rows;
    };
    DeltaTable table;
    std::map<i64, Op> ops;
    OpStats stats;
    std::vector<Read> reads;
};
inline Steps reader(DeltaTable& table, int times, std::vector<ConcurrentRun::Read>& reads) {
    for (int i = 0; i < times; ++i) {
        const Snapshot snap = table.snapshot();
        co_await yield();
        std::vector<Row> rows;
        for (const std::string& path : snap.paths()) {  // file by file, while others commit
            const std::vector<Row>& file = table.store.rows(path);
            rows.insert(rows.end(), file.begin(), file.end());
            co_await yield();
        }
        std::sort(rows.begin(), rows.end());
        reads.push_back({snap.version, rows});
    }
}
/// Writers (and optional readers) interleaved step by step by a seeded scheduler.
inline ConcurrentRun run_concurrent(const ConcurrentOptions& o = {}) {
    ConcurrentRun run;
    const std::vector<std::vector<Op>> plans = make_ops(o.n_writers, o.ops_per_writer, o.mix, o.seed);
    std::vector<Steps> routines;
    for (const std::vector<Op>& plan : plans) {
        for (const Op& op : plan) run.ops.emplace(op.id, op);
        routines.push_back(writer(run.table, plan, o.isolation, run.stats, o.check_conflicts));
    }
    for (int r = 0; r < o.n_readers; ++r) routines.push_back(reader(run.table, o.ops_per_writer, run.reads));
    interleave(std::move(routines), Random(o.seed + 1));
    return run;
}

// ---------------------------------------------------------------- references for the check

/// The logical meaning of each operation, applied one after another: the serial answer.
inline std::vector<Row> replay_ops(const std::vector<Op>& ops) {
    std::map<i64, Row> state;  // by id
    for (const Op& op : ops) {
        if (op.kind == OpKind::Update)
            for (auto& [id, row] : state) row.v += row.day == op.day;
        if (op.kind == OpKind::Overwrite)
            std::erase_if(state, [&](const auto& item) { return item.second.day == op.day; });
        for (const Row& r : op.rows) state[r.id] = r;  // appends and overwrites
    }
    std::vector<Row> rows;
    for (const auto& [id, row] : state) rows.push_back(row);
    std::sort(rows.begin(), rows.end());
    return rows;
}

/// The operations in the order of their commits: the first v of them made version v.
inline std::vector<Op> log_order(ConcurrentRun& run) {
    std::vector<Op> ops;
    for (const CommitInfo& c : run.table.history())
        if (c.op_id) ops.push_back(run.ops.at(c.op_id));
    return ops;
}

struct SerialOrder {
    std::vector<Op> ops;
    int moved = 0;  ///< appends that were serialized later than the log shows them
};
/// WriteSerializable promises a serial order that may differ from the log order only for blind
/// appends: an append that a concurrent writer of the same partition did not see is serialized
/// after that writer. Returns that order.
inline SerialOrder write_serializable_order(ConcurrentRun& run) {
    const std::vector<CommitInfo> history = run.table.history();
    const i64 n = static_cast<i64>(history.size());
    SerialOrder order;
    std::vector<std::pair<double, Op>> placed;  // (position, operation)
    for (i64 v = 0; v < n; ++v) {
        const CommitInfo& c = history[v];
        if (!c.op_id) continue;
        double position = static_cast<double>(v);
        if (c.blind_append)
            for (i64 t = v + 1; t < n; ++t) {  // a later writer that had started before this append landed
                const CommitInfo& w = history[t];
                if (!w.blind_append && w.operation != name(OpKind::Compact) && w.day == c.day && w.read_version < v)
                    position = static_cast<double>(t) + 0.5;
            }
        order.moved += position != static_cast<double>(v);
        placed.emplace_back(position, run.ops.at(c.op_id));
    }
    std::stable_sort(placed.begin(), placed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [position, op] : placed) order.ops.push_back(op);
    return order;
}

// ---------------------------------------------------------------- idempotent streaming writes

/// A streaming job writes one file of 3 rows per epoch; after a crash it re-runs the last epoch (its
/// own checkpoint did not record the commit). With the `txn` action the sink skips epochs the table
/// already holds. Returns the rows in the table; right is 3 x epochs.
inline i64 stream_sink(bool use_txn, int epochs = 20, double replay_prob = 0.4, i64 seed = 0) {
    Random rng(seed);
    DeltaTable table("clicks");
    for (i64 epoch = 0; epoch < epochs;) {
        std::vector<Row> rows;
        for (i64 j = 0; j < 3; ++j) rows.push_back({"d0", epoch * 10 + j, j, j, 0});
        Transaction txn = table.begin("STREAMING UPDATE", 0, "d0");
        const auto last = txn.snap.epochs.find("job-1");
        const bool done = use_txn && last != txn.snap.epochs.end() && last->second >= epoch;
        if (!done) {
            txn.write_file(rows);
            if (use_txn) txn.staged.txn = {"job-1", epoch};
            txn.commit().finish();
        }
        if (rng.random() >= replay_prob) ++epoch;  // else: crash before the job checkpoint, same epoch again
    }
    return static_cast<i64>(table_rows(table).size());
}

// ---------------------------------------------------------------- compaction and vacuum

/// Rewrite a partition's files into files of up to `target_rows` (dataChange = false).
inline void optimize(DeltaTable& table, const std::string& day, std::size_t target_rows = 1000) {
    Transaction txn = table.begin("OPTIMIZE", 0, day);
    const std::vector<std::string> paths = txn.files_in(day, false);
    std::vector<Row> rows = read_rows(table.store, paths);
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.id < b.id; });
    txn.remove(paths);
    write_files(txn, rows, target_rows, false);
    txn.commit().finish();
    if (txn.status != "committed") throw std::logic_error("OPTIMIZE failed: " + txn.status);
}

inline constexpr double SAFE_RETENTION_HOURS = 168;  // Delta's default: 7 days

/// Delete data files the table no longer needs, at time `store.clock` (hours). A file is deleted
/// only if the latest version does not reference it AND it is older than the retention threshold: a
/// removed file once its `remove` committed more than `retention_hours` ago (versions that recent
/// stay readable: time travel, slow readers), an untracked file once it was written more than
/// `retention_hours` ago. Untracked files are orphans of failed writers, but also the staged files
/// of a transaction still in flight, which is why the age limit matters. Like Delta, refuse a
/// retention under 7 days unless the safety check is turned off. Returns the number of files
/// deleted.
inline int vacuum(DeltaTable& table, double retention_hours = SAFE_RETENTION_HOURS, bool retention_check = true) {
    if (retention_check && retention_hours < SAFE_RETENTION_HOURS)
        throw std::invalid_argument(
            f("retention {} h < {:.0f} h: pass retention_check = false if no transaction or reader runs longer",
              retention_hours, SAFE_RETENTION_HOURS));
    ObjectStore& store = table.store;
    const double cutoff = store.clock - retention_hours;
    const Snapshot snap = table.snapshot();
    int deleted = 0;
    for (const std::string& path : store.list(table.root + "/day=")) {
        if (snap.files.count(path)) continue;
        double unused_since = store.created(path);  // an orphan, or the staged file of a running writer
        if (const auto removed = snap.removed_at.find(path); removed != snap.removed_at.end())
            unused_since = table.read_commit(removed->second).info.timestamp;  // when it stopped being current
        if (unused_since > cutoff) continue;
        store.erase(path);
        ++deleted;
    }
    return deleted;
}

/// A table rewritten by one UPDATE of partition d0 every hour, for vacuum experiments.
inline DeltaTable hourly_updates(int hours = 30) {
    DeltaTable table("hourly");
    for (int h = 1; h <= hours; ++h) {
        table.store.clock = h;
        Transaction txn = table.begin("UPDATE", h, "d0");
        const std::vector<std::string> paths = txn.files_in("d0");
        if (paths.empty()) txn.write_file({{"d0", 1, 0, 0, 0}});
        else stage_update(txn, paths, read_rows(table.store, paths));
        txn.commit().finish();
    }
    return table;
}

struct VacuumRace {
    std::string status;  ///< of the writer's commit
    bool readable;       ///< can the latest version be read afterwards?
};
/// A writer stages a file at hour 30, takes `txn_hours` to commit, and VACUUM runs `vacuum_after`
/// hours into it.
inline VacuumRace vacuum_during_write(double retention_hours, double txn_hours = 3, double vacuum_after = 2) {
    DeltaTable table = hourly_updates(30);
    Transaction txn = table.begin("WRITE", 99, "d1");
    txn.write_file({{"d1", 7, 1, 1, 0}});  // staged: nothing references it yet
    table.store.clock = 30 + vacuum_after;
    vacuum(table, retention_hours, false);
    table.store.clock = 30 + txn_hours;
    txn.commit().finish();
    try {
        table_rows(table);
        return {txn.status, true};
    } catch (const FileNotFound&) {
        return {txn.status, false};
    }
}

// ---------------------------------------------------------------- data skipping and Z-order

/// Interleave the bits of x and y (Morton order), y first: nearby (x, y) get nearby keys.
/// Example: x = 5 = 101 and y = 3 = 011 give 01 10 11 = 27.
inline i64 zorder_key(i64 x, i64 y, int bits = 10) {
    i64 z = 0;
    for (int b = 0; b < bits; ++b) z |= ((x >> b) & 1) << (2 * b) | ((y >> b) & 1) << (2 * b + 1);
    return z;
}

/// How rows are clustered into files.
enum class Layout { Random, SortedByX, ZOrder };
inline const std::vector<Layout> LAYOUTS = {Layout::Random, Layout::SortedByX, Layout::ZOrder};
inline std::string name(Layout l) {
    static const std::vector<std::string> names = {"random", "x", "zorder"};
    return names[static_cast<std::size_t>(l)];
}

/// One table, rows clustered by `layout` into fixed-size files.
inline DeltaTable write_layout(std::vector<Row> rows, Layout layout, std::size_t rows_per_file = 100) {
    const auto sort_key = [&](const Row& r) {
        return layout == Layout::Random      ? std::pair(r.id, i64{0})
               : layout == Layout::SortedByX ? std::pair(r.x, r.y)
                                             : std::pair(zorder_key(r.x, r.y), i64{0});
    };
    std::stable_sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) { return sort_key(a) < sort_key(b); });
    DeltaTable table("t_" + name(layout));
    Transaction txn = table.begin("WRITE", 0, "d0");
    write_files(txn, rows, rows_per_file);
    txn.commit().finish();
    return table;
}

struct ScanResult {
    std::vector<Row> rows;
    int files_read = 0;
};
/// SELECT * WHERE lo <= column <= hi, skipping files whose [min, max] cannot match.
inline ScanResult scan(DeltaTable& table, const std::string& column, i64 lo, i64 hi, bool skipping = true) {
    ScanResult result;
    for (const auto& [path, add] : table.snapshot().files) {
        if (skipping && (add.stats.max.at(column) < lo || add.stats.min.at(column) > hi)) continue;
        ++result.files_read;
        for (const Row& r : table.store.rows(path))
            if (const i64 value = r.*STAT_COLUMNS.at(column); lo <= value && value <= hi) result.rows.push_back(r);
    }
    std::sort(result.rows.begin(), result.rows.end());
    return result;
}

struct FilesRead {
    double x = 0, y = 0;  ///< share of the files read by a predicate on x, on y
};
/// Range predicates of `width` on x and on y, against each layout.
inline std::map<Layout, FilesRead> skipping_table(int n_rows = 20000, std::size_t rows_per_file = 100,
                                                  int n_queries = 40, i64 width = 32, i64 seed = 0) {
    Random rng(seed);
    std::vector<Row> rows;
    for (i64 id = 0; id < n_rows; ++id) {
        const i64 x = rng.randrange(XY_RANGE), y = rng.randrange(XY_RANGE);
        rows.push_back({"d0", id, x, y, 0});
    }
    std::map<Layout, FilesRead> out;
    for (const Layout layout : LAYOUTS) {
        DeltaTable table = write_layout(rows, layout, rows_per_file);
        const auto n_files = static_cast<double>(table.snapshot().files.size());
        Random queries(seed + 1);
        const auto share_read = [&](const std::string& column) {
            i64 read = 0;
            for (int q = 0; q < n_queries; ++q) {
                const i64 lo = queries.randrange(XY_RANGE - width);
                read += scan(table, column, lo, lo + width - 1).files_read;
            }
            return static_cast<double>(read) / (n_queries * n_files);
        };
        const double x = share_read("x");
        out[layout] = {x, share_read("y")};
    }
    return out;
}

/// A streaming sink: every commit adds `files_per_commit` tiny files (one per writer task). Returns
/// the number of files a full scan must open after each commit. compact_every = 0: never compact.
inline std::vector<i64> small_files(int compact_every = 0, int commits = 60, int files_per_commit = 8,
                                    int rows_per_file = 5) {
    DeltaTable table("events");
    std::vector<i64> files;
    i64 next_id = 0;
    for (int c = 1; c <= commits; ++c) {
        Transaction txn = table.begin("STREAMING UPDATE", 0, "d0");
        for (int k = 0; k < files_per_commit; ++k) {
            std::vector<Row> rows;
            for (i64 j = 0; j < rows_per_file; ++j) rows.push_back({"d0", next_id++, j, j, 0});
            txn.write_file(rows);
        }
        txn.commit().finish();
        if (compact_every && c % compact_every == 0) optimize(table, "d0");
        files.push_back(static_cast<i64>(table.snapshot().files.size()));
    }
    return files;
}

// ---------------------------------------------------------------- Iceberg-style pointer commits

/// Iceberg-style table: every commit writes a new immutable metadata file (here: the full file
/// list) and then moves the catalog's mutable `current` pointer to it. The pointer swap must be a
/// compare-and-swap (Hive metastore lock, JDBC/REST catalog, S3 If-Match); with a plain PUT the last
/// writer wins and silently drops concurrent commits.
class PointerTable {
  public:
    explicit PointerTable(bool compare_and_swap) : compare_and_swap_(compare_and_swap) {
        store.put(pointer, write_metadata(0, Json::array()));
    }

    std::size_t n_files() { return Json::parse(store.text(store.text(pointer)))["files"].size(); }

    Steps append(std::vector<Row> rows, int& retries) {
        const std::string data = f("events/data/part-{:05d}.parquet", ++files_named_);
        store.put(data, std::move(rows));  // written once, reused on retry
        co_await yield();
        for (;;) {
            const std::string current = store.text(pointer);
            Json metadata = Json::parse(store.text(current));
            co_await yield();
            metadata["files"].push_back(data);
            const std::string next = write_metadata(metadata["snapshot"].integer() + 1, metadata["files"]);
            co_await yield();
            if (!compare_and_swap_) {
                store.put(pointer, next);  // last writer wins
                co_return;
            }
            if (store.put_if_match(pointer, current, next)) co_return;
            ++retries;  // refresh and apply the append again
        }
    }

    ObjectStore store;
    const std::string pointer = "events/catalog/current";

  private:
    std::string write_metadata(i64 snapshot, const Json& files) {
        const std::string key = f("events/metadata/v{:05d}.metadata.json", ++files_named_);
        store.put(key, to_text(Json::object({{"snapshot", snapshot}, {"files", files}})));
        return key;
    }
    const bool compare_and_swap_;
    int files_named_ = 0;
};

struct PointerRace {
    std::size_t survive, expected;  ///< appended files
    int retries = 0;
};
inline Steps appender(PointerTable& table, int id, int appends, int& retries) {
    for (int k = 0; k < appends; ++k)
        for (Steps s = table.append({{"d0", id * 1000 + k, 0, 0, 0}}, retries); s.next();) co_await yield();
}
inline PointerRace pointer_race(bool compare_and_swap, i64 seed = 0, int n_writers = 6, int appends_each = 5) {
    PointerTable table(compare_and_swap);
    PointerRace race{0, static_cast<std::size_t>(n_writers * appends_each)};
    std::vector<Steps> writers;
    for (int w = 0; w < n_writers; ++w) writers.push_back(appender(table, w, appends_each, race.retries));
    interleave(std::move(writers), Random(seed));
    race.survive = table.n_files();
    return race;
}

// ---------------------------------------------------------------- the price of optimism

struct Contention {
    int writers;
    double log_writes, reexecutions;  ///< per commit
};
/// Every writer runs `kind` operations on one partition.
inline std::vector<Contention> contention(const std::vector<int>& writers, OpKind kind, int seeds = 6,
                                          int ops_per_writer = 6) {
    std::vector<Contention> out;
    for (const int n : writers) {
        OpStats stats;
        for (i64 seed = 0; seed < seeds; ++seed) {
            const std::vector<std::vector<Op>> plans = make_ops(n, ops_per_writer, {{kind, 1.0}}, seed, {"d0"});
            DeltaTable table;
            std::vector<Row> rows;
            for (i64 j = 1; j <= 10; ++j) rows.push_back({"d0", -j, j, j, 0});
            Transaction first = table.begin("WRITE", 0, "d0");
            first.write_file(rows);
            first.commit().finish();
            std::vector<Steps> routines;
            for (const std::vector<Op>& plan : plans)
                routines.push_back(writer(table, plan, Isolation::WriteSerializable, stats));
            interleave(std::move(routines), Random(seed + 7));
        }
        const auto commits = static_cast<double>(stats.committed);
        out.push_back(
            {n, static_cast<double>(stats.log_writes) / commits, static_cast<double>(stats.reexecutions) / commits});
    }
    return out;
}

}  // namespace stream_processing
