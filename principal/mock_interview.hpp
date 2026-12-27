#pragma once
/// @file
/// A mock system-design interview: a random problem, time-boxed phases, the interviewer's likely
/// probes, and a self-grading rubric that maps your scores to a level (senior / staff / principal).
///
/// What it builds:
///   - PROBLEMS        the 43 interview design docs in ../interviews/ (file name, title, the 2-3
///                     genuinely hard parts an interviewer will push you into)
///   - SCHEDULE        the week of the root README's study plan in which each problem is studied, so
///                     that a mock can draw only from what you have reached
///   - PHASES          the time-boxed framework (minutes, goal, what to say, the trap)
///   - PROBES          what interviewers ask in each phase; three are drawn per mock
///   - FOLLOW_UPS      the 100 most common follow-up questions in 10 themes
///   - SIGNALS/LEVELS  the rubric: 7 signals scored 1-4, and the bar per level (senior and staff may
///                     trade one point on ONE signal for total, for staff never on technical depth or
///                     drive; principal needs 4 on scope and trade-offs, nothing below 3, and two
///                     more signals at 4)
///   - level_from_scores()  the highest level whose bar you clear (monotone: a better score can never
///                     lower your level; the check proves it over all 4^7 score vectors)
///   - DEEP_DIVE       the 45-minute past-project deep dive round: phases, budgets, probes (pair it
///                     with templates/project_deep_dive.md)
///
/// Key idea: practise the *clock*, not just the content. Most failed design interviews are not wrong,
/// they are unfinished: 25 minutes on requirements and an API, no deep dive, no failure modes. A mock
/// with phase budgets makes the time visible.
///
/// mock_interview.cpp runs the mock; principal_check.cpp (section 4) checks the data and the rubric.

#include <algorithm>
#include <filesystem>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/dict.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace principal {

using namespace lab;

// ---------------------------------------------------------------- the 43 problems and when to study them

struct DesignProblem {
    std::string file;  ///< in ../interviews/
    std::string title;
    std::vector<std::string> hard_parts;  ///< worth a deep dive
    int number() const { return std::stoi(file.substr(0, 2)); }
};
// clang-format off
inline const std::vector<DesignProblem> PROBLEMS = {
    {"01-url-shortener.md", "URL shortener",
     {"ID generation without coordination", "hot keys and cache sizing", "custom aliases"}},
    {"02-rate-limiter.md", "Distributed rate limiter",
     {"algorithm choice and burst semantics", "global vs local counters", "fail open or closed"}},
    {"03-key-value-store.md", "Distributed key-value store",
     {"partitioning and rebalancing", "quorum tuning and conflict resolution", "anti-entropy and hinted handoff"}},
    {"04-unique-id-generator.md", "Unique ID generator",
     {"clock skew and monotonicity", "bit layout and lifetime", "worker-ID assignment"}},
    {"05-news-feed.md", "News feed",
     {"fan-out on write vs read and celebrities", "timeline cache sizing", "ranking latency"}},
    {"06-chat-system.md", "Chat system",
     {"connection servers and presence", "per-conversation ordering", "offline delivery"}},
    {"07-notification-system.md", "Notification system",
     {"exactly-once vs dedup keys", "provider rate limits and retries", "user preferences"}},
    {"08-typeahead.md", "Typeahead / autocomplete",
     {"top-k trie vs precomputed prefixes", "freshness pipeline", "p99 under 50 ms"}},
    {"09-web-crawler.md", "Web crawler",
     {"politeness and the frontier", "URL dedup at billions", "traps and freshness"}},
    {"10-video-streaming.md", "Video streaming",
     {"transcoding pipeline", "CDN economics and egress", "adaptive bitrate"}},
    {"11-file-sync.md", "File sync (Dropbox)",
     {"chunking and dedup", "conflict handling", "metadata consistency"}},
    {"12-ride-hailing.md", "Ride hailing",
     {"geo index under constant updates", "matching and dispatch", "surge and consistency"}},
    {"13-proximity-service.md", "Proximity service",
     {"geohash vs quadtree vs S2", "read-heavy caching", "updates to business data"}},
    {"14-ticket-booking.md", "Ticket booking",
     {"no double booking under contention", "flash-sale queueing", "holds and expiry"}},
    {"15-distributed-message-queue.md", "Distributed message queue",
     {"log replication and ISR", "consumer groups and rebalancing", "delivery semantics"}},
    {"16-metrics-monitoring.md", "Metrics and monitoring",
     {"time-series storage and compression", "cardinality explosions", "alert evaluation"}},
    {"17-payment-system.md", "Payment system",
     {"idempotency end to end", "double-entry ledger", "reconciliation with providers"}},
    {"18-ad-click-aggregator.md", "Ad click aggregator",
     {"exactly-once counting", "late events and watermarks", "fraud and dedup"}},
    {"19-job-scheduler.md", "Distributed job scheduler",
     {"at-least-once with leases", "time-wheel vs DB polling", "fairness and priorities"}},
    {"20-collaborative-editor.md", "Collaborative editor",
     {"OT vs CRDT", "presence and cursors", "history and snapshots"}},
    {"21-leaderboard.md", "Real-time leaderboard",
     {"sorted sets vs sharded counters", "rank queries at scale", "ties and resets"}},
    {"22-search-engine.md", "Search engine",
     {"inverted index sharding", "ranking and freshness", "query fan-out tail latency"}},
    {"23-stock-exchange.md", "Stock exchange",
     {"single-threaded matching determinism", "sequencer and replay", "microsecond latency"}},
    {"24-llm-serving-platform.md", "LLM serving platform",
     {"GPU scheduling and batching", "KV-cache memory", "multi-tenant fairness and cost"}},
    {"25-distributed-cache.md", "Distributed cache",
     {"consistent hashing and hot keys", "invalidation and stampedes", "replication vs cost"}},
    {"26-hotel-reservation.md", "Hotel reservation",
     {"inventory concurrency", "overbooking policy", "search vs booking consistency"}},
    {"27-instagram.md", "Instagram",
     {"media pipeline and storage tiers", "feed generation", "CDN cost"}},
    {"28-ci-cd-platform.md", "CI/CD platform",
     {"job scheduling and isolation", "artifact and cache storage", "secrets and supply chain"}},
    {"29-recommendation-system.md", "Recommendation system",
     {"candidate generation and ANN", "feature store skew", "feedback loops and exploration"}},
    {"30-experimentation-platform.md", "Experimentation platform",
     {"assignment and exposure logging", "variance and peeking", "metric pipeline at scale"}},
    {"31-ml-training-platform.md", "ML training platform",
     {"gang scheduling and topology", "checkpoint interval vs failures", "stragglers and goodput"}},
    {"32-video-conferencing.md", "Video conferencing",
     {"SFU vs MCU bandwidth", "simulcast and congestion control", "cascading across regions"}},
    {"33-vector-search-rag.md", "Vector search / RAG retrieval",
     {"ANN index memory and recall", "filtered and hybrid search", "re-embedding on model change"}},
    {"34-lakehouse.md", "Lakehouse data platform",
     {"optimistic commits on object storage", "small files and compaction", "shuffle and joins"}},
    {"35-logging-platform.md", "Logging platform",
     {"indexing cost: full-text vs labels", "tiered retention", "multi-tenant noisy neighbours"}},
    {"36-feature-flags.md", "Feature flags and config",
     {"consistent bucketing", "propagation and last-known-good", "config-push blast radius"}},
    {"37-ad-serving.md", "Ad serving",
     {"targeting index and auction", "budget pacing", "pCTR in the request path"}},
    {"38-fraud-detection.md", "Real-time fraud and risk scoring",
     {"point-in-time online features", "100 ms decision budget", "label delay and adversarial drift"}},
    {"39-llm-gateway.md", "LLM gateway and agent platform",
     {"multi-provider routing and fallback", "token quotas and semantic caching", "tool sandboxing"}},
    {"40-content-moderation.md", "Content moderation",
     {"ML plus human review queues", "prioritization and SLAs", "appeals and policy versioning"}},
    {"41-maps-navigation.md", "Maps and navigation",
     {"road graph and contraction hierarchies", "live-traffic ETA", "tile serving"}},
    {"42-object-storage.md", "Object storage (S3)",
     {"metadata at scale", "erasure coding and durability", "strong consistency"}},
    {"43-cluster-scheduler.md", "Cluster scheduler (Borg/Kubernetes)",
     {"bin packing and preemption", "quotas and fairness", "scheduler throughput"}},
};

/// Week of the root README's study plan -> problem numbers studied that week (each exactly once).
inline const std::map<int, std::vector<int>> SCHEDULE = {
    {7, {1}}, {8, {25}}, {9, {3, 4}}, {10, {5, 6}}, {11, {15}}, {12, {2, 7}}, {13, {16, 19}}, {14, {24, 21}},
    {15, {18, 30}}, {16, {8, 13}}, {17, {10, 11}}, {18, {14, 17}}, {19, {20, 26}}, {20, {12, 22, 29, 9}},
    {21, {27, 28, 36, 23}}, {22, {31, 33, 34, 35}}, {23, {37, 38, 39, 40}}, {24, {41, 42, 43, 32}}};
// clang-format on

/// Two digits and then `next`: "03 key-value store", "03-key-value-store.md".
inline bool is_numbered(const std::string& s, char next) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    return s.size() > 2 && digit(s[0]) && digit(s[1]) && s[2] == next;
}

/// The same schedule, read from the plan table of the root README. Its rows look like
/// "| 9 | `consensus` | 03 key-value store, 04 unique IDs |"; the check compares the two.
inline std::map<int, std::vector<int>> schedule_in_readme() {
    std::map<int, std::vector<int>> plan;
    bool in_plan = false;
    for (const std::string& line : split_lines(read_file(repo_path("README.md")))) {
        in_plan = line.starts_with("| Week | Module |") || (in_plan && line.starts_with("|"));
        const std::vector<std::string> cells = split(line, "|");  // the first and the last one are empty
        if (!in_plan || cells.size() < 5) continue;
        for (const std::string& item : split(cells[3], ",")) {
            const std::string problem = strip(item);
            if (is_numbered(problem, ' ')) plan[std::stoi(cells[1])].push_back(std::stoi(problem));
        }
    }
    return plan;
}

/// Numbered design docs that exist in ../interviews/ (none if the folder is missing), sorted.
inline std::vector<std::string> interview_problems_present() {
    std::vector<std::string> files;
    if (!std::filesystem::is_directory(repo_path("interviews"))) return files;
    for (const auto& entry : std::filesystem::directory_iterator(repo_path("interviews"))) {
        const std::string name = entry.path().filename().string();
        if (is_numbered(name, '-') && name.ends_with(".md")) files.push_back(name);
    }
    std::sort(files.begin(), files.end());
    return files;
}

/// What a mock may draw from. Nothing set: all problems. Both upto_week and studied: the union.
struct Pool {
    int number = 0;                 ///< exactly this problem, whatever the other two say
    int upto_week = 0;              ///< problems scheduled in weeks <= upto_week
    std::vector<int> studied = {};  ///< these problem numbers
};

inline std::vector<DesignProblem> eligible_problems(const Pool& pool = {}) {
    if (!pool.upto_week && pool.studied.empty()) return PROBLEMS;
    std::set<int> numbers(pool.studied.begin(), pool.studied.end());
    for (const auto& [week, problems] : SCHEDULE)
        if (pool.upto_week && week <= pool.upto_week) numbers.insert(problems.begin(), problems.end());
    std::vector<DesignProblem> out;
    for (const DesignProblem& p : PROBLEMS)
        if (numbers.count(p.number())) out.push_back(p);
    return out;
}

/// Throws std::invalid_argument if the number does not exist or the pool is empty.
inline DesignProblem pick_problem(i64 seed, const Pool& pool = {}) {
    const int n = static_cast<int>(PROBLEMS.size());
    if (pool.number < 0 || pool.number > n)
        throw std::invalid_argument(f("--problem must be 1..{} (or omitted), got {}", n, pool.number));
    if (pool.number) return PROBLEMS[pool.number - 1];
    const std::vector<DesignProblem> problems = eligible_problems(pool);
    if (problems.empty())
        throw std::invalid_argument(f("no problem is scheduled in weeks <= {} (the plan starts designs in week {})",
                                      pool.upto_week, SCHEDULE.begin()->first));
    return Random(seed).choice(problems);
}

// ---------------------------------------------------------------- the clock: phases, probes, follow-ups

struct Phase {
    std::string name;
    int minutes_45, minutes_60;  ///< budget in a 45- and in a 60-minute interview
    std::string goal, say, trap;
};
// clang-format off
inline const std::vector<Phase> PHASES = {
    {"Clarify & scope", 5, 7,
     "agree on the 3-4 core features, users, scale and what is out of scope",
     "\"Before I design, let me pin down who uses this, the top three features, and the numbers that will drive the "
     "design.\"",
     "asking 15 questions; or none, and solving a different problem"},
    {"Estimate & SLOs", 4, 5,
     "QPS avg/peak, storage, bandwidth; the latency/availability/durability targets",
     "for a news feed: \"Peak reads are ~174k/s and writes ~7k/s, so this is read-heavy by 25:1; that says cache and "
     "precompute.\"",
     "estimating numbers you never use again"},
    {"API & data model", 6, 8,
     "the 3-5 calls that matter, the core entities, keys and access patterns",
     "for a news feed: \"The access pattern 'latest 50 posts for a user' decides the partition key.\"",
     "designing 20 endpoints; picking a database before stating access patterns"},
    {"High-level design", 10, 12,
     "a working end-to-end design for the core flows; walk one request through it",
     "\"Let me walk a write and then a read through the boxes, so we know it works before we make it fast.\"",
     "boxes without data flow; premature microservices"},
    {"Deep dives", 15, 20,
     "2-3 of the genuinely hard parts, with options, numbers and a choice",
     "\"The hard part is X. Options are A, B, C. A gives us ... at the cost of ...; I pick A because ...; I'd "
     "revisit if ...\"",
     "deep-diving the easy part (load balancers) and skipping the hard one"},
    {"Wrap-up: failures & evolution", 5, 8,
     "failure modes, observability, cost, what changes at 10x, what you'd do next",
     "\"If I had another week: the top risk is ..., the first metric I'd alert on is ..., and at 10x the first thing "
     "to break is ...\"",
     "running out of time before ever mentioning failure"},
};

/// What interviewers ask, by phase.
inline const Dict<std::string, std::vector<std::string>> PROBES = {
    {"Clarify & scope",
     {"What would you cut if you had half the time?", "Who is the customer, and what is their worst day?",
      "Is this read-heavy or write-heavy? How do you know?"}},
    {"Estimate & SLOs",
     {"What is the peak-to-average ratio, and why that number?", "Does it fit on one machine? Show me.",
      "What availability do you need, and what does it cost to add a nine?"}},
    {"API & data model",
     {"How do clients retry this call safely?", "What is your partition key and what is its hot-key risk?",
      "Why that database and not the obvious alternative?"}},
    {"High-level design",
     {"Walk me through exactly what happens on a write.", "Where is the single point of failure?",
      "Which of these components is stateful?"}},
    {"Deep dives",
     {"What happens when this component is slow rather than down?",
      "How do you guarantee no duplicates / no lost updates here?", "What breaks first at 10x, and what is your fix?",
      "What would you do differently with a team of five instead of fifty?"}},
    {"Wrap-up: failures & evolution",
     {"How would you know this is broken before users tell you?", "What does this cost per month, roughly?",
      "How would you migrate the existing system to this?"}},
};

/// The 100 most common follow-up questions, grouped by theme (10 x 10). Each mock draws two at random
/// for the wrap-up.
inline const Dict<std::string, std::vector<std::string>> FOLLOW_UPS = {
    {"Scale & bottlenecks",
     {"What breaks first at 10x traffic, and what is the fix?",
      "What breaks at 100x - is it the same component?",
      "Where is the hot key or hot partition, and how do you spread it?",
      "Does this fit on one machine? Prove it with numbers.",
      "How do you handle a 10x spike in five minutes (a viral event)?",
      "Which component is stateful, and how does it scale?",
      "How many shards, and how do you add more without downtime?",
      "What is the fan-out per request, and how does tail latency grow with it?",
      "How do you scale the write path vs the read path independently?",
      "What is the peak-to-average ratio, and how did you size for it?"}},
    {"Data & storage",
     {"Why this database and not the obvious alternative?",
      "What is the partition key, and what query becomes expensive because of it?",
      "Which secondary indexes do you need, and what do they cost on writes?",
      "How does the schema evolve without downtime?",
      "How much data in three years, and where does old data go?",
      "How do you delete a user's data everywhere (GDPR)?",
      "How do you back up and restore, and how long does a restore take?",
      "Normalized or denormalized - and who keeps the copies in sync?",
      "SQL or NoSQL here, and what would make you switch?",
      "How do you run analytics without hurting the OLTP database?"}},
    {"Consistency & correctness",
     {"What consistency does each read path need?",
      "How do retries avoid double-applying a write?",
      "What happens when two users update the same thing at once?",
      "How do you guarantee no double booking / double charge?",
      "What happens if the process crashes between the DB write and the publish?",
      "Exactly-once: is it real here, or effectively-once via idempotency?",
      "How do you order events per key, and what if they arrive out of order?",
      "Where do you rely on clocks, and what if they are skewed?",
      "How do you reconcile with an external system of record?",
      "What invariant would you check continuously in production?"}},
    {"Caching",
     {"What is the hit rate you need, and how did you size the cache?",
      "How do you invalidate, and what is the staleness bound?",
      "What happens on a cold start or when the cache cluster restarts?",
      "How do you prevent a thundering herd on a popular key?",
      "Cache-aside, write-through or write-back here - and why?",
      "Where else could you cache: client, CDN, in-process?",
      "What if the cache is up but slow?",
      "How do you cache personalized content?",
      "What is the cost of the cache vs the database load it saves?",
      "Can a cache bug cause a correctness bug here? Where?"}},
    {"Reliability & failure",
     {"What happens when this dependency is slow rather than down?",
      "What are your timeouts and retry budgets, and why those values?",
      "How do you shed load when overloaded, and who gets dropped first?",
      "What is the blast radius of a bad deploy or bad config?",
      "How do you degrade gracefully - what still works when X is down?",
      "What is your availability target, and what does each extra nine cost?",
      "How do you survive the loss of a zone? Of a region?",
      "What is the single point of failure, including humans and tools?",
      "How do you prevent retry storms and cascading failures?",
      "How do you test failure (game days, chaos, fault injection)?"}},
    {"Async, messaging & streams",
     {"Why a queue here - what does it decouple and what does it cost?",
      "At-least-once or at-most-once delivery, and how do consumers dedup?",
      "What happens when consumers fall behind - how far, and then what?",
      "How do you handle poison messages?",
      "How do you replay events after a bug?",
      "How do you handle late or out-of-order events in aggregates?",
      "Push or pull to the client, and why?",
      "How do you keep the outbox / CDC pipeline from losing events?",
      "How do you partition the topic, and what limits parallelism?",
      "Orchestration or choreography for this multi-step workflow?"}},
    {"Multi-region & disaster recovery",
     {"Active-passive or active-active, and why?",
      "What are the RPO and RTO, and how do you meet them?",
      "How do you resolve conflicting writes across regions?",
      "How do users get routed to a region, and what happens on failover?",
      "How do you handle data residency requirements?",
      "What is the cross-region replication lag and who sees it?",
      "How do you fail back after a regional outage?",
      "What is the cost of a second region, and is it justified?",
      "Which data must be global and which can be regional?",
      "How do you test a regional failover without an outage?"}},
    {"Security, privacy & abuse",
     {"How do you authenticate and authorize each call?",
      "How do you stop scraping, spam and enumeration?",
      "Where is PII, and how is it protected and minimized?",
      "How do you rate-limit per user, per key and globally?",
      "How do you manage secrets and rotate keys?",
      "What would an attacker target first in this design?",
      "How do you audit who accessed what?",
      "How do you handle a compromised API key or account?",
      "What is encrypted, where, and who holds the keys?",
      "How do you make abuse expensive without hurting real users?"}},
    {"Observability & operations",
     {"What are the SLIs and SLOs?",
      "What would you alert on, and what would you only dashboard?",
      "How would you know this is broken before users tell you?",
      "How do you debug a single slow request across services?",
      "How do you roll out a change safely (canary, flags, rollback)?",
      "What is in the runbook for the top failure mode?",
      "How do you capacity-plan this, and how often?",
      "What metrics show the cache / queue / DB is healthy?",
      "Who is on call, and what would page them?",
      "How do you detect data corruption, not just downtime?"}},
    {"Cost, org & evolution",
     {"What does this cost per month, roughly, and what is the biggest line item?",
      "Which lever cuts the bill most?",
      "Build or buy for this component?",
      "How would you migrate the existing system to this design?",
      "What would you do differently with a team of five? Of fifty?",
      "How do team boundaries map to service boundaries here?",
      "Which decisions here are one-way doors?",
      "What would you build first, and what would you defer?",
      "How does this design age over three years?",
      "What would make you revisit the core decision?"}},
};
// clang-format on

struct Slot {
    std::string phase;
    int start, stop;  ///< minutes since the interview began
};
/// When each phase starts and ends in a 45- or 60-minute interview.
inline std::vector<Slot> schedule(int minutes) {
    std::vector<Slot> slots;
    int t = 0;
    for (const Phase& p : PHASES) {
        const int budget = minutes == 45 ? p.minutes_45 : p.minutes_60;
        slots.push_back({p.name, t, t + budget});
        t += budget;
    }
    return slots;
}

struct Probe {
    std::string phase, question;
    bool operator==(const Probe&) const = default;
};
inline std::vector<Probe> draw_probes(i64 seed, int k = 3) {
    std::vector<Probe> all;
    for (const auto& [phase, questions] : PROBES)
        for (const std::string& q : questions) all.push_back({phase, q});
    return Random(seed * 7919 + 1).sample(all, k);
}
inline std::vector<std::string> draw_followups(i64 seed, int k = 2) {
    std::vector<std::string> all;
    for (const auto& [theme, questions] : FOLLOW_UPS) all.insert(all.end(), questions.begin(), questions.end());
    return Random(seed * 104729 + 3).sample(all, k);
}

// ---------------------------------------------------------------- the rubric

inline const std::vector<std::string> SIGNALS = {
    "Scope & requirements",           "Handling ambiguity", "Trade-offs", "Technical depth", "Communication",
    "Drive / ownership of the clock", "Operability & cost"};
inline const std::vector<std::string> ANCHORS = {"1 = missed or needed rescue", "2 = adequate with prompting",
                                                 "3 = solid without prompting",
                                                 "4 = insightful: changed the problem's framing"};

/// What a level asks for. A rubric, not a law of nature.
struct Level {
    std::string name;
    std::vector<int> bar;               ///< minimum expected score (1-4) for each of the SIGNALS
    int slack;                          ///< how far below its bar a signal may be, if the total makes up for it
    std::vector<std::string> no_slack;  ///< signals that may never be below their bar
    int extra_fours;                    ///< signals that must be at 4 beyond those whose bar is 4
};
inline constexpr int MAX_SLACKED = 1;  // signals that may be below their bar at once
/// Senior and staff may be one point below the bar on at most one signal if the total makes up for it.
/// Staff never gets that slack on technical depth or drive: the staff bar is "nothing needs rescue",
/// and depth and running the clock are what staff interviewers will not trade. Principal has no slack:
/// scope and trade-offs at 4, nothing below 3, and two more signals (any of them) at 4. Nobody reframes
/// all seven; two reframings plus a 4 on scope and trade-offs is what principal interviewers write up.
inline const std::vector<Level> LEVELS = {
    {"senior", {3, 2, 2, 3, 3, 2, 2}, 1, {}, 0},
    {"staff", {3, 3, 3, 3, 3, 3, 3}, 1, {"Technical depth", "Drive / ownership of the clock"}, 0},
    {"principal", {4, 3, 4, 3, 3, 3, 3}, 0, SIGNALS, 2}};

inline int sum_of(const std::vector<int>& scores) { return std::accumulate(scores.begin(), scores.end(), 0); }

/// At most MAX_SLACKED signals below the bar, each by at most the level's slack and none of them in
/// no_slack; the total at least the bar's total plus the extra 4s; and at least `extra_fours` signals
/// at 4 beyond those the bar already requires at 4.
inline bool clears(const std::vector<int>& scores, const Level& level) {
    int below = 0, fours = 0;
    for (std::size_t i = 0; i < SIGNALS.size(); ++i) {
        const int missing = level.bar[i] - scores[i];
        const bool strict = std::count(level.no_slack.begin(), level.no_slack.end(), SIGNALS[i]) > 0;
        if (missing > 0 && (strict || missing > level.slack || ++below > MAX_SLACKED)) return false;
        fours += level.bar[i] < 4 && scores[i] >= 4;
    }
    return fours >= level.extra_fours && sum_of(scores) >= sum_of(level.bar) + level.extra_fours;
}

/// Position in LEVELS of the highest level whose bar you clear, or -1 if you clear none.
inline int level_rank(const std::vector<int>& scores) {
    int best = -1;
    for (std::size_t i = 0; i < LEVELS.size(); ++i)
        if (clears(scores, LEVELS[i])) best = static_cast<int>(i);
    return best;
}
inline std::string level_from_scores(const std::vector<int>& scores) {
    const int rank = level_rank(scores);
    return rank < 0 ? "below senior" : LEVELS[rank].name;
}

/// A score vector that meets a level: the bar, with the extra 4s on the last signals whose bar is
/// below 4 (for principal: drive and operability & cost).
inline std::vector<int> bar_example(const Level& level) {
    std::vector<int> scores = level.bar;
    int need = level.extra_fours;
    for (std::size_t i = scores.size(); i-- > 0 && need > 0;)
        if (scores[i] < 4) scores[i] = 4, --need;
    return scores;
}

// ---------------------------------------------------------------- the past-project deep dive (staff+ loops)

struct DeepDivePhase {
    std::string name;
    int minutes;                      ///< in a 45-minute round
    std::string leave_behind;         ///< what the interviewer must have when the phase ends
    std::vector<std::string> probes;  ///< what interviewers ask; see templates/project_deep_dive.md
};
// clang-format off
inline const std::vector<DeepDivePhase> DEEP_DIVE = {
    {"Pick and frame", 3, "one sentence: the system, your role, why it was hard",
     {"Why this project and not another one?", "What was your role, exactly, and who else?"}},
    {"Context in numbers", 5, "scale, SLOs, team size, deadline, what was broken (numbers)",
     {"What were the numbers before you started?", "Who were the users and what did they need?",
      "What would have happened if nobody did this?"}},
    {"Architecture and your part", 8, "a diagram; which boxes you designed or changed",
     {"Draw it. Which part did you personally design?", "Where is the state, and who owns it?",
      "What did the system look like before?"}},
    {"The hard decision", 10, "options, the trade-off sentence, the one-way doors",
     {"What alternatives did you reject, and why?", "Who disagreed, and how was it resolved?",
      "What would have made you choose differently?", "Which decision was hardest to reverse?"}},
    {"Execution and failure", 8, "migration/rollout, what went wrong, how you found out",
     {"How did you roll it out without downtime?", "What broke in production? How did you detect it?",
      "What did you cut to hit the date?"}},
    {"Impact in numbers", 6, "before/after metrics, cost, adoption; your share of the credit",
     {"How do you know it worked? Show me the metric.", "What did it cost, and was it worth it?",
      "What happened to the system a year later?"}},
    {"Reflection", 5, "what you would change, what you learned, what it taught the org",
     {"What would you do differently today?", "What would you not build again?",
      "If the scale were 10x, what changes first?"}},
};
// clang-format on

inline std::vector<Slot> deep_dive_schedule() {
    std::vector<Slot> slots;
    int t = 0;
    for (const DeepDivePhase& p : DEEP_DIVE) {
        slots.push_back({p.name, t, t + p.minutes});
        t += p.minutes;
    }
    return slots;
}

/// One question per phase: what the interviewer will interrupt you with.
inline std::vector<std::string> draw_deep_dive_probes(i64 seed) {
    Random rng(seed * 31337 + 7);
    std::vector<std::string> questions;
    for (const DeepDivePhase& p : DEEP_DIVE) questions.push_back(rng.choice(p.probes));
    return questions;
}

}  // namespace principal
