#pragma once
/// @file
/// Back-of-the-envelope estimation with units, so the arithmetic can't quietly lie.
///
/// What it builds: unit constants and human-readable formatters (bytes, counts, rates, times,
/// bits/s), a parser for quantities like "1.5 TB" or "250 us", the classic and modern latency
/// tables, a `Calc` that records every step of an estimate (name, value, unit, the arithmetic),
/// a capacity helper (`servers_needed`: utilization target, zone loss, N+2 spares) and three
/// worked examples that follow the same recipe:
///
///     DAU -> requests/day -> average QPS -> peak QPS -> storage/day, /year (with replicas)
///         -> bandwidth in/out -> cache size -> number of machines
///
/// Key idea: an estimate is a chain of multiplications. Write every factor down with its unit,
/// round aggressively (1 day ~ 10^5 s, 2^10 ~ 10^3), and keep the arithmetic visible so the
/// interviewer can check it and you can change one assumption and redo the chain in seconds.
///
/// estimate.cpp prints every table:
///
///     ./run estimation/estimate

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/text.hpp"

namespace estimation {

using namespace lab;

// ---------------------------------------------------------------- units

constexpr double SECONDS_PER_DAY = 86'400;
constexpr double SECONDS_PER_MONTH = 30 * SECONDS_PER_DAY;
constexpr double SECONDS_PER_YEAR = 365 * SECONDS_PER_DAY;

/// Powers of ten: disks and networks are sold in these.
constexpr double KB = 1e3, MB = 1e6, GB = 1e9, TB = 1e12, PB = 1e15, EB = 1e18, ZB = 1e21;
/// Powers of two: memory is counted in these.
constexpr double KiB = 1024, MiB = 1024 * KiB, GiB = 1024 * MiB, TiB = 1024 * GiB, PiB = 1024 * TiB, EiB = 1024 * PiB;

// ---------------------------------------------------------------- latency numbers

struct Latency {
    std::string operation;
    double ns;
};

/// The classic table, as popularised by Jeff Dean and Peter Norvig around 2010.
inline const std::vector<Latency> LATENCY_CLASSIC = {
    {"L1 cache reference", 0.5},
    {"Branch mispredict", 5},
    {"L2 cache reference", 7},
    {"Mutex lock/unlock", 25},
    {"Main memory reference", 100},
    {"Compress 1 KB (Snappy-class)", 3'000},
    {"Send 1 KB over 1 Gb/s network", 10'000},
    {"Read 4 KB randomly from SSD", 150'000},
    {"Read 1 MB sequentially from memory", 250'000},
    {"Round trip within same datacenter", 500'000},
    {"Read 1 MB sequentially from SSD", 1'000'000},
    {"Disk seek", 10'000'000},
    {"Read 1 MB sequentially from disk", 20'000'000},
    {"Packet California -> Netherlands -> California", 150'000'000},
};

/// Order-of-magnitude values for 2020s commodity hardware. These are deliberately rough: they are
/// derived from bandwidths (NVMe ~3-7 GB/s, DRAM ~10-25 GB/s per core, 100 Gb/s NICs) and typical
/// published device latencies. Measure your own hardware before you rely on them.
inline const std::vector<Latency> LATENCY_MODERN = {
    {"L1 cache reference", 1},
    {"Main memory reference", 100},
    {"Send 1 KB over 100 Gb/s network (serialization)", 80},
    {"Read 4 KB randomly from NVMe SSD", 80'000},
    {"Read 1 MB sequentially from memory", 50'000},
    {"Round trip within an availability zone", 200'000},
    {"Read 1 MB sequentially from NVMe SSD", 200'000},
    {"Round trip between availability zones", 1'000'000},
    {"Disk seek (HDD, unchanged)", 5'000'000},
    {"Read 1 MB sequentially from HDD (~200 MB/s)", 5'000'000},
    {"Round trip US East <-> US West", 65'000'000},
    {"Round trip US East <-> Europe", 80'000'000},
    {"Round trip US <-> Asia/Australia", 150'000'000},
};

/// Light in glass travels at about 2/3 of its speed in vacuum: 200 km per millisecond.
constexpr double FIBER_KM_PER_MS = 200;

/// Physics floor for a round trip over fiber; real routes add 30-100% for detours.
inline double min_rtt_ms(double distance_km) { return 2 * distance_km / FIBER_KM_PER_MS; }

// ---------------------------------------------------------------- numbers for people

/// Three significant digits and the largest unit that keeps the number at 1 or more. Each unit is
/// `step` times the one before it.
inline std::string scaled(double value, const std::vector<std::string>& units, double step) {
    const double size = std::fabs(value);
    double unit = 1;
    std::size_t i = 0;
    while (i + 1 < units.size() && size >= unit * step) unit *= step, ++i;
    const double v = size / unit;
    const int decimals = v >= 100 ? 0 : v >= 10 ? 1 : 2;
    return rstrip(f("{}{:.{}f} {}", value < 0 ? "-" : "", v, decimals, units[i]));
}

inline std::string human_bytes(double n, bool binary = false) {
    if (binary) return scaled(n, {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"}, 1024);
    return scaled(n, {"B", "KB", "MB", "GB", "TB", "PB", "EB", "ZB"}, 1000);
}

inline std::string human_count(double n) {
    if (std::fabs(n) < 1000 && n == std::trunc(n)) return f("{}", static_cast<i64>(n));
    return scaled(n, {"", "k", "M", "B", "T"}, 1000);
}

inline std::string human_rate(double per_second) { return human_count(per_second) + "/s"; }

/// Takes bytes per second and prints BITS per second, so nobody forgets the factor 8.
inline std::string human_bits(double bytes_per_second) {
    return scaled(8 * bytes_per_second, {"b/s", "kb/s", "Mb/s", "Gb/s", "Tb/s", "Pb/s"}, 1000);
}

inline std::string human_time(double seconds) {
    if (seconds < 1e-6) return f("{:.3g} ns", seconds * 1e9);
    if (seconds < 1e-3) return f("{:.3g} us", seconds * 1e6);
    if (seconds < 1) return f("{:.3g} ms", seconds * 1e3);
    if (seconds < 120) return f("{:.3g} s", seconds);
    if (seconds < 2 * 3600) return f("{:.3g} min", seconds / 60);
    if (seconds < 2 * SECONDS_PER_DAY) return f("{:.3g} h", seconds / 3600);
    if (seconds < 2 * SECONDS_PER_YEAR) return f("{:.3g} days", seconds / SECONDS_PER_DAY);
    return f("{:.3g} years", seconds / SECONDS_PER_YEAR);
}

/// "1.5 TB" -> 1.5e12 bytes, "250 us" -> 2.5e-4 s; with count = true, "3.2 B" -> 3.2e9.
/// The inverse of the human_* formatters (the check uses it to prove that they round-trip).
inline double parse_quantity(const std::string& text, bool count = false) {
    static const std::map<std::string, double> sizes_and_times = {
        {"B", 1},     {"KB", KB},   {"MB", MB},   {"GB", GB},   {"TB", TB},   {"PB", PB},   {"EB", EB}, {"ZB", ZB},
        {"KiB", KiB}, {"MiB", MiB}, {"GiB", GiB}, {"TiB", TiB}, {"PiB", PiB}, {"EiB", EiB},
        {"ns", 1e-9}, {"us", 1e-6}, {"ms", 1e-3}, {"s", 1},     {"min", 60},  {"h", 3600},
        {"days", SECONDS_PER_DAY},  {"years", SECONDS_PER_YEAR}};
    static const std::map<std::string, double> counts = {{"", 1}, {"k", 1e3}, {"M", 1e6}, {"B", 1e9}, {"T", 1e12}};
    const auto& units = count ? counts : sizes_and_times;

    const std::string s = strip(text);
    const std::string number = s.substr(0, s.find_first_not_of("0123456789.e+-"));
    const auto unit = units.find(strip(s.substr(number.size())));
    char* stop = nullptr;
    const double value = std::strtod(number.c_str(), &stop);
    if (number.empty() || *stop || unit == units.end())
        throw std::invalid_argument("cannot parse quantity " + repr(text));
    return value * unit->second;
}

// ---------------------------------------------------------------- capacity

/// Machines to serve `peak` load at most `target_util` busy, plus `spares` (N+2), surviving the
/// loss of a whole zone when zones > 1. Two zone-loss policies (README section 12):
///   A (no emergency_util): the survivors still run at target_util: x z/(z-1), then + spares.
///   B (emergency_util = u): the survivors may run at u (e.g. 0.85) during the zone loss; the
///     fleet is the larger of (headroom + spares) and the zone-loss need, spread evenly.
/// 50k QPS, 1k QPS/server, 60%, 3 zones, N+2: policy A -> 128, policy B at 85% -> 90.
inline i64 servers_needed(double peak, double per_server, double target_util = 0.7, int zones = 1, int spares = 2,
                          std::optional<double> emergency_util = std::nullopt) {
    const auto round_up = [](double x) { return static_cast<i64>(std::ceil(x)); };
    const i64 base = round_up(peak / (per_server * target_util));
    if (zones <= 1) return base + spares;                                         // N+2
    if (!emergency_util) return zones * round_up(base / (zones - 1.0)) + spares;  // A: survivors stay at the target
    return zones * std::max(round_up((base + spares) / (1.0 * zones)),            // B: survivors may run hotter
                            round_up(peak / ((zones - 1) * per_server * *emergency_util)));
}

/// Universal Scalability Law (Gunther): throughput of n nodes relative to one node.
/// sigma = contention (the serialized fraction, Amdahl), kappa = coherence (pairwise coordination,
/// which grows as n(n-1)). kappa = 0 is Amdahl's law, capped at 1/sigma.
inline double usl(double n, double sigma, double kappa) { return n / (1 + sigma * (n - 1) + kappa * n * (n - 1)); }

/// The node count where USL throughput peaks; beyond it, adding nodes *lowers* throughput.
/// Why there: 1/usl = (1 - sigma)/n + sigma - kappa + kappa n is smallest when its falling part
/// (1 - sigma)/n equals its rising part kappa n. Infinite when kappa = 0.
inline double usl_peak(double sigma, double kappa) {
    return kappa > 0 ? std::sqrt((1 - sigma) / kappa) : std::numeric_limits<double>::infinity();
}

// ---------------------------------------------------------------- recorded estimates

/// How the value of a row is written.
enum class Show { Count, Bytes, Bits, Rate, Time };

inline std::string show(double value, Show as) {
    switch (as) {
        case Show::Bytes: return human_bytes(value);
        case Show::Bits: return human_bits(value);
        case Show::Rate: return human_rate(value);
        case Show::Time: return human_time(value);
        case Show::Count: break;
    }
    return human_count(value);
}

/// A recorded estimate: every row keeps its arithmetic so the table can be audited.
class Calc {
  public:
    explicit Calc(std::string title) : title_(std::move(title)) {}

    /// Record one step and return its value, ready for the next step.
    double add(const std::string& name, double value, Show as, const std::string& how) {
        rows_.push_back({name, value, as, how});
        return value;
    }
    double operator[](const std::string& name) const {
        for (const Row& r : rows_)
            if (r.name == name) return r.value;
        throw std::out_of_range("no row named " + repr(name));
    }
    std::string table() const {
        std::size_t width = 0;
        for (const Row& r : rows_) width = std::max(width, r.name.size());
        std::string text = title_ + "\n" + repeat("-", static_cast<i64>(title_.size()));
        for (const Row& r : rows_) text += f("\n  {:<{}}  {:>11}   {}", r.name, width, show(r.value, r.as), r.how);
        return text;
    }

  private:
    struct Row {
        std::string name;
        double value;
        Show as;
        std::string how;
    };
    std::string title_;
    std::vector<Row> rows_;
};

/// A Twitter-like service: posting is rare, reading is constant, fan-out multiplies writes.
inline Calc twitter_like() {
    using enum Show;
    Calc c("Example 1: a Twitter-like timeline service");
    const double dau = c.add("DAU", 200e6, Count, "assumption");
    const double posts = c.add("posts/day", dau * 0.5, Count, "0.5 posts per user per day");
    const double loads = c.add("timeline loads/day", dau * 10, Count, "10 timeline loads per user per day");
    const double writes = c.add("avg write QPS", posts / SECONDS_PER_DAY, Rate, "posts/day / 86,400");
    const double reads = c.add("avg read QPS", loads / SECONDS_PER_DAY, Rate, "loads/day / 86,400");
    c.add("peak write QPS", writes * 3, Rate, "x3 daily peak (events: x10-30)");
    const double peak = c.add("peak read QPS", reads * 3, Rate, "x3 daily peak");
    c.add("fan-out inserts/s", writes * 200, Rate, "avg write QPS x 200 followers (push model)");
    const double text = c.add("text bytes/day", posts * 300, Bytes, "300 B per post incl. metadata");
    const double media = c.add("media bytes/day", posts * 0.2 * 1 * MB, Bytes, "20% of posts carry 1 MB");
    c.add("storage/year (x3 replicas)", (text + media) * 365 * 3, Bytes, "(text + media) x 365 x 3");
    c.add("API egress", reads * 20 * 300, Bits, "avg read QPS x 20 posts x 300 B");
    c.add("media egress (CDN)", reads * 10 * 200 * KB, Bits, "avg read QPS x 10 images x 200 KB");
    c.add("timeline cache", dau * 800 * 8, Bytes, "DAU x 800 post ids x 8 B");
    c.add("read servers", servers_needed(peak, 2'000, 0.6, 3), Count, "peak / (2k QPS x 0.6), 3 zones, N+2");
    return c;
}

/// A WhatsApp-like chat service: long-lived connections and many small messages.
inline Calc chat_app() {
    using enum Show;
    Calc c("Example 2: a chat app");
    const double dau = c.add("DAU", 500e6, Count, "assumption");
    const double messages = c.add("messages/day", dau * 40, Count, "40 messages sent per user per day");
    const double avg = c.add("avg message QPS", messages / SECONDS_PER_DAY, Rate, "messages/day / 86,400");
    const double peak = c.add("peak message QPS", avg * 2, Rate, "x2 evening peak");
    c.add("deliveries/s at peak", peak * 1.5, Rate, "x1.5 recipients on average (groups)");
    const double per_day = c.add("message bytes/day", messages * 200, Bytes, "200 B (100 B text + metadata)");
    c.add("storage/year (x3 replicas)", per_day * 365 * 3, Bytes, "x 365 x 3");
    const double conns = c.add("concurrent connections", dau * 0.3, Count, "30% of DAU online at peak");
    c.add("connection memory", conns * 64 * KB, Bytes, "64 KB per connection (buffers, TLS)");
    c.add("connection servers", servers_needed(conns, 500'000, 0.6, 3), Count, "500k conns/server x 0.6, 3 zones, N+2");
    c.add("bandwidth in at peak", peak * 200, Bits, "peak QPS x 200 B (+ TLS/framing)");
    c.add("message servers", servers_needed(peak * 2.5, 20'000, 0.6, 3), Count,
          "(1 write + 1.5 deliveries) x peak / (20k ops x 0.6), 3 zones, N+2");
    return c;
}

/// A YouTube-like site: storage is dominated by uploads, cost by egress bandwidth.
inline Calc video_site() {
    using enum Show;
    Calc c("Example 3: a video-sharing site");
    const double uploaded = c.add("hours uploaded/day", 500 * 60 * 24, Count, "500 hours per minute");
    const double per_hour = c.add("bytes per uploaded hour", (5 + 2.5 + 1 + 0.6 + 0.3) * 1e6 / 8 * 3600 + 2.25 * GB,
                                  Bytes, "ladder 5+2.5+1+0.6+0.3 Mb/s x 3,600 s + 2.25 GB original");
    const double per_day = c.add("new storage/day", uploaded * per_hour, Bytes, "hours/day x bytes/hour");
    c.add("storage/year (x1.4 erasure coded)", per_day * 365 * 1.4, Bytes, "x 365 x 1.4 (RS-style overhead)");
    const double watched = c.add("hours watched/day", 1e9, Count, "assumption: ~1 billion hours/day");
    const double streams = c.add("avg concurrent streams", watched * 3600 / SECONDS_PER_DAY, Count,
                                 "watch-seconds/day / 86,400 (Little's law)");
    const double egress = c.add("avg egress", streams * 2.5e6 / 8, Bits, "streams x 2.5 Mb/s");
    c.add("peak egress", egress * 2, Bits, "x2 evening peak");
    c.add("edge servers (100 Gb/s each)", servers_needed(egress * 2 * 8, 100e9, 0.7, 1, 0), Count,
          "peak / (100 Gb/s x 0.7), before zone redundancy");
    c.add("transcode CPU-hours/day", uploaded * 4 * 5, Count, "5 renditions x 4 CPU-hours per video hour");
    return c;
}

// ---------------------------------------------------------------- rules of thumb

struct RuleOfThumb {
    std::string name;
    double approx, exact;
    double error() const { return (approx - exact) / exact; }
};
inline std::vector<RuleOfThumb> rules_of_thumb() {
    return {{"1 day ~ 10^5 s", 1e5, SECONDS_PER_DAY},
            {"1 year ~ 3 x 10^7 s", 3e7, SECONDS_PER_YEAR},
            {"2^10 ~ 10^3", 1e3, KiB},
            {"2^30 ~ 10^9 (GiB vs GB)", 1e9, GiB},
            {"2^40 ~ 10^12 (TiB vs TB)", 1e12, TiB},
            {"1 M req/day ~ 12 QPS", 12, 1e6 / SECONDS_PER_DAY}};
}

}  // namespace estimation
