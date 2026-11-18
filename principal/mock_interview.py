"""
A mock system-design interview: a random problem, time-boxed phases, the interviewer's likely
probes, and a self-grading rubric that maps your scores to a level (senior / staff / principal).

What it builds:
  - PROBLEMS        the 43 interview design docs in ../interviews/ (file name, title, the 2-3
                    genuinely hard parts an interviewer will push you into)
  - SCHEDULE        the week of the root README's study plan in which each problem is studied;
                    --upto-week W draws only from weeks <= W, --studied 01,03 from your own list
  - PHASES_45/60    the time-boxed framework (minutes, goal, what to say, the trap)
  - PROBES          what interviewers ask in each phase; three are drawn per mock
  - FOLLOW_UPS      the 100 most common follow-up questions in 10 themes (--followups)
  - SIGNALS / BARS  the rubric: 7 signals scored 1-4, and the bar per level (senior and staff
                    may trade one point on ONE signal for total - for staff never on technical
                    depth or drive; principal needs 4 on scope and trade-offs, nothing below 3,
                    and two more signals at 4)
  - level_from_scores()  the highest level whose bar you clear (monotone: a better score
                    can never lower your level - the check proves it over all 4^7 score vectors)
  - DEEP_DIVE       the 45-minute past-project deep dive round: phases, budgets, probes
                    (--deep-dive; pair it with templates/project_deep_dive.md)

Key idea: practise the *clock*, not just the content. Most failed design interviews are not
wrong, they are unfinished: 25 minutes on requirements and an API, no deep dive, no failure
modes. A mock with phase budgets makes the time visible.

Run:
    python principal/mock_interview.py                     interactive (Enter between phases)
    python principal/mock_interview.py --seed 7 --no-pause
    python principal/mock_interview.py --minutes 60 --problem 17
    python principal/mock_interview.py --upto-week 12          only problems studied so far
    python principal/mock_interview.py --studied 01,03,05,25   only problems you list
    python principal/mock_interview.py --grade 3,3,4,3,3,2,3   score yourself afterwards
    python principal/mock_interview.py --followups             print the 100 follow-ups
    python principal/mock_interview.py --deep-dive --seed 3     past-project deep dive drill
"""
from __future__ import annotations

import argparse
import os
import random
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
INTERVIEWS = os.path.join(os.path.dirname(HERE), "interviews")

# (file name in ../interviews/, title, the hard parts worth a deep dive)
PROBLEMS = [
    ("01-url-shortener.md", "URL shortener",
     ["ID generation without coordination", "hot keys and cache sizing", "custom aliases"]),
    ("02-rate-limiter.md", "Distributed rate limiter",
     ["algorithm choice and burst semantics", "global vs local counters", "fail open or closed"]),
    ("03-key-value-store.md", "Distributed key-value store",
     ["partitioning and rebalancing", "quorum tuning and conflict resolution",
      "anti-entropy and hinted handoff"]),
    ("04-unique-id-generator.md", "Unique ID generator",
     ["clock skew and monotonicity", "bit layout and lifetime", "worker-ID assignment"]),
    ("05-news-feed.md", "News feed",
     ["fan-out on write vs read and celebrities", "timeline cache sizing", "ranking latency"]),
    ("06-chat-system.md", "Chat system",
     ["connection servers and presence", "per-conversation ordering", "offline delivery"]),
    ("07-notification-system.md", "Notification system",
     ["exactly-once vs dedup keys", "provider rate limits and retries", "user preferences"]),
    ("08-typeahead.md", "Typeahead / autocomplete",
     ["top-k trie vs precomputed prefixes", "freshness pipeline", "p99 under 50 ms"]),
    ("09-web-crawler.md", "Web crawler",
     ["politeness and the frontier", "URL dedup at billions", "traps and freshness"]),
    ("10-video-streaming.md", "Video streaming",
     ["transcoding pipeline", "CDN economics and egress", "adaptive bitrate"]),
    ("11-file-sync.md", "File sync (Dropbox)",
     ["chunking and dedup", "conflict handling", "metadata consistency"]),
    ("12-ride-hailing.md", "Ride hailing",
     ["geo index under constant updates", "matching and dispatch", "surge and consistency"]),
    ("13-proximity-service.md", "Proximity service",
     ["geohash vs quadtree vs S2", "read-heavy caching", "updates to business data"]),
    ("14-ticket-booking.md", "Ticket booking",
     ["no double booking under contention", "flash-sale queueing", "holds and expiry"]),
    ("15-distributed-message-queue.md", "Distributed message queue",
     ["log replication and ISR", "consumer groups and rebalancing", "delivery semantics"]),
    ("16-metrics-monitoring.md", "Metrics and monitoring",
     ["time-series storage and compression", "cardinality explosions", "alert evaluation"]),
    ("17-payment-system.md", "Payment system",
     ["idempotency end to end", "double-entry ledger", "reconciliation with providers"]),
    ("18-ad-click-aggregator.md", "Ad click aggregator",
     ["exactly-once counting", "late events and watermarks", "fraud and dedup"]),
    ("19-job-scheduler.md", "Distributed job scheduler",
     ["at-least-once with leases", "time-wheel vs DB polling", "fairness and priorities"]),
    ("20-collaborative-editor.md", "Collaborative editor",
     ["OT vs CRDT", "presence and cursors", "history and snapshots"]),
    ("21-leaderboard.md", "Real-time leaderboard",
     ["sorted sets vs sharded counters", "rank queries at scale", "ties and resets"]),
    ("22-search-engine.md", "Search engine",
     ["inverted index sharding", "ranking and freshness", "query fan-out tail latency"]),
    ("23-stock-exchange.md", "Stock exchange",
     ["single-threaded matching determinism", "sequencer and replay", "microsecond latency"]),
    ("24-llm-serving-platform.md", "LLM serving platform",
     ["GPU scheduling and batching", "KV-cache memory", "multi-tenant fairness and cost"]),
    ("25-distributed-cache.md", "Distributed cache",
     ["consistent hashing and hot keys", "invalidation and stampedes", "replication vs cost"]),
    ("26-hotel-reservation.md", "Hotel reservation",
     ["inventory concurrency", "overbooking policy", "search vs booking consistency"]),
    ("27-instagram.md", "Instagram",
     ["media pipeline and storage tiers", "feed generation", "CDN cost"]),
    ("28-ci-cd-platform.md", "CI/CD platform",
     ["job scheduling and isolation", "artifact and cache storage", "secrets and supply chain"]),
    ("29-recommendation-system.md", "Recommendation system",
     ["candidate generation and ANN", "feature store skew", "feedback loops and exploration"]),
    ("30-experimentation-platform.md", "Experimentation platform",
     ["assignment and exposure logging", "variance and peeking", "metric pipeline at scale"]),
    ("31-ml-training-platform.md", "ML training platform",
     ["gang scheduling and topology", "checkpoint interval vs failures", "stragglers and goodput"]),
    ("32-video-conferencing.md", "Video conferencing",
     ["SFU vs MCU bandwidth", "simulcast and congestion control", "cascading across regions"]),
    ("33-vector-search-rag.md", "Vector search / RAG retrieval",
     ["ANN index memory and recall", "filtered and hybrid search", "re-embedding on model change"]),
    ("34-lakehouse.md", "Lakehouse data platform",
     ["optimistic commits on object storage", "small files and compaction", "shuffle and joins"]),
    ("35-logging-platform.md", "Logging platform",
     ["indexing cost: full-text vs labels", "tiered retention", "multi-tenant noisy neighbours"]),
    ("36-feature-flags.md", "Feature flags and config",
     ["consistent bucketing", "propagation and last-known-good", "config-push blast radius"]),
    ("37-ad-serving.md", "Ad serving",
     ["targeting index and auction", "budget pacing", "pCTR in the request path"]),
    ("38-fraud-detection.md", "Real-time fraud and risk scoring",
     ["point-in-time online features", "100 ms decision budget",
      "label delay and adversarial drift"]),
    ("39-llm-gateway.md", "LLM gateway and agent platform",
     ["multi-provider routing and fallback", "token quotas and semantic caching",
      "tool sandboxing"]),
    ("40-content-moderation.md", "Content moderation",
     ["ML plus human review queues", "prioritization and SLAs",
      "appeals and policy versioning"]),
    ("41-maps-navigation.md", "Maps and navigation",
     ["road graph and contraction hierarchies", "live-traffic ETA", "tile serving"]),
    ("42-object-storage.md", "Object storage (S3)",
     ["metadata at scale", "erasure coding and durability", "strong consistency"]),
    ("43-cluster-scheduler.md", "Cluster scheduler (Borg/Kubernetes)",
     ["bin packing and preemption", "quotas and fairness", "scheduler throughput"]),
]

# Week of the root README's study plan -> problem numbers studied that week (each exactly once).
SCHEDULE = {
    7: [1], 8: [25], 9: [3, 4], 10: [5, 6], 11: [15], 12: [2, 7], 13: [16, 19], 14: [24, 21],
    15: [18, 30], 16: [8, 13], 17: [10, 11], 18: [14, 17], 19: [20, 26], 20: [12, 22, 29, 9],
    21: [27, 28, 36, 23], 22: [31, 33, 34, 35], 23: [37, 38, 39, 40], 24: [41, 42, 43, 32],
}

# (name, minutes in a 45-min interview, minutes in a 60-min one, goal, say, trap)
PHASES = [
    ("Clarify & scope", 5, 7,
     "agree on the 3-4 core features, users, scale and what is out of scope",
     "\"Before I design, let me pin down who uses this, the top three features, and the "
     "numbers that will drive the design.\"",
     "asking 15 questions; or none, and solving a different problem"),
    ("Estimate & SLOs", 4, 5,
     "QPS avg/peak, storage, bandwidth; the latency/availability/durability targets",
     "for a news feed: \"Peak reads are ~174k/s and writes ~7k/s, so this is read-heavy by 25:1; "
     "that says cache and precompute.\"",
     "estimating numbers you never use again"),
    ("API & data model", 6, 8,
     "the 3-5 calls that matter, the core entities, keys and access patterns",
     "for a news feed: \"The access pattern 'latest 50 posts for a user' decides the partition key.\"",
     "designing 20 endpoints; picking a database before stating access patterns"),
    ("High-level design", 10, 12,
     "a working end-to-end design for the core flows; walk one request through it",
     "\"Let me walk a write and then a read through the boxes, so we know it works before "
     "we make it fast.\"",
     "boxes without data flow; premature microservices"),
    ("Deep dives", 15, 20,
     "2-3 of the genuinely hard parts, with options, numbers and a choice",
     "\"The hard part is X. Options are A, B, C. A gives us ... at the cost of ...; I pick A "
     "because ...; I'd revisit if ...\"",
     "deep-diving the easy part (load balancers) and skipping the hard one"),
    ("Wrap-up: failures & evolution", 5, 8,
     "failure modes, observability, cost, what changes at 10x, what you'd do next",
     "\"If I had another week: the top risk is ..., the first metric I'd alert on is ..., "
     "and at 10x the first thing to break is ...\"",
     "running out of time before ever mentioning failure"),
]

PROBES = {
    "Clarify & scope": ["What would you cut if you had half the time?",
                        "Who is the customer, and what is their worst day?",
                        "Is this read-heavy or write-heavy? How do you know?"],
    "Estimate & SLOs": ["What is the peak-to-average ratio, and why that number?",
                        "Does it fit on one machine? Show me.",
                        "What availability do you need, and what does it cost to add a nine?"],
    "API & data model": ["How do clients retry this call safely?",
                         "What is your partition key and what is its hot-key risk?",
                         "Why that database and not the obvious alternative?"],
    "High-level design": ["Walk me through exactly what happens on a write.",
                          "Where is the single point of failure?",
                          "Which of these components is stateful?"],
    "Deep dives": ["What happens when this component is slow rather than down?",
                   "How do you guarantee no duplicates / no lost updates here?",
                   "What breaks first at 10x, and what is your fix?",
                   "What would you do differently with a team of five instead of fifty?"],
    "Wrap-up: failures & evolution": ["How would you know this is broken before users tell you?",
                                      "What does this cost per month, roughly?",
                                      "How would you migrate the existing system to this?"],
}

# The 100 most common follow-up questions, grouped by theme (10 x 10). `--followups` prints
# them; each mock also draws two at random for the wrap-up.
FOLLOW_UPS = {
    "Scale & bottlenecks": [
        "What breaks first at 10x traffic, and what is the fix?",
        "What breaks at 100x - is it the same component?",
        "Where is the hot key or hot partition, and how do you spread it?",
        "Does this fit on one machine? Prove it with numbers.",
        "How do you handle a 10x spike in five minutes (a viral event)?",
        "Which component is stateful, and how does it scale?",
        "How many shards, and how do you add more without downtime?",
        "What is the fan-out per request, and how does tail latency grow with it?",
        "How do you scale the write path vs the read path independently?",
        "What is the peak-to-average ratio, and how did you size for it?"],
    "Data & storage": [
        "Why this database and not the obvious alternative?",
        "What is the partition key, and what query becomes expensive because of it?",
        "Which secondary indexes do you need, and what do they cost on writes?",
        "How does the schema evolve without downtime?",
        "How much data in three years, and where does old data go?",
        "How do you delete a user's data everywhere (GDPR)?",
        "How do you back up and restore, and how long does a restore take?",
        "Normalized or denormalized - and who keeps the copies in sync?",
        "SQL or NoSQL here, and what would make you switch?",
        "How do you run analytics without hurting the OLTP database?"],
    "Consistency & correctness": [
        "What consistency does each read path need?",
        "How do retries avoid double-applying a write?",
        "What happens when two users update the same thing at once?",
        "How do you guarantee no double booking / double charge?",
        "What happens if the process crashes between the DB write and the publish?",
        "Exactly-once: is it real here, or effectively-once via idempotency?",
        "How do you order events per key, and what if they arrive out of order?",
        "Where do you rely on clocks, and what if they are skewed?",
        "How do you reconcile with an external system of record?",
        "What invariant would you check continuously in production?"],
    "Caching": [
        "What is the hit rate you need, and how did you size the cache?",
        "How do you invalidate, and what is the staleness bound?",
        "What happens on a cold start or when the cache cluster restarts?",
        "How do you prevent a thundering herd on a popular key?",
        "Cache-aside, write-through or write-back here - and why?",
        "Where else could you cache: client, CDN, in-process?",
        "What if the cache is up but slow?",
        "How do you cache personalized content?",
        "What is the cost of the cache vs the database load it saves?",
        "Can a cache bug cause a correctness bug here? Where?"],
    "Reliability & failure": [
        "What happens when this dependency is slow rather than down?",
        "What are your timeouts and retry budgets, and why those values?",
        "How do you shed load when overloaded, and who gets dropped first?",
        "What is the blast radius of a bad deploy or bad config?",
        "How do you degrade gracefully - what still works when X is down?",
        "What is your availability target, and what does each extra nine cost?",
        "How do you survive the loss of a zone? Of a region?",
        "What is the single point of failure, including humans and tools?",
        "How do you prevent retry storms and cascading failures?",
        "How do you test failure (game days, chaos, fault injection)?"],
    "Async, messaging & streams": [
        "Why a queue here - what does it decouple and what does it cost?",
        "At-least-once or at-most-once delivery, and how do consumers dedup?",
        "What happens when consumers fall behind - how far, and then what?",
        "How do you handle poison messages?",
        "How do you replay events after a bug?",
        "How do you handle late or out-of-order events in aggregates?",
        "Push or pull to the client, and why?",
        "How do you keep the outbox / CDC pipeline from losing events?",
        "How do you partition the topic, and what limits parallelism?",
        "Orchestration or choreography for this multi-step workflow?"],
    "Multi-region & disaster recovery": [
        "Active-passive or active-active, and why?",
        "What are the RPO and RTO, and how do you meet them?",
        "How do you resolve conflicting writes across regions?",
        "How do users get routed to a region, and what happens on failover?",
        "How do you handle data residency requirements?",
        "What is the cross-region replication lag and who sees it?",
        "How do you fail back after a regional outage?",
        "What is the cost of a second region, and is it justified?",
        "Which data must be global and which can be regional?",
        "How do you test a regional failover without an outage?"],
    "Security, privacy & abuse": [
        "How do you authenticate and authorize each call?",
        "How do you stop scraping, spam and enumeration?",
        "Where is PII, and how is it protected and minimized?",
        "How do you rate-limit per user, per key and globally?",
        "How do you manage secrets and rotate keys?",
        "What would an attacker target first in this design?",
        "How do you audit who accessed what?",
        "How do you handle a compromised API key or account?",
        "What is encrypted, where, and who holds the keys?",
        "How do you make abuse expensive without hurting real users?"],
    "Observability & operations": [
        "What are the SLIs and SLOs?",
        "What would you alert on, and what would you only dashboard?",
        "How would you know this is broken before users tell you?",
        "How do you debug a single slow request across services?",
        "How do you roll out a change safely (canary, flags, rollback)?",
        "What is in the runbook for the top failure mode?",
        "How do you capacity-plan this, and how often?",
        "What metrics show the cache / queue / DB is healthy?",
        "Who is on call, and what would page them?",
        "How do you detect data corruption, not just downtime?"],
    "Cost, org & evolution": [
        "What does this cost per month, roughly, and what is the biggest line item?",
        "Which lever cuts the bill most?",
        "Build or buy for this component?",
        "How would you migrate the existing system to this design?",
        "What would you do differently with a team of five? Of fifty?",
        "How do team boundaries map to service boundaries here?",
        "Which decisions here are one-way doors?",
        "What would you build first, and what would you defer?",
        "How does this design age over three years?",
        "What would make you revisit the core decision?"],
}

SIGNALS = ["Scope & requirements", "Handling ambiguity", "Trade-offs", "Technical depth",
           "Communication", "Drive / ownership of the clock", "Operability & cost"]
ANCHORS = ["1 = missed or needed rescue", "2 = adequate with prompting",
           "3 = solid without prompting", "4 = insightful: changed the problem's framing"]
# Minimum expected score per signal for each level (1-4 scale). A rubric, not a law of nature.
# Senior and staff may be one point below the bar on at most one signal if the total makes up
# for it. Staff never gets that slack on technical depth or drive: the staff bar is "nothing
# needs rescue", and depth and running the clock are what staff interviewers will not trade.
# Principal has no slack: scope and trade-offs at 4, nothing below 3, and EXTRA_FOURS more
# signals (any of them) at 4. Nobody reframes all seven; two reframings plus a 4 on scope and
# trade-offs is what principal interviewers actually write up.
BARS = {
    "senior":    [3, 2, 2, 3, 3, 2, 2],
    "staff":     [3, 3, 3, 3, 3, 3, 3],
    "principal": [4, 3, 4, 3, 3, 3, 3],
}
SLACK = {"senior": 1, "staff": 1, "principal": 0}
MAX_SLACKED = 1          # signals that may sit below the bar (by at most SLACK) at once
NO_SLACK = {"senior": set(), "staff": {"Technical depth", "Drive / ownership of the clock"},
            "principal": set(SIGNALS)}
EXTRA_FOURS = {"senior": 0, "staff": 0, "principal": 2}
LEVELS = ["senior", "staff", "principal"]

# The past-project deep dive (staff+ loops): (phase, minutes in a 45-minute round, what you
# must leave behind, the probes interviewers use). See templates/project_deep_dive.md.
DEEP_DIVE = [
    ("Pick and frame", 3, "one sentence: the system, your role, why it was hard",
     ["Why this project and not another one?", "What was your role, exactly, and who else?"]),
    ("Context in numbers", 5, "scale, SLOs, team size, deadline, what was broken (numbers)",
     ["What were the numbers before you started?", "Who were the users and what did they need?",
      "What would have happened if nobody did this?"]),
    ("Architecture and your part", 8, "a diagram; which boxes you designed or changed",
     ["Draw it. Which part did you personally design?", "Where is the state, and who owns it?",
      "What did the system look like before?"]),
    ("The hard decision", 10, "options, the trade-off sentence, the one-way doors",
     ["What alternatives did you reject, and why?", "Who disagreed, and how was it resolved?",
      "What would have made you choose differently?", "Which decision was hardest to reverse?"]),
    ("Execution and failure", 8, "migration/rollout, what went wrong, how you found out",
     ["How did you roll it out without downtime?",
      "What broke in production? How did you detect it?",
      "What did you cut to hit the date?"]),
    ("Impact in numbers", 6, "before/after metrics, cost, adoption; your share of the credit",
     ["How do you know it worked? Show me the metric.", "What did it cost, and was it worth it?",
      "What happened to the system a year later?"]),
    ("Reflection", 5, "what you would change, what you learned, what it taught the org",
     ["What would you do differently today?", "What would you not build again?",
      "If the scale were 10x, what changes first?"]),
]


def interview_problems_present() -> list:
    """Numbered design docs that exist in ../interviews/ (empty if the folder is missing)."""
    if not os.path.isdir(INTERVIEWS):
        return []
    return sorted(f for f in os.listdir(INTERVIEWS) if re.match(r"^\d\d-.*\.md$", f))


def eligible_problems(upto_week: int = 0, studied=None) -> list:
    """PROBLEMS you can be asked: all of them by default; with upto_week, those scheduled in
    weeks <= upto_week; with studied (problem numbers), those; with both, the union."""
    if not upto_week and not studied:
        return list(PROBLEMS)
    nums = set(studied or [])
    for week, problems in SCHEDULE.items():
        if upto_week and week <= upto_week:
            nums.update(problems)
    return [p for p in PROBLEMS if int(p[0][:2]) in nums]


def pick_problem(seed: int, number: int = 0, upto_week: int = 0, studied=None) -> tuple:
    if number:
        return PROBLEMS[number - 1]
    pool = eligible_problems(upto_week, studied)
    if not pool:
        raise ValueError(f"no problem is scheduled in weeks <= {upto_week} (the plan starts "
                         f"designs in week {min(SCHEDULE)})")
    return random.Random(seed).choice(pool)


def schedule(minutes: int) -> list:
    """[(phase name, start minute, end minute)] for a 45- or 60-minute interview."""
    col = 1 if minutes == 45 else 2
    out, t = [], 0
    for ph in PHASES:
        out.append((ph[0], t, t + ph[col]))
        t += ph[col]
    return out


def draw_probes(seed: int, k: int = 3) -> list:
    rng = random.Random(seed * 7919 + 1)
    pool = [(ph, q) for ph, qs in PROBES.items() for q in qs]
    return rng.sample(pool, k)


def draw_followups(seed: int, k: int = 2) -> list:
    rng = random.Random(seed * 104729 + 3)
    pool = [q for qs in FOLLOW_UPS.values() for q in qs]
    return rng.sample(pool, k)


def print_followups():
    n = 0
    for theme, qs in FOLLOW_UPS.items():
        print(f"\n{theme}")
        for q in qs:
            n += 1
            print(f"  {n:3d}. {q}")


def clears(scores: list, lvl: str) -> bool:
    """At most MAX_SLACKED signals below the bar, each by at most the level's slack and none
    in NO_SLACK[lvl]; the total at least the bar's total plus the extra 4s; and at least
    EXTRA_FOURS signals at 4 beyond those the bar already requires at 4."""
    bar, extra = BARS[lvl], EXTRA_FOURS[lvl]
    below = [sig for sig, s, b in zip(SIGNALS, scores, bar) if s < b]
    if not all(s >= b - SLACK[lvl] for s, b in zip(scores, bar)):
        return False
    if len(below) > MAX_SLACKED or any(sig in NO_SLACK[lvl] for sig in below):
        return False
    if sum(scores) < sum(bar) + extra:
        return False
    return sum(1 for s, b in zip(scores, bar) if b < 4 and s >= 4) >= extra


def level_from_scores(scores: list) -> str:
    """Highest level whose bar you clear. Returns 'below senior' if no bar is cleared."""
    result = "below senior"
    for lvl in LEVELS:
        if clears(scores, lvl):
            result = lvl
    return result


def bar_example(lvl: str) -> list:
    """A score vector that meets a level: the bar, with the extra 4s on the last signals whose
    bar is below 4 (for principal: drive and operability & cost)."""
    out, need = list(BARS[lvl]), EXTRA_FOURS[lvl]
    for i in range(len(out) - 1, -1, -1):
        if need and out[i] < 4:
            out[i], need = 4, need - 1
    return out


def deep_dive_schedule() -> list:
    """[(phase, start minute, end minute)] for a 45-minute past-project deep dive."""
    out, t = [], 0
    for name, minutes, _, _ in DEEP_DIVE:
        out.append((name, t, t + minutes))
        t += minutes
    return out


def draw_deep_dive_probes(seed: int) -> list:
    """One probe per phase, seeded: what the interviewer will interrupt you with."""
    rng = random.Random(seed * 31337 + 7)
    return [(ph[0], rng.choice(ph[3])) for ph in DEEP_DIVE]


def run_deep_dive(seed: int, pause: bool):
    print(f"Past-project deep dive drill (seed {seed}, 45 min). Pick one project you led;")
    print("  fill in templates/project_deep_dive.md first, then talk it through against the "
          "clock.\n")
    probes = dict(draw_deep_dive_probes(seed))
    t0 = time.time()
    for (name, start, stop), ph in zip(deep_dive_schedule(), DEEP_DIVE):
        print(f"[{start:2d}-{stop:2d} min] {bar(start, stop, 45)}  {name}")
        print(f"    leave behind: {ph[2]}")
        print(f"    PROBE: {probes[name]}")
        if pause:
            input("  [Enter] when you finish this phase ")
            print(f"    elapsed {(time.time() - t0) / 60:.1f} min (budget ended at {stop} min)\n")
        else:
            print()
    print("Grade it with the same 7 signals (--grade): depth = the hard decision, operability &")
    print("cost = impact in numbers, drive = you ran the story without being steered.")


def bar(start: int, stop: int, total: int, width: int = 45) -> str:
    a, b = round(start / total * width), round(stop / total * width)
    return "." * a + "#" * (b - a) + "." * (width - b)


def run(seed: int, minutes: int, number: int, pause: bool, upto_week: int = 0, studied=None):
    fname, title, hard = pick_problem(seed, number, upto_week, studied)
    print(f"Mock interview (seed {seed}, {minutes} min): Design {title}")
    print(f"  reference answer after you finish: interviews/{fname}\n")
    probes = draw_probes(seed)
    t0 = time.time()
    phases = {p[0]: p for p in PHASES}
    for name, start, stop in schedule(minutes):
        ph = phases[name]
        print(f"[{start:2d}-{stop:2d} min] {bar(start, stop, minutes)}  {name}")
        print(f"    goal : {ph[3]}")
        print(f"    say  : {ph[4]}")
        print(f"    trap : {ph[5]}")
        if name == "Deep dives":
            print(f"    hard parts to choose from: {'; '.join(hard)}")
        for p_name, q in probes:
            if p_name == name:
                print(f"    PROBE: {q}")
        if name.startswith("Wrap-up"):
            for q in draw_followups(seed):
                print(f"    FOLLOW-UP: {q}")
        if pause:
            input("  [Enter] when you finish this phase ")
            print(f"    elapsed {(time.time() - t0) / 60:.1f} min (budget ended at {stop} min)\n")
        else:
            print()
    print("Self-grade (1-4 per signal), then run with --grade:")
    for s in SIGNALS:
        print(f"    {s}")
    print("  anchors: " + "; ".join(ANCHORS))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[1])
    ap.add_argument("--seed", type=int, default=None)
    ap.add_argument("--minutes", type=int, choices=(45, 60), default=45)
    ap.add_argument("--problem", type=int, default=0,
                    help=f"1..{len(PROBLEMS)} to pick a specific problem")
    ap.add_argument("--upto-week", type=int, default=0,
                    help="draw only problems scheduled in weeks <= W of the root README's plan")
    ap.add_argument("--studied", type=str, default="",
                    help="comma-separated problem numbers to draw from, e.g. 01,03,25")
    ap.add_argument("--no-pause", action="store_true")
    ap.add_argument("--grade", type=str, default="", help="7 comma-separated scores 1-4")
    ap.add_argument("--followups", action="store_true", help="print the 100 follow-ups")
    ap.add_argument("--deep-dive", action="store_true",
                    help="45-minute past-project deep dive drill instead of a design problem")
    args = ap.parse_args(argv)
    if args.followups:
        print_followups()
        return
    if args.grade:
        try:
            scores = [int(x) for x in args.grade.split(",")]
        except ValueError:
            scores = []
        if len(scores) != len(SIGNALS) or not all(1 <= s <= 4 for s in scores):
            sys.exit(f"--grade needs {len(SIGNALS)} comma-separated scores between 1 and 4")
        for s, v, b, p in zip(SIGNALS, scores, BARS["staff"], BARS["principal"]):
            flag = "  <- work on this" if v < b else ""
            print(f"  {s:32s} {v}  (staff bar {b}, principal {p}){flag}")
        level = level_from_scores(scores)
        print(f"  level signal: {level}")
        if level == "staff":
            extra = sum(1 for v, b in zip(scores, BARS["principal"]) if b < 4 and v >= 4)
            print(f"  for principal: 4 on scope and trade-offs, nothing below 3, and "
                  f"{EXTRA_FOURS['principal']} more signals at 4 (you have {extra})")
        elif level == "senior":
            print(f"  for staff: 3 on technical depth and drive, at most {MAX_SLACKED} other "
                  f"signal at 2, and a total of at least {sum(BARS['staff'])} "
                  f"(you have {sum(scores)})")
        return
    seed = args.seed if args.seed is not None else int(time.time()) % 10_000
    pause = sys.stdin.isatty() and not args.no_pause
    if args.deep_dive:
        run_deep_dive(seed, pause)
        return
    try:
        studied = [int(x) for x in args.studied.split(",") if x.strip()]
    except ValueError:
        sys.exit(f"--studied takes comma-separated problem numbers 1..{len(PROBLEMS)}, "
                 f"e.g. 01,03,25 (got {args.studied!r})")
    if any(not 1 <= n <= len(PROBLEMS) for n in studied):
        sys.exit(f"--studied takes problem numbers 1..{len(PROBLEMS)}")
    try:
        if not 0 <= args.problem <= len(PROBLEMS):
            raise ValueError(f"--problem must be 1..{len(PROBLEMS)} (or omitted), got {args.problem}")
        run(seed, args.minutes, args.problem, pause, args.upto_week, studied)
    except ValueError as e:
        sys.exit(str(e))


if __name__ == "__main__":
    main()
