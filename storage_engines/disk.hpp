#pragma once
/// @file
/// Two "disks" with the same tiny API: RealDisk (files in a folder, real fsync) and SimDisk (in
/// memory, with a faithful crash model). Every engine in this folder writes through this API, so
/// the same code can be benchmarked on real files and crash-tested thousands of times in memory.
///
/// Key idea: a write() that returned is NOT durable. It sits in the OS page cache until fsync(); a
/// power cut drops everything not yet fsynced, and the last write in flight can be torn (only a
/// prefix reaches the platter or the flash). The *directory* is a file too: a newly created or
/// renamed file can vanish after a crash unless the directory was fsynced. SimDisk models exactly
/// that:
///
///     per file  : durable bytes + pending (page-cache) bytes; fsync(file) moves pending -> durable
///     namespace : live name->file map + durable name->file map; sync_dir() moves live -> durable
///     crash()   : namespace := durable namespace; each file := durable + random prefix of pending
///                 (optionally with one garbage byte at the end, like a half-written sector)
///
/// SimDisk can also throw Crash at the N-th mutating operation, so a test can kill an engine in the
/// middle of a flush, a compaction or a manifest swap and check that recovery is correct.
///
///     ./run storage_engines/disk

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <io.h>  // _commit
#else
#include <fcntl.h>   // open
#include <unistd.h>  // fsync
#endif

#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"

namespace storage_engines {

using namespace lab;

/// Thrown when the injected crash point is reached: the power is gone.
struct Crash : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// What an engine did to its disk so far.
struct Counters {
    i64 bytes_written = 0, bytes_read = 0, reads = 0, fsyncs = 0;
};

/// The API every engine writes through. A file is a name and bytes that only grow at the end.
class Disk {
  public:
    virtual ~Disk() = default;

    /// A new empty file; replaces an old one of that name.
    virtual void create(const std::string& name) = 0;
    /// Add bytes at the end. Returns the offset of the first one.
    virtual i64 append(const std::string& name, std::string_view data) = 0;
    /// Returns when all bytes of the file so far are durable.
    virtual void fsync(const std::string& name) = 0;
    /// Returns when the file NAMES are durable.
    virtual void sync_dir() = 0;
    /// Atomic: a crash leaves the old name or the new one. Replaces an existing `to`.
    virtual void rename(const std::string& from, const std::string& to) = 0;
    virtual void remove(const std::string& name) = 0;
    /// Fewer than `length` bytes come back at the end of the file.
    virtual std::string read(const std::string& name, i64 offset, i64 length) = 0;
    virtual i64 size(const std::string& name) = 0;
    virtual bool exists(const std::string& name) = 0;
    /// All names, sorted.
    virtual std::vector<std::string> list() = 0;

    std::string read_all(const std::string& name) { return read(name, 0, size(name)); }
    i64 total_bytes() {
        i64 n = 0;
        for (const std::string& name : list()) n += size(name);
        return n;
    }

    Counters counters;
};

// ---------------------------------------------------------------- in memory, with power cuts

class SimDisk : public Disk {
  public:
    /// Let `after_ops` more mutating operations succeed and cut the power during the next one. If
    /// that is an append, a random prefix of it is written; `rng` picks the length.
    void arm_crash(i64 after_ops, Random& rng) { countdown_ = after_ops, rng_ = &rng; }

    void create(const std::string& name) override {
        if (_tick()) throw Crash("create " + name);
        live_[name] = std::make_shared<File>();
    }
    i64 append(const std::string& name, std::string_view data) override {
        File& f = _file(name);
        const i64 offset = f.size();
        if (_tick()) {
            f.pending += data.substr(0, rng_->below(std::ssize(data) + 1));  // a torn write
            throw Crash("append " + name);
        }
        f.pending += data;
        counters.bytes_written += std::ssize(data);
        return offset;
    }
    void fsync(const std::string& name) override {
        if (_tick()) throw Crash("fsync " + name);
        File& f = _file(name);
        f.durable += f.pending;
        f.pending.clear();
        ++counters.fsyncs;
    }
    void sync_dir() override {
        if (_tick()) throw Crash("sync_dir");
        durable_names_ = live_;
        ++counters.fsyncs;
    }
    void rename(const std::string& from, const std::string& to) override {
        if (_tick()) throw Crash("rename " + from);
        const std::shared_ptr<File> f = live_.at(from);
        live_.erase(from);
        live_[to] = f;
    }
    void remove(const std::string& name) override {
        if (_tick()) throw Crash("delete " + name);
        live_.erase(name);
    }
    std::string read(const std::string& name, i64 offset, i64 length) override {
        const File& f = _file(name);
        const i64 on_disk = std::ssize(f.durable);
        std::string data = _slice(f.durable, offset, length);
        if (std::ssize(data) < length)  // the rest lives in the page cache (not yet fsynced)
            data += _slice(f.pending, std::max<i64>(0, offset - on_disk), length - std::ssize(data));
        ++counters.reads;
        counters.bytes_read += std::ssize(data);
        return data;
    }
    i64 size(const std::string& name) override { return _file(name).size(); }
    bool exists(const std::string& name) override { return live_.count(name) != 0; }
    std::vector<std::string> list() override {
        std::vector<std::string> names;
        for (const auto& [name, file] : live_) names.push_back(name);
        return names;
    }

    /// Power failure: lose unsynced bytes and unsynced directory entries. With `torn`, a random
    /// prefix of a file's unsynced bytes did reach the disk; with `garbage`, the last byte of that
    /// prefix may be wrong. Returns the number of bytes lost.
    i64 crash(Random& rng, bool torn = true, bool garbage = true) {
        i64 lost = 0;
        live_ = durable_names_;
        for (auto& [name, file] : live_) {  // in name order: crashes must be reproducible
            std::string& tail = file->pending;
            const i64 keep = torn && !tail.empty() ? rng.below(std::ssize(tail) + 1) : 0;
            lost += std::ssize(tail) - keep;
            tail.resize(keep);
            if (garbage && !tail.empty() && rng.random() < 0.5) tail.back() = static_cast<char>(~tail.back());
            file->durable += tail;
            tail.clear();
        }
        countdown_ = -1;
        return lost;
    }

  private:
    struct File {
        std::string durable, pending;
        i64 size() const { return std::ssize(durable) + std::ssize(pending); }
    };
    /// The two namespaces share the files: fsync makes a file's bytes durable under both.
    using Names = std::map<std::string, std::shared_ptr<File>>;

    File& _file(const std::string& name) {
        const auto it = live_.find(name);
        if (it == live_.end()) throw std::runtime_error("no such file: " + name);
        return *it->second;
    }
    /// At most `length` bytes from `offset`: fewer (or none) at the end of `s`.
    static std::string _slice(const std::string& s, i64 offset, i64 length) {
        return offset < std::ssize(s) ? s.substr(offset, length) : "";
    }
    /// Count one mutating operation; true if this is the one where the power fails.
    bool _tick() { return countdown_ >= 0 && countdown_-- == 0; }

    Names live_, durable_names_;
    i64 countdown_ = -1;  // below 0: never crash
    Random* rng_ = nullptr;
};

// ---------------------------------------------------------------- real files

/// Force a file through the page cache to the device: fsync on Unix, _commit on Windows.
inline bool sync_file(std::FILE* f) {
#if defined(_WIN32)
    return std::fflush(f) == 0 && _commit(_fileno(f)) == 0;
#else
    return std::fflush(f) == 0 && ::fsync(fileno(f)) == 0;
#endif
}
/// Make the names in a folder durable. Windows cannot open a folder for this, and does not need it:
/// its file system (NTFS) keeps a journal of names itself.
inline bool sync_folder([[maybe_unused]] const std::string& path) {
#if defined(_WIN32)
    return true;
#else
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
#endif
}

/// The same API over a real folder. One cached handle per file: opening a file costs far more than
/// writing 50 bytes. A failed write or fsync throws and must never be retried: after an error the
/// OS may have dropped the data, so the only safe answer is to stop and recover from the log.
class RealDisk : public Disk {
  public:
    explicit RealDisk(const std::string& root) : root_(root) { std::filesystem::create_directories(root_); }

    void create(const std::string& name) override {
        handles_.erase(name);
        _check(File(std::fopen(_path(name).c_str(), "wb")) != nullptr, "create", name);
    }
    i64 append(const std::string& name, std::string_view data) override {
        std::FILE* f = _open(name);
        _check(std::fseek(f, 0, SEEK_END) == 0, "append to", name);
        const i64 offset = std::ftell(f);
        _check(std::fwrite(data.data(), 1, data.size(), f) == data.size(), "append to", name);
        counters.bytes_written += std::ssize(data);
        return offset;
    }
    void fsync(const std::string& name) override {
        _check(sync_file(_open(name)), "fsync", name);
        ++counters.fsyncs;
    }
    void sync_dir() override {
        _check(sync_folder(root_), "fsync the folder", root_);
        ++counters.fsyncs;
    }
    void rename(const std::string& from, const std::string& to) override {
        handles_.erase(from);
        handles_.erase(to);
        std::filesystem::rename(_path(from), _path(to));
    }
    void remove(const std::string& name) override {
        handles_.erase(name);
        std::filesystem::remove(_path(name));
    }
    std::string read(const std::string& name, i64 offset, i64 length) override {
        std::FILE* f = _open(name);
        std::string data(length, '\0');
        _check(std::fflush(f) == 0 && std::fseek(f, static_cast<long>(offset), SEEK_SET) == 0, "read", name);
        data.resize(std::fread(data.data(), 1, data.size(), f));
        ++counters.reads;
        counters.bytes_read += std::ssize(data);
        return data;
    }
    i64 size(const std::string& name) override {
        if (const auto it = handles_.find(name); it != handles_.end()) std::fflush(it->second.get());
        return std::filesystem::file_size(_path(name));
    }
    bool exists(const std::string& name) override { return std::filesystem::exists(_path(name)); }
    std::vector<std::string> list() override {
        std::vector<std::string> names;
        for (const auto& entry : std::filesystem::directory_iterator(root_))
            names.push_back(entry.path().filename().string());
        std::sort(names.begin(), names.end());
        return names;
    }

  private:
    struct Close {
        void operator()(std::FILE* f) const { std::fclose(f); }
    };
    using File = std::unique_ptr<std::FILE, Close>;

    std::string _path(const std::string& name) const { return (std::filesystem::path(root_) / name).string(); }
    std::FILE* _open(const std::string& name) {
        File& f = handles_[name];
        if (!f) f.reset(std::fopen(_path(name).c_str(), "r+b"));  // read and write; the file must exist
        _check(f != nullptr, "open", name);
        return f.get();
    }
    static void _check(bool ok, const std::string& what, const std::string& name) {
        if (!ok) throw std::runtime_error("cannot " + what + " " + name);
    }

    std::string root_;
    std::map<std::string, File> handles_;
};

// ---------------------------------------------------------------- what the engines store

/// A value, or nothing: the deletion marker ("tombstone") that a log-structured engine appends
/// instead of erasing old bytes.
using Value = std::optional<std::string>;
inline constexpr std::nullopt_t TOMB = std::nullopt;
/// On disk a tombstone is a value length that no real value has.
inline constexpr u32 TOMB_LEN = 0xFFFFFFFF;

inline i64 value_bytes(const Value& v) { return v ? std::ssize(*v) : 0; }

/// A record body with its checksum in front, so that a torn or damaged copy can be recognised.
inline std::string with_crc(const std::string& body) { return le_bytes(crc32(body), 4) + body; }

/// Decodes a binary record field by field, from left to right. (common/hash.hpp has the other
/// direction: le_bytes(v, 4) is the integer v as 4 bytes, lowest byte first.)
struct Reader {
    std::string_view data;
    std::size_t pos = 0;

    bool has(std::size_t n) const { return data.size() - pos >= n; }
    std::string_view bytes(std::size_t n) {
        const std::string_view s = data.substr(pos, n);
        pos += n;
        return s;
    }
    u64 integer(int width) { return from_le(bytes(width)); }
};

/// Stop if something that must always hold does not (unlike assert, also in a release build).
inline void require(bool ok, const std::string& what) {
    if (!ok) throw std::logic_error("this must never happen: " + what);
}

}  // namespace storage_engines
