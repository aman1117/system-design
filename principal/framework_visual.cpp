/// A step-by-step terminal walkthrough of the 45-minute framework on one problem: "Design a news
/// feed". Each phase shows the clock, what you say, what you draw, the probe you get, and the signal
/// you just earned (or lost).
///
/// Key idea: the framework is a clock, not a checklist. Each phase has a budget and an exit condition
/// ("we agreed on scope", "the numbers say read-heavy 25:1", "a post and a feed load both work end to
/// end"). When the exit condition is met you move on, out loud.
///
///     ./run principal/framework_visual               press Enter between phases
///     ./run principal/framework_visual --no-pause
#include "common/args.hpp"
#include "common/term.hpp"
#include "principal/estimation_drill.hpp"
#include "principal/mock_interview.hpp"

using namespace principal;

const int WIDTH = 84;
using Lines = std::vector<std::string>;

/// "[=====####      ]  5- 9 min": time spent, this phase, time left, one character per minute.
std::string clock_line(const Slot& s) {
    return f("[{}{}{}] {:2d}-{:2d} min", repeat("=", s.start), repeat("#", s.stop - s.start), repeat(" ", 45 - s.stop),
             s.start, s.stop);
}

void box(const std::string& title, const Lines& lines) {
    const std::string edge = repeat("─", WIDTH - 2);
    print("┌{}┐", edge);
    print("│ {} │", ljust(title, WIDTH - 4));
    print("├{}┤", edge);
    for (const std::string& line : lines) print("│ {} │", ljust(line, WIDTH - 4));
    print("└{}┘", edge);
}

/// What to say, draw and expect in every phase, with the numbers computed by newsfeed().
Dict<std::string, Lines> phase_lines(const NewsFeed& n) {
    const double threshold = celebrity_threshold(n.fanout_qps_peak, 0.10, 5);
    return {{"Clarify & scope",
             {"SAY  Users follow others; the feed shows their posts, newest-ranked first.",
              "     In scope: post, follow, load feed, pagination. Out: ads, DMs, search.",
              "     Scale? 500M DAU, avg 200 followees. Latency? feed p99 < 300 ms.",
              "     Freshness? a post appears in followers' feeds within ~5 s is fine.",
              "DRAW (nothing yet - a short list of requirements on the board)",
              "PROBE 'What would you cut?' -> ranking ML: chronological + simple score first.",
              "SIGNAL scope: you made the problem smaller *on purpose* and said why."}},
            {"Estimate & SLOs",
             {f("SAY  Posts: 500M x 0.4/day = {:.0f}M/day = {:,.0f}/s avg, ~{:,.0f}/s peak (x3).", n.posts_day / 1e6,
                n.post_qps, n.post_qps_peak),
              f("     Feed loads: 500M x 10 = {:.0f}B/day = {:,.0f}/s avg, ~{:,.0f}/s peak.", n.loads_day / 1e9,
                n.load_qps, n.load_qps_peak),
              f("     Read:write = {:.0f}:1. Fan-out on write = {:,.0f} x {} = {:,.0f}/s.", n.read_write, n.post_qps,
                n.avg_followers, n.fanout_qps),
              f("     Timelines: 500M x 800 x 16 B = {:,.0f} GB ({:,.0f} GB for 2 copies).", n.timeline_gb,
                n.timeline_gb_two_copies),
              "DECISION reads dominate and fit in RAM across ~130 cache nodes:",
              "     precompute feeds (fan-out on write) is affordable - except celebrities.",
              "SIGNAL every number drove a decision; none were decoration."}},
            {"API & data model",
             {"SAY  POST /posts {text, media_ids, idempotency_key} -> post_id",
              "     GET  /feed?cursor=..&limit=20  -> [post], next_cursor", "     POST /follow {followee_id}",
              "DATA posts(post_id PK, author_id, created_at, body)   shard: author_id",
              "     follows(follower_id, followee_id)   two tables, both directions",
              "     timeline cache: user_id -> [(post_id, author_id) ...] (newest 800)",
              "PROBE 'How does the client retry POST /posts?' -> idempotency key, dedup 24h.",
              "SIGNAL access patterns first, then keys; cursor not offset pagination."}},
            {"High-level design",
             {"DRAW", "  client ─> LB ─> post svc ─> posts DB ──┐",
              "                      │                  └─> CDC/queue ─> fan-out workers",
              "                      │                                       │",
              "  client ─> LB ─> feed svc <── timeline cache <───────────────┘",
              "                      └──> post cache / posts DB (hydrate ids -> posts)",
              "SAY  Walk a post: write DB, emit event, workers push id into followers' lists.",
              "     Walk a load: read id list, hydrate 20 posts from the post cache, rank.",
              "SIGNAL a design that works end to end before any optimization."}},
            {"Deep dives",
             {f("1 FAN-OUT: push below ~{:.0f}k followers (10% of the fleet for the", threshold / 1e3),
              "  5 s freshness SLO); PULL above, merged at read time. The budget sets the line.",
              f("  One 100M-follower post pushed = {:.0f} s of the whole fleet.", 100e6 / n.fanout_qps_peak),
              "2 HOT KEYS: a celebrity's post is read by millions -> replicate the post",
              "  object in the cache (or a small in-process cache) instead of one shard.",
              "3 FAILURE: fan-out lag is the SLI. If the queue backs up, feeds go stale,",
              "  not down; shed fan-out to inactive users first (they won't notice).",
              "TRADE-OFF push gives ~5 ms reads at the cost of write amplification x200;",
              "  we accept because reads are 25x writes; revisit if avg followers > 1k.",
              "SIGNAL you chose the hard part yourself and quantified both sides."}},
            {"Wrap-up: failures & evolution",
             {"SAY  Top risk: the fan-out queue during a viral event -> alert on lag p99.",
              "     SLOs: feed load p99 < 300 ms, 99.95%; post visible to followers < 5 s.",
              "     Cost: the posts DB and timeline cache dominate; skip inactive users",
              "     (no feed built for someone who hasn't logged in for 30 days).",
              "     At 10x: shard the fan-out by follower id; ranking as a separate service.",
              "SIGNAL you ended with operations, cost and evolution - unprompted."}}};
}

int main(int argc, char** argv) {
    Args args(argc, argv, "The 45-minute framework, phase by phase, on a news feed.");
    if (args.flag("--no-pause", "do not wait for Enter between phases")) no_pause();
    args.done();

    const Dict<std::string, Lines> lines = phase_lines(newsfeed());
    print("The 45-minute framework, phase by phase: Design a news feed\n");
    for (const Slot& s : schedule(45)) {
        print("{}", clock_line(s));
        box(s.phase, lines.at(s.phase));
        print();
        pause("  [Enter] ");
    }
    print("Budget check: 5 + 4 + 6 + 10 + 15 + 5 = 45 minutes; one third is deep dives.");
}
