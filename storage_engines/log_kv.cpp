/// The two append-only stores of log_kv.hpp at work: what one get reads without an index, what the
/// in-memory hash index changes, and what a merge and a restart do.
///
///     ./run storage_engines/log_kv
#include "storage_engines/log_kv.hpp"

using namespace storage_engines;

int main() {
    Random rng(0);
    SimDisk one_log;
    SimplestDB simple(one_log);
    for (int i = 0; i < 2000; ++i) {
        const std::string key = f("k{}", rng.randrange(500));
        simple.put(key, f("v{}", i));
    }
    one_log.counters.bytes_read = 0;
    simple.get("k7");
    print("SimplestDB: 2,000 writes, one get reads {:,} bytes (the whole log)", one_log.counters.bytes_read);

    SimDisk disk;
    LogKV db(disk, {.max_file_bytes = 16 * 1024});
    Dict<std::string, std::string> model;  // the truth to compare with
    for (int i = 0; i < 20000; ++i) {
        const std::string key = f("user{:05d}", rng.randrange(2000));
        if (rng.random() < 0.05) {
            db.erase(key);
            model.erase(key);
        } else {
            model[key] = f("value-{}-", i) + repeat("x", 30);
            db.put(key, model[key]);
        }
    }
    disk.counters.reads = 0;
    const std::vector<std::string> keys = model.keys();
    for (int i = 0; i < 100; ++i) require(db.get(keys[i]) == model[keys[i]], "LogKV returns a wrong value");
    const auto space_amp = [&] { return static_cast<double>(db.disk_bytes()) / static_cast<double>(db.live_bytes()); };
    print(
        "LogKV: 20,000 writes over 2,000 keys -> {} files, {:,} B on disk, {:,} B live (space amp {:.1f}x); 100 gets = "
        "{} reads",
        db.data_files().size(), db.disk_bytes(), db.live_bytes(), space_amp(), disk.counters.reads);
    db.merge();
    print("after merge: {} files, {:,} B (space amp {:.2f}x)", db.data_files().size(), db.disk_bytes(), space_amp());

    LogKV reopened(disk);
    bool ok = reopened.keydir.size() == model.size();
    for (const auto& [key, value] : model) ok &= reopened.get(key) == value;
    const auto& r = reopened.recovery;
    print("restart from hint files + log: {{'files': {}, 'keys': {}, 'torn_bytes': {}}}, all {} keys correct: {}",
          r.files, r.keys, r.torn_bytes, model.size(), ok);
}
