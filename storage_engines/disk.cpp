/// A power cut on the simulated disk (disk.hpp): what survives, and why a file that was fsynced can
/// still vanish.
///
///     ./run storage_engines/disk
#include "storage_engines/disk.hpp"

#include "common/text.hpp"

using namespace storage_engines;

/// Every file with its content; the b marks raw bytes.
std::string contents(Disk& d) {
    std::vector<std::string> files;
    for (const std::string& name : d.list()) files.push_back(repr(name) + ": b" + repr(d.read_all(name)));
    return "{" + join(files, ", ") + "}";
}

int main() {
    Random rng(1);
    SimDisk d;
    d.create("a.log");
    d.sync_dir();
    d.append("a.log", "hello ");
    d.fsync("a.log");
    d.append("a.log", "world, not yet fsynced");
    d.create("b.log");
    d.append("b.log", "file whose directory entry was never synced");
    d.fsync("b.log");
    print("before crash: {}", contents(d));
    const i64 lost = d.crash(rng);
    print("after crash:  {} {{'lost_bytes': {}}}", contents(d), lost);
    print("\nb.log was fsynced but vanished: its directory entry was never made durable.");
}
