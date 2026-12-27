#pragma once
/// @file
/// An estimation drill: random back-of-the-envelope problems with worked answers, and a grader that
/// accepts what an interviewer accepts (the right order of magnitude, with stated units).
///
/// What it builds:
///   - SCENARIOS        six product shapes (feed, chat, photos, notifications, rides, URL shortener);
///                      chat derives reads from writes (each message is read by 1.2-5 recipients)
///   - make_problem()   a seeded random instance (DAU, actions per user, sizes, peak factor ...)
///   - solve()          the standard chain: DAU -> avg QPS -> peak QPS -> storage/year -> bandwidth
///                      -> cache -> servers, every step one multiplication
///   - grade()          ratio to the reference: within 2x "on target", within 10x "right order of
///                      magnitude", else "off"
///   - newsfeed()       the fixed numbers used by framework_visual.cpp and the README walkthrough
///                      (the same assumptions as ../interviews/05-news-feed.md)
///   - celebrity_threshold()  push/pull threshold = share of fan-out capacity x time window
///
/// Key idea: estimates exist to make a decision ("does it fit on one box?", "is it read-heavy?", "is
/// egress the bill?"). Round aggressively (1 day ~ 10^5 s is 16% off; nobody cares), keep units, and
/// say what decision each number drives.
///
/// estimation_drill.cpp prints problems or quizzes you; principal_check.cpp (section 5) checks it.

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace principal {

using namespace lab;

inline constexpr double SECONDS_PER_DAY = 86'400;

struct Range {
    double low, high;
};

/// A product shape. Every problem draws its users and their actions from these ranges.
struct Scenario {
    std::string name;
    Range dau;     ///< daily active users
    Range writes;  ///< per user per day
    /// Reads per user per day, drawn on their own. Empty if every read is a delivered write:
    std::optional<Range> reads = {};
    /// then this many reads per write. A chat message is read by its 1.2-5 recipients or devices.
    std::optional<Range> fanout = {};
    int write_bytes, read_bytes;  ///< stored per write, served per read
    double peak;                  ///< peak / average traffic
    int server_qps;               ///< what one server handles at the SLO
    std::string who = "DAU";
};
/// In alphabetical order; make_problem() draws one by its position.
// clang-format off
inline const std::vector<Scenario> SCENARIOS = {
    {.name = "chat", .dau = {20e6, 1e9}, .writes = {20, 80}, .fanout = Range{1.2, 5},
     .write_bytes = 200, .read_bytes = 200, .peak = 2.5, .server_qps = 5'000},
    {.name = "notifications", .dau = {50e6, 500e6}, .writes = {2, 10}, .reads = Range{1, 5},
     .write_bytes = 500, .read_bytes = 500, .peak = 5, .server_qps = 5'000},
    {.name = "photo sharing", .dau = {10e6, 300e6}, .writes = {0.1, 1}, .reads = Range{30, 150},
     .write_bytes = 2'000'000, .read_bytes = 200'000, .peak = 3, .server_qps = 1'000},
    {.name = "ride hailing", .dau = {5e5, 5e6}, .writes = {2'000, 9'000}, .reads = Range{20, 100},
     .write_bytes = 100, .read_bytes = 2'000, .peak = 3, .server_qps = 3'000, .who = "active drivers"},
    {.name = "social feed", .dau = {50e6, 500e6}, .writes = {0.2, 2}, .reads = Range{5, 30},
     .write_bytes = 1'000, .read_bytes = 20'000, .peak = 3, .server_qps = 2'000},
    {.name = "url shortener", .dau = {10e6, 200e6}, .writes = {0.01, 0.2}, .reads = Range{1, 10},
     .write_bytes = 500, .read_bytes = 500, .peak = 3, .server_qps = 10'000}};
// clang-format on

struct DrillProblem {
    std::string scenario, who;
    double dau, writes_per_user, reads_per_user;
    std::optional<double> recipients;  ///< of each write, if the scenario has a fanout
    int write_bytes, read_bytes;
    double peak_factor;
    int server_qps;
    int replication = 3;
    double target_util = 0.6;
    double hot_fraction = 0.2;  ///< share of a day's reads worth keeping in the cache
};

/// x rounded to `digits` significant digits (0.0234 -> 0.02), so that problems have round numbers.
inline double significant(double x, int digits) { return std::stod(f("{:.{}g}", x, digits)); }

inline DrillProblem make_problem(i64 seed) {
    Random rng(seed);
    const Scenario& s = rng.choice(SCENARIOS);
    // The number of users may differ by a factor of 50, so draw its logarithm: then 20M to 40M is as
    // likely as 200M to 400M.
    const double dau = significant(std::exp(rng.uniform(std::log(s.dau.low), std::log(s.dau.high))), 1);
    const double writes = significant(rng.uniform(s.writes.low, s.writes.high), 2);
    const Range per_user = s.fanout ? *s.fanout : *s.reads;
    const double drawn = significant(rng.uniform(per_user.low, per_user.high), 2);
    return {.scenario = s.name,
            .who = s.who,
            .dau = dau,
            .writes_per_user = writes,
            .reads_per_user = s.fanout ? writes * drawn : drawn,
            .recipients = s.fanout ? std::optional(drawn) : std::nullopt,
            .write_bytes = s.write_bytes,
            .read_bytes = s.read_bytes,
            .peak_factor = s.peak,
            .server_qps = s.server_qps};
}

struct Estimate {
    double write_qps, read_qps, peak_qps, storage_tb_year, egress_gbps, cache_gb;
    int servers;
    double read_write_ratio;
};
/// The estimation chain, one line per step.
inline Estimate solve(const DrillProblem& p) {
    const double writes_per_day = p.dau * p.writes_per_user;
    const double reads_per_day = p.dau * p.reads_per_user;
    Estimate e;
    e.write_qps = writes_per_day / SECONDS_PER_DAY;
    e.read_qps = reads_per_day / SECONDS_PER_DAY;
    e.peak_qps = (e.write_qps + e.read_qps) * p.peak_factor;
    e.storage_tb_year = writes_per_day * p.write_bytes * 365 * p.replication / 1e12;
    e.egress_gbps = e.read_qps * p.read_bytes * 8 / 1e9;  // 8 bits per byte
    e.cache_gb = reads_per_day * p.read_bytes * p.hot_fraction / 1e9;
    e.servers = static_cast<int>(std::ceil(e.peak_qps / (p.server_qps * p.target_util)));
    e.read_write_ratio = e.read_qps / e.write_qps;
    return e;
}

/// How far off is an answer, in either direction? 200 and 50 are both "2x" away from 100.
inline std::string grade(double answer, double reference) {
    if (answer <= 0 || reference <= 0) return "off";
    const double ratio = std::max(answer / reference, reference / answer);
    return ratio <= 2 ? "on target" : ratio <= 10 ? "right order of magnitude" : "off";
}

// ---------------------------------------------------------------- the worked interview: a news feed

struct NewsFeed {
    double dau, posts_day, loads_day;
    double post_qps, post_qps_peak, load_qps, load_qps_peak, fanout_qps, fanout_qps_peak;
    double timeline_gb, timeline_gb_two_copies, post_tb_year, read_write;
    int avg_followers;
};
/// Fixed numbers for the worked interview: the same assumptions as ../interviews/05-news-feed.md (500M
/// DAU, 10 loads and 0.4 posts per user per day, 200 followers on average, peak 3x, 16 B timeline
/// entries, ~300 B post rows).
inline NewsFeed newsfeed() {
    const double posts_per_user = 0.4, loads_per_user = 10, peak = 3;
    const int timeline_ids = 800, entry_bytes = 16, post_bytes = 300;  // an entry is (post_id, author_id)
    NewsFeed n;
    n.dau = 500e6;
    n.avg_followers = 200;
    n.posts_day = n.dau * posts_per_user;
    n.loads_day = n.dau * loads_per_user;
    n.post_qps = n.posts_day / SECONDS_PER_DAY;
    n.load_qps = n.loads_day / SECONDS_PER_DAY;
    n.fanout_qps = n.post_qps * n.avg_followers;
    n.post_qps_peak = n.post_qps * peak;
    n.load_qps_peak = n.load_qps * peak;
    n.fanout_qps_peak = n.fanout_qps * peak;
    n.timeline_gb = n.dau * timeline_ids * entry_bytes / 1e9;
    n.timeline_gb_two_copies = n.timeline_gb * 2;
    n.post_tb_year = n.posts_day * post_bytes * 365 * 3 / 1e12;
    n.read_write = n.loads_day / n.posts_day;
    return n;
}

/// Largest follower count one post may push to: it may use `share` of the fleet's fan-out capacity
/// for `window_s` seconds. The threshold is linear in the budget you choose.
inline double celebrity_threshold(double capacity_per_s, double share, double window_s) {
    return capacity_per_s * share * window_s;
}

}  // namespace principal
