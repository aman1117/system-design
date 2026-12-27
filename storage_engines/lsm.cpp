/// Leveled against tiered compaction on the same 60,000 writes, then the same engine on real files:
/// write, close, reopen, read everything back.
///
///     ./run storage_engines/lsm
#include "storage_engines/lsm.hpp"

#include "common/check.hpp"
#include "common/dict.hpp"

using namespace storage_engines;

using Model = Dict<std::string, std::string>;  // the truth to compare with

/// Random writes, 10% of them deletes. Returns what the engine must contain afterwards.
Model demo_workload(LSMTree& engine, int n_ops, int key_space, int seed = 0, int value_length = 40) {
    Random rng(seed);
    Model model;
    for (int i = 0; i < n_ops; ++i) {
        const std::string key = f("user{:07d}", rng.randrange(key_space));
        if (rng.random() < 0.1) {
            engine.erase(key);
            model.erase(key);
        } else {
            model[key] = ljust(f("v{}-", i), value_length, 'x');
            engine.put(key, model[key]);
        }
    }
    return model;
}

void compare_policies() {
    print("Same workload (60,000 writes over 20,000 keys, 10% deletes) on both policies,");
    print("4 KB memtable, 512 B blocks, 10 bloom bits/key, in-memory SimDisk:\n");
    print("{:>8} {:>9} {:>8} {:>6} {:>12} {:>9} {:>11} {:>12}", "policy", "WA(+WAL)", "WA(SST)", "files", "levels/runs",
          "space amp", "I/O per get", "files probed");
    for (const std::string policy : {"leveled", "tiered"}) {
        SimDisk disk;
        LSMTree db(disk, {.compaction = policy});
        const Model model = demo_workload(db, 60000, 20000);
        i64 live = 0, files = 0;
        for (const auto& [key, value] : model) live += std::ssize(key) + std::ssize(value);
        for (const Run& level : db.levels) files += std::ssize(level);

        Stats& s = db.stats;
        s.gets = s.blocks_read = s.files_probed = 0;
        Random rng(7);
        for (int i = 0; i < 2000; ++i) {
            const std::string key = f("user{:07d}", rng.randrange(20000));
            const auto truth = model.find(key);
            require(db.get(key) == (truth == model.end() ? Value(TOMB) : Value(truth->second)),
                    "the LSM-tree returns a wrong value");
        }
        const auto per_get = [&](i64 n) { return static_cast<double>(n) / static_cast<double>(s.gets); };
        print("{:>8} {:>9.2f} {:>8.2f} {:>6} {:>12} {:>9.2f} {:>11.2f} {:>12.2f}", policy, s.write_amp(),
              s.write_amp(false), files, policy == "leveled" ? db.levels.size() : db.levels[0].size(),
              static_cast<double>(db.disk_bytes()) / static_cast<double>(live), per_get(s.blocks_read),
              per_get(s.files_probed));
    }
}

void real_files() {
    const std::string root = repo_path("storage_engines/out/lsm_demo");
    std::filesystem::remove_all(root);
    const double start = now();
    Model model;
    i64 fsyncs = 0;
    {
        RealDisk disk(root);
        LSMTree db(disk, {.sync = "every:100"});
        model = demo_workload(db, 5000, 2000, 3);
        fsyncs = disk.counters.fsyncs;
    }  // the files are closed here
    bool ok = true;
    {
        RealDisk disk(root);
        LSMTree db(disk);  // reopen = recovery
        for (const auto& [key, value] : model) ok &= db.get(key) == value;
    }
    print("\nReal files in {}: 5,000 writes (fsync every 100), {} fsyncs, reopen, all reads correct: {} ({:.1f} s)",
          shown_path(root), fsyncs, ok, now() - start);
    std::filesystem::remove_all(root);
}

int main() {
    compare_policies();
    real_files();
}
