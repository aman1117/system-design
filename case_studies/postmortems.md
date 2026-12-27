# Postmortems: learning from famous outages

Every large system eventually fails in a way its designers did not draw on the whiteboard. Public
postmortems are this field's flight-accident reports: a trigger, amplifiers, a recovery that took
longer than expected, and a list of changes. A senior engineer knows the techniques (retries,
cells, canaries); a principal knows the *failure stories behind them* and spots the pattern early
in a design review.

Below: 19 public postmortems, mostly from the company's own write-up (several appear briefly in
the modules' case studies; here in depth), then the shared patterns and how to use them in an
interview. Times are given only where the source states them, in its time
zone; *Why it got worse* (the amplifiers) is usually more instructive than the trigger.

## Contents

| # | Incident | Date | Impact window (per source) |
|---|---|---|---|
| 1 | [Facebook: cache-repair feedback loop](#1-facebook-a-cache-repair-loop-overloaded-its-own-database-2010-09-23) | 2010-09-23 | about 2.5 h, site down |
| 2 | [Linux leap second](#2-linux-fleets-the-leap-second-that-spun-cpus-2012-06-30) | 2012-06-30 | hours, many companies |
| 3 | [Knight Capital](#3-knight-capital-a-partial-deploy-woke-up-dead-code-2012-08-01) | 2012-08-01 | about 45 min, more than \$460M lost |
| 4 | [AWS DynamoDB](#4-aws-dynamodb-metadata-overload-from-growing-membership-lists-2015-09-20) | 2015-09-20 | about 5 h, about 55% error rate at worst |
| 5 | [Cloudflare DNS leap second](#5-cloudflare-a-negative-duration-panicked-rrdns-2017-01-01) | 2017-01-01 | 00:00 to 06:45 UTC, small fraction |
| 6 | [GitLab.com database deletion](#6-gitlab-wrong-host-delete-backups-that-did-not-work-2017-01-31) | 2017-01-31 | about 18 h, about 6 h of DB writes lost |
| 7 | [AWS S3 us-east-1](#7-aws-s3-a-mistyped-command-forced-a-cold-restart-2017-02-28) | 2017-02-28 | about 4 h 17 min |
| 8 | [GitHub cross-region failover](#8-github-43-seconds-of-partition-24-hours-of-degradation-2018-10-21) | 2018-10-21 | 24 h 11 min degraded |
| 9 | [Google Cloud network](#9-google-cloud-automation-descheduled-the-network-control-plane-2019-06-02) | 2019-06-02 | 3 h 19 min to 4 h 25 min by region |
| 10 | [Cloudflare WAF regex](#10-cloudflare-one-waf-regex-exhausted-cpu-worldwide-2019-07-02) | 2019-07-02 | 27 min global |
| 11 | [Cloudflare control plane](#11-cloudflare-a-half-failed-switch-etcd-and-an-eager-failover-2020-11-02) | 2020-11-02 | 6 h 33 min API degraded |
| 12 | [AWS Kinesis](#12-aws-kinesis-adding-capacity-crossed-a-thread-limit-2020-11-25) | 2020-11-25 | most of a day |
| 13 | [Slack](#13-slack-cold-clients-and-a-saturated-transit-gateway-2021-01-04) | 2021-01-04 | several hours |
| 14 | [Fastly](#14-fastly-a-valid-customer-config-hit-a-latent-bug-everywhere-2021-06-08) | 2021-06-08 | 95% recovered in 49 min |
| 15 | [Facebook backbone and DNS](#15-facebook-backbone-down-dns-withdrawn-doors-locked-2021-10-04) | 2021-10-04 | about 6 h worldwide |
| 16 | [Roblox Consul](#16-roblox-73-hours-on-one-consul-cluster-2021-10-28) | 2021-10-28 | 73 h |
| 17 | [AWS us-east-1 network](#17-aws-network-congestion-sustained-by-retries-2021-12-07) | 2021-12-07 | about 7 h of congestion, longer tail |
| 18 | [Atlassian site deletion](#18-atlassian-a-cleanup-script-deleted-883-customer-sites-2022-04-05) | 2022-04-05 | up to 14 days for some customers |
| 19 | [CrowdStrike Falcon content update](#19-crowdstrike-a-content-update-crashed-windows-hosts-2024-07-19) | 2024-07-19 | update live 78 min, recovery manual |

Then: [Patterns across outages](#patterns-across-outages) ·
[How to use postmortems in a system-design interview](#how-to-use-postmortems-in-a-system-design-interview)

---

## 1. Facebook: a cache-repair loop overloaded its own database (2010-09-23)

Also in [`../caching/`](../caching/); here: why the loop could not stop by itself.

**What happened**

| Phase | Event |
|---|---|
| Trigger | A change to the *persistent* copy of a configuration value; clients read it as invalid. |
| Amplification | Every client's verifier "fixed" its cached copy by querying one database cluster: hundreds of thousands of queries per second. |
| Lock-in | Database errors were read as invalid values, so clients deleted the cache key and queried again, even after the value was fixed. |
| Mitigation | Facebook stopped *all* traffic to the cluster, i.e. turned the site off, then let users back slowly. Down for many users for about 2.5 hours. |

**Root cause.** An automated system meant to repair transient cache corruption assumed the
persistent store was always right. When the store itself held the "bad" value, every client in
the fleet simultaneously concluded its cache was wrong and went to the source of truth.

**Why it got worse**
- **Error ≡ invalid.** A failed query triggered the same action as a bad value. The loop gain $g$
  (new queries per failed query) was at least 1, so the loop could not converge: one failure leads
  to $1 + g + g^2 + \dots$ queries, 2 in total for $g = 0.5$ but without end for $g \ge 1$.
- **Fleet-wide synchrony**, with no jitter or rate limit on the repair path.
- **The only drain was removing all load.** Facebook called it its worst outage in over four years.

**How it was fixed / what changed.** The configuration-correction system was turned off; Facebook
said it was exploring designs "that deal more gracefully with feedback loops and transient spikes".

**Concepts.** Metastable failure and sustaining effects: [`reliability`](../reliability/)
§7. Rate-limited repair, negative caching and stampede control: [`caching`](../caching/)
§9 and 10. Admission control to drain a loop: [`reliability`](../reliability/) §6.

**Lesson you can say in an interview.** "Any self-healing path must treat *unknown* as unknown,
not as *broken*, and must be rate-limited; otherwise the repair mechanism becomes the outage."

**Source.** Robert Johnson, "More Details on Today's Outage", Facebook Engineering, 23 September
2010, [engineering.fb.com](https://engineering.fb.com/2010/09/23/uncategorized/more-details-on-today-s-outage/).

---

## 2. Linux fleets: the leap second that spun CPUs (2012-06-30)

**What happened**

| Time (UTC) | Event |
|---|---|
| 2012-06-30 23:59:60 | A leap second was inserted; NTP-disciplined Linux kernels applied it. |
| Shortly after | On affected kernels, processes using high-resolution timers (notably JVMs running Cassandra and Hadoop, and MySQL) spun at 100% CPU. Reports at the time named Reddit, Mozilla, LinkedIn and an airline reservation system among those affected. |
| Same night | Workaround: set the clock to the time it already had (`date -s "$(date)"`), which made the kernel recompute its timers. Kernel fixes followed. |

**Root cause.** The timekeeping code inserted the extra second without notifying the hrtimer
subsystem. Timers due slightly later decided their deadline had passed and fired immediately,
again and again, so futex waits in user space became busy loops.

**Why it got worse**
- **A once-every-few-years code path**, effectively untested, hit by every machine at the *same*
  instant: no canary.
- **Correlated failure across "independent" replicas**: same kernel, same second, so replication
  offered no protection.

**How it was fixed / what changed.** Beyond the patches, the **leap smear**: Google had described
in 2011 how its time servers slew the clock over hours so no server ever sees 23:59:60; smearing
is now common for large fleets and cloud time services.

**Concepts.** Physical clocks and why you never trust them for ordering or durations:
[`replication`](../replication/) §9. Leases depend on bounded clock *rate*, not
absolute time: [`consensus`](../consensus/) §9 and 13.

**Lesson you can say in an interview.** "Replicas that share a kernel, a clock and a config fail
together; rare global events like leap seconds are a correlated fault, so smear time and test
with skewed clocks."

**Source.** Jonathan Corbet's coverage of the kernel leap-second bug on LWN.net, July 2012
(diagnosis by kernel developer John Stultz); Christopher Pascoe, "Time, technology and leaping
seconds", Google official blog, September 2011.

---

## 3. Knight Capital: a partial deploy woke up dead code (2012-08-01)

Also in [`../principal/`](../principal/); here: the exact chain from the SEC's findings.

**What happened**

| Time (US Eastern) | Event |
|---|---|
| Years earlier | Knight stopped using a routing function, "Power Peg", but the code stayed callable in its router (SMARS). A 2005 change moved the cumulative-quantity tracking that told Power Peg a parent order was filled. |
| Before 1 Aug 2012 | New code for NYSE's Retail Liquidity Program replaced the dead code and **repurposed Power Peg's flag**. A technician deployed it manually to eight servers but missed one; no second-person review. |
| From about 08:01 | 97 automated emails mentioning "Power Peg disabled" before the open; not designed as alerts, not acted on. |
| 09:30 open | Seven servers ran the new code; the eighth ran Power Peg, which could not see fills and kept sending child orders. Knight later uninstalled the new code from the seven good servers, making it worse. |
| About 45 min | 212 parent orders produced over 4 million executions in 154 stocks (more than 397 million shares): roughly \$3.5 billion net long, \$3.15 billion net short. Loss: more than \$460 million. |

**Root cause.** A manual, non-atomic deployment left two versions running, and a flag whose
meaning differed between them activated code that had been dead (and silently broken) for years.

**Why it got worse**
- **Flag reuse**: one bit meant "new feature" on seven servers and "old feature" on one.
- **No deployment verification**, and **warnings that were not alerts**.
- **No kill switch or exposure limit** as positions grew to billions.
- **Rollback in the dark** spread the bad behaviour to every server.

**How it was fixed / what changed.** Knight needed emergency capital within days and was acquired
the next year; it agreed to pay a \$12 million SEC penalty for market access rule violations.
Industry lessons: automated, verified deploys; no flag reuse; delete dead code; pre-trade risk
limits and kill switches.

**Concepts.** Deployment safety, version skew and rollback hazards:
[`reliability`](../reliability/) §13. Expand/contract changes that are safe while old and
new versions coexist: [`architecture`](../architecture/) §12. Pre-mortems and risk
registers: [`principal`](../principal/) §14.

**Lesson you can say in an interview.** "Every deploy is a period when two versions run side by
side; design so that mixed fleets are safe, verify the rollout, and put a hard limit plus a kill
switch on anything that can spend money or send messages."

**Source.** U.S. Securities and Exchange Commission, Order Instituting Administrative and
Cease-and-Desist Proceedings, In the Matter of Knight Capital Americas LLC, Release No. 34-70694,
16 October 2013.

---

## 4. AWS DynamoDB: metadata overload from growing membership lists (2015-09-20)

**What happened** (times PDT)

| Time | Event |
|---|---|
| 02:19 | A brief network disruption hit some storage servers; they asked the metadata service for their partition **membership**, as designed. |
| Minutes later | Some responses exceeded the storage servers' time allowance; those servers took themselves out of service and retried. The retries slowed the metadata service, so servers *not* hit by the blip also failed routine renewals. |
| 02:37 | Error rate far beyond anything in the previous three years, stabilising at about 55%. Attempts to add metadata capacity failed: the overloaded service could not process the admin requests. |
| 05:06 | AWS **paused requests to the metadata service**, cutting retry load so capacity could be added. |
| 07:10 | Error rates low enough for most customers and dependent AWS services. |
| Monday | A residual 0.15% to 0.25% error rate hit a few customers disproportionately (one metadata partition still under-serving); AWS said it should have posted sooner. |

**Root cause.** Rapid adoption of Global Secondary Indexes multiplied partitions per table, which
grew the membership list each storage server receives. Processing time for the largest lists crept
up to the storage servers' timeout; a correlated burst after the blip pushed them over it.

**Why it got worse**
- **A capacity dimension nobody watched**: AWS lacked detailed monitoring of membership *size*.
- **Timeout close to normal latency**: a small slowdown becomes 100% failure plus retries, the
  classic metastable setup.
- **Self-disqualifying servers** turned metadata slowness into lost data-plane capacity.
- **The fix path depended on the failing system** (admin requests to the overloaded service).

**How it was fixed / what changed.** Much more metadata capacity; monitoring of dimensions such as
membership size; fewer membership requests and a longer time allowance; longer term, many
metadata-service instances each serving part of the storage fleet (cells).

**Concepts.** Metastable failures and the "stop the clients to drain the loop" move:
[`reliability`](../reliability/) §3 and 7. Cells and blast radius:
[`architecture`](../architecture/) §10. Per-request work that grows with customers:
[`estimation`](../estimation/) §12 and [`partitioning`](../partitioning/).

**Lesson you can say in an interview.** "Monitor the *size* of the work per request, not just the
rate; a timeout near normal latency plus retries is a metastable system waiting for a trigger."

**Source.** AWS, "Summary of the Amazon DynamoDB Service Disruption and Related Impacts in the
US-East Region", September 2015, [aws.amazon.com/message/5467D2](https://aws.amazon.com/message/5467D2/).

---

## 5. Cloudflare: a negative duration panicked RRDNS (2017-01-01)

Also in [`../replication/`](../replication/); here: the timeline and the staged rollout of the fix.

**What happened** (times UTC, as published)

| Time | Event |
|---|---|
| 00:00 / 00:10 / 00:34 | Leap second, impact starts / escalated / issue confirmed. |
| 00:55 / 01:03 | Mitigation on one canary node / one canary data center, confirmed. |
| 01:23 / 01:48 | Fix in the most impacted data center / being deployed everywhere. |
| 02:50 / 06:45 | Fix on most affected data centers / impact ends. |

At peak about 0.2% of DNS queries and under 1% of HTTP requests were affected; only customers
using CNAME records, on a small number of machines across 102 data centers.

**Root cause.** RRDNS (Cloudflare's Go DNS server) measured upstream resolver latency as
`time.Now().Sub(start)`. Across the leap second the wall clock stepped back, so a few
measurements were negative; after smoothing, a resolver's estimated RTT became negative, and the
weighted selection code passed it to `rand.Int63n`, which panics on a non-positive argument. The
panic was recovered, but the resolution failed.

**Why it got worse.** "Time cannot go backwards" was embedded in arithmetic, and smoothing *hid*
single bad samples until enough accumulated, so failures appeared after the leap second. With
invented numbers: the estimate starts at 20 ms, each step takes 0.9 × old + 0.1 × new, and every bad
sample is −50 ms. The estimate goes 13, 6.7, 1.0, −4.1 ms: negative only at the fourth bad sample.

**How it was fixed / what changed.** Negative values are no longer recorded (RRDNS forgets
resolver performance if time skips back); all RRDNS servers were restarted, rolling out one node,
one canary data center, worst-affected first, then everywhere. Cloudflare audited for other
leap-second-sensitive intervals; Go 1.9 later added monotonic readings to `time.Time`.

**Concepts.** Monotonic vs wall clocks: [`replication`](../replication/) §9. Staged
rollout even for emergency fixes: [`reliability`](../reliability/) §13.

**Lesson you can say in an interview.** "Durations come from a monotonic clock, and even an
urgent fix goes canary first: the fix is a change too."

**Source.** John Graham-Cumming, "How and why the leap second affected Cloudflare DNS",
Cloudflare blog, January 2017,
[blog.cloudflare.com](https://blog.cloudflare.com/how-and-why-the-leap-second-affected-cloudflare-dns/).

---

## 6. GitLab: wrong-host delete, backups that did not work (2017-01-31)

**What happened** (approximate times UTC, as published)

| Time | Event |
|---|---|
| ± 17:20 | An engineer took a manual LVM snapshot of production to refresh staging. This snapshot later saved the day. |
| ± 19:00 | Database load rose (spam, plus a job hard-deleting an employee's account wrongly flagged for abuse). |
| ± 23:00 | Replication to the secondary broke: the primary had already removed WAL segments it needed (no WAL archiving). Re-syncing meant wiping the secondary's data directory and running `pg_basebackup`, which seemed to hang (it silently waits for the primary). Raising `max_wal_senders` failed until `max_connections` (8,000) was cut to 2,000. |
| ± 23:30 | Believing he was on the secondary, an engineer wiped the data directory **on the primary**; stopped within a second or two, but about 300 GB were gone. None of the backups could restore a recent copy (below). |
| Next ~18 h | The 6-hour-old snapshot was copied from staging over slow network disks (around 60 Mbps, megabits per second: 300 GB alone take 300 GB × 8 / 60 Mbit/s = 40,000 s, about 11 hours). |
| 1 Feb, ~17:00 to ~18:00 | Database, then webhooks, restored. |

GitLab estimated it lost roughly 5,000 projects, 5,000 comments and 700 new user accounts
(changes after the 17:20 snapshot); Git repositories and wikis were not affected.

**Root cause.** A destructive manual command ran on the wrong host during a late-night,
undocumented replica rebuild. The outage *length* and the data loss came from the backups.

**Why it got worse**
- **`pg_dump` backups failed silently**: `pg_dump` 9.2 against a 9.6 database; failure emails
  were rejected for lacking DMARC signatures.
- **Azure disk snapshots were not enabled** for the database servers.
- **Replication is not backup**: the secondary had just been wiped.
- **Recovery on cheap storage** set the 18-hour restore time.
- **No owner**: GitLab's five-whys ends with "there was no ownership, as a result nobody was
  responsible for testing this procedure."

**How it was fixed / what changed.** Prompts that show host and environment; backup monitoring; a
sane `max_connections`; investigating point-in-time recovery (WAL-E, pgbarman); hourly LVM
snapshots; Azure snapshots of production databases; **automated testing of backup restores**;
better runbooks; an owner for data durability. GitLab also livestreamed the recovery.

**Concepts.** Replication vs backup and failover: [`replication`](../replication/) §2
and 3. The WAL and why archiving it gives point-in-time recovery:
[`storage_engines`](../storage_engines/) §5. Disaster recovery, RPO and RTO:
[`reliability`](../reliability/) §15.

**Lesson you can say in an interview.** "A backup you have not restored recently is a hope, not
a backup; replicas faithfully replicate your mistakes, so DR needs point-in-time recovery and an
automated restore test with an owner."

**Source.** GitLab, "Postmortem of database outage of January 31", 10 February 2017,
[about.gitlab.com](https://about.gitlab.com/blog/postmortem-of-database-outage-of-january-31/).

---

## 7. AWS S3: a mistyped command forced a cold restart (2017-02-28)

Also in [`../blob_storage/`](../blob_storage/) and [`../principal/`](../principal/); the deeper
point here is **restart time as a function of growth**.

**What happened** (times PST)

| Time | Event |
|---|---|
| 09:37 | Debugging slow S3 billing, an engineer ran a playbook command to remove a few servers from a billing subsystem. One input was wrong; far more were removed, including servers of the **index** subsystem (metadata and location of every object; needed for GET, LIST, PUT, DELETE) and the **placement** subsystem (allocates storage for PUTs; needs the index). |
| Immediately | Both needed a **full restart**; S3 in the region could not serve requests. The S3 console, new EC2 launches, EBS volumes needing S3 snapshot data and Lambda were impacted. Until 11:37 the Service Health Dashboard could not show per-service status: its admin console depended on S3. |
| 12:26 / 13:18 | Index serves GET, LIST, DELETE / index fully recovered. |
| 13:54 | Placement recovered; S3 normal. Dependent services then drained backlogs. |

**Root cause.** A capacity-removal tool allowed too much capacity to be removed too quickly from
a critical subsystem, and one typo did it.

**Why it got worse**
- **Untested cold start at current scale.** The subsystems had not been fully restarted in the
  larger regions for many years; S3 had grown massively, and restart plus metadata integrity checks
  took longer than expected. Restart time grows with the data, and nobody had measured it recently.
- **The status page depended on the failing service.**

**How it was fixed / what changed.** The tool now removes capacity more slowly and refuses to take
any subsystem below its minimum; other tools were audited; partitioning the index into cells
(recovery testable at a bounded size) was reprioritised to start immediately; the dashboard's
admin console now runs across multiple regions.

**Concepts.** Metadata plane as the single point of failure: [`blob_storage`](../blob_storage/)
§2. Cells bound recovery time: [`architecture`](../architecture/) §10 and
[`reliability`](../reliability/) §14. Safety rails on operator tools:
[`principal`](../principal/) §14.

**Lesson you can say in an interview.** "Recovery time is a design requirement that silently
degrades as data grows; cells keep the cold-restart size bounded and testable, and destructive
tools need a floor and a rate limit."

**Source.** AWS, "Summary of the Amazon S3 Service Disruption in the Northern Virginia
(US-EAST-1) Region", March 2017, [aws.amazon.com/message/41926](https://aws.amazon.com/message/41926/).

---

## 8. GitHub: 43 seconds of partition, 24 hours of degradation (2018-10-21)

Also in [`../replication/`](../replication/) as the canonical "two histories" failover. Here:
the recovery, which is where most of the 24 hours went.

**What happened** (times UTC)

| Time | Event |
|---|---|
| 21 Oct 22:52 | Optical equipment maintenance cut the US East Coast hub off from the primary East Coast data center for **43 seconds**. Orchestrator (Raft-based MySQL failover) nodes elsewhere formed a quorum and promoted **West Coast primaries**; on reconnect, applications wrote west. |
| 22:54 to 23:13 | Alerts; responders see West-only topologies; deploys locked; status yellow, then red. |
| 23:19 | Webhook delivery and Pages builds **paused** to protect data integrity. |
| 22 Oct 00:05 to 00:41 | Plan: restore from backups, sync both sites, fail back, drain queues. Backups (every four hours) lived in remote cloud storage; transferring, decompressing, checksumming and loading terabytes took hours. |
| 11:12 | All primaries back East, but dozens of read replicas hours behind: users saw inconsistent data. Catch-up followed a decaying curve, not the linear estimate, and slowed as Europe and the US woke up (catch-up time = backlog / (apply rate − write rate): when writes rise from 50% to 90% of the apply rate, it takes 5 times as long); extra cloud replicas (13:15) let it finish. |
| 16:24 / 16:45 | Original topology restored; draining over five million webhook events and 80 thousand Pages builds. About 200,000 webhook payloads had outlived an internal TTL and were dropped before the TTL was raised. |
| 22 Oct 23:03 | Status green: **24 hours 11 minutes** of degradation. |

**Root cause.** Automated cross-region failover during a brief partition promoted primaries that
lacked a few seconds of East Coast writes, then accepted new writes: two divergent histories
(one busy cluster had 954 unreplicated writes in the window). The applications also could not
tolerate cross-country write latency, so the "successful" failover was unusable.

**Why it got worse**
- **Orchestrator behaved as configured**, but allowed a topology the application could not support.
- **Integrity over availability** (deliberate, defensible) meant fail-forward plus restore, not a
  quick fail-back that would discard West Coast writes.
- **Restores were tested daily, but never a full rebuild of a whole cluster**; offsite transfer
  dominated.
- **Replica lag under daytime load**, and a green/yellow/red-only status page.
- **Backlog TTLs** turned delay into data loss for some webhooks.

**How it was fixed / what changed.** Orchestrator never promotes primaries across regions; a
component-level status page; an accelerated active/active/active design with N+1 facility
redundancy; more proactive testing of assumptions.

**Concepts.** Failover and lost acknowledged writes: [`replication`](../replication/) §3.
Partitions and the CAP choice: [`consensus`](../consensus/) §4. Backlogs and TTLs:
[`messaging`](../messaging/) §7. Multi-region design: [`architecture`](../architecture/)
§11.

**Lesson you can say in an interview.** "Fail over within a region automatically, across regions
deliberately; estimate recovery as restore time plus replication catch-up under peak load, and
make backlog TTLs longer than your worst recovery."

**Source.** Jason Warner, "October 21 post-incident analysis", GitHub Blog, 30 October 2018,
[github.blog](https://github.blog/news-insights/company-news/oct21-post-incident-analysis/).

---

## 9. Google Cloud: automation descheduled the network control plane (2019-06-02)

**What happened** (times US/Pacific)

| Time | Event |
|---|---|
| 11:45 | Incident begins: packet loss and congestion for Google Cloud, G Suite and YouTube in the eastern US and neighbouring regions. Detected within seconds; diagnosis and correction took far longer than Google's target of a few minutes. |
| 15:40 | Incident ends. Regional durations ranged from 3 h 19 min to 4 h 25 min. |

Google reported that YouTube saw a 2.5% drop in views for one hour, Google Cloud Storage a 30%
reduction in traffic, and about 1% of active Gmail users had problems.

**Root cause.** Per Google's incident report, two normally benign misconfigurations and a bug
combined: network control plane jobs were configured to stop during a maintenance event; the
clusters running them were eligible for a rare maintenance type; and the maintenance software could
deschedule multiple independent clusters at once, even in different physical locations. Without
the control plane, the regions stopped using more than half of their network capacity and the rest
congested. The network protected small latency-sensitive flows and dropped bulk traffic, which is
why Search barely noticed while YouTube and Cloud Storage did.

**Why it got worse**
- **The congestion slowed the repair**: restoring configurations travelled over the same network.
- **Configuration had to be rebuilt and redistributed**; the control plane did not persist it.
- **Automation acted on many locations at once**, so geographic redundancy did not help.

**How it was fixed / what changed.** The control plane would reject maintenance requests of that
type, and each location would persist its configuration so it need not be rebuilt if all jobs were
descheduled.

**Concepts.** Static stability (the data plane keeps working on last-known-good config):
[`reliability`](../reliability/) §14. Automation blast radius and maintenance safety:
[`reliability`](../reliability/) §13 and [`architecture`](../architecture/) §10.

**Lesson you can say in an interview.** "Automation must never act on more than one failure domain
at a time, and a data plane should keep running on its last good configuration when the control
plane disappears."

**Source.** Google Cloud Status Dashboard, "Google Cloud Networking Incident #19009", June 2019;
Benjamin Treynor Sloss, "An update on Sunday's service disruption", Google Cloud blog, June 2019,
[cloud.google.com](https://cloud.google.com/blog/topics/inside-google-cloud/an-update-on-sundays-service-disruption).

---

## 10. Cloudflare: one WAF regex exhausted CPU worldwide (2019-07-02)

**What happened** (times UTC)

| Time | Event |
|---|---|
| 13:31 / 13:37 | A pull request with a new WAF Managed Rule for XSS detection merged after approval / CI green. |
| 13:42 | Automatic global deployment through Quicksilver, the key-value store that pushes config worldwide in seconds (p99 2.29 s, per Cloudflare). |
| 13:45 | First page, then global traffic-drop alerts, 502s and CPU exhaustion in PoPs worldwide; Cloudflare reported losing about 80% of its traffic. |
| 14:00 / 14:02 | WAF identified, attack ruled out / "global terminate" of the WAF proposed. Responders struggled to reach internal tools because Cloudflare Access, which fronts them, was down; some credentials had timed out for security reasons. |
| 14:07 / 14:09 | WAF terminated globally / traffic and CPU normal. |
| 14:52 | WAF re-enabled after negative and positive tests in one city. |

Cloudflare's core proxy, CDN and WAF were down for 27 minutes.

**Root cause.** The rule contained a regular expression whose critical part,
`.*(?:.*=.*)`, backtracks catastrophically: Cloudflare showed that `.*.*=.*` takes 23 steps
to match `x=x` and 555 steps with 20 `x` characters after the `=`. The counts for $n$ = 1, 2, 3 and
20 characters (23, 33, 45, 555) fit $n^2 + 7n + 15$ exactly: doubling a long input costs about 4
times the steps. The Lua WAF used PCRE, a backtracking engine without complexity guarantees, and the
rule ran on every HTTP request even in "simulate" mode.

**Why it got worse.** Cloudflare listed eleven contributing factors (a model postmortem). The
design-relevant ones:
- A regex CPU protection had been **removed by mistake** in a refactor weeks earlier (one meant to
  *reduce* WAF CPU), and the test suite **did not measure CPU**.
- The SOP **allowed a non-emergency rule change to go global** without the staged DOG, PIG,
  canary rollout used for software; **rollback required running the full WAF build twice**.
- **Dependency cycle**: internal tools, and customers' dashboard and API, sat behind the edge that
  was down.

**How it was fixed / what changed.** WAF releases halted; the CPU protection restored; all 3,868
rules inspected for backtracking; per-rule performance profiling in tests; a planned move to a
regex engine with run-time guarantees (re2 or Rust's regex); staged rule rollouts like software,
keeping an emergency global path for active attacks; a way to take the dashboard and API off the
edge in an emergency; automated status-page updates.

**Concepts.** Configuration is code and needs the same staged rollout:
[`reliability`](../reliability/) §13. Bounded work per request (linear-time engines,
timeouts): [`reliability`](../reliability/) §2 and 6. Break-glass access that does not
depend on your own product: [`observability`](../observability/) §14.

**Lesson you can say in an interview.** "The fastest path to production is also the fastest path to
a global outage: rules, flags and config need canaries and bake time, with a separate, rarely used
emergency path that is drilled."

**Source.** John Graham-Cumming, "Details of the Cloudflare outage on July 2, 2019", Cloudflare
blog, July 2019,
[blog.cloudflare.com](https://blog.cloudflare.com/details-of-the-cloudflare-outage-on-july-2-2019/).

---

## 11. Cloudflare: a half-failed switch, etcd and an eager failover (2020-11-02)

Also in [`../consensus/`](../consensus/) for the Raft behaviour. Here: how auto-remediation
turned a 6-minute switch fault into 6.5 hours.

**What happened** (times UTC)

| Time | Event |
|---|---|
| 14:43 | A rack switch in a control-plane data center partially failed: LACP and BGP worked, vPC did not, and only some packets were forwarded. It recovered by itself six minutes later. |
| 14:44 | etcd node 1 (in that rack) could not reach the leader (node 3) but could reach node 2, which could reach node 3. Node 1 kept starting elections, node 2 kept backing node 3, and etcd could not commit writes until the switch recovered. |
| 14:45 | The database cluster manager, which coordinates through etcd, could not confirm a healthy primary for two clusters and **automatically promoted synchronous replicas** (no data lost). |
| Next hours | A defect required **rebuilding every replica** after a promotion. The authentication database needed a read replica to carry its reads, so the new primary was overloaded. Cloudflare shed load (slower SSL certificate pushes, emails) and manually sent API reads to replicas in the secondary data center; dashboard sessions in Redis could not move across the ocean, so authentication went back to the primary site. |
| 21:20 | First rebuilt replica back in service; performance normal. |

Impact: API and dashboard degraded for **6 hours 33 minutes**, API success rate as low as 75%,
dashboard up to 80 times slower. The edge network was unaffected.

**Root cause.** A partial (gray) network failure created asymmetric reachability inside a Raft
cluster, and automation treated "etcd is read-only" as "the primary database is unhealthy".

**Why it got worse**
- **Every layer was redundant, but each degraded rather than failed**, which no failure model
  anticipated.
- **Auto-remediation tuned for speed**: fast promotion had been "a point of pride"; here the cure
  was worse than the disease.
- **A latent defect** (full rebuild after promotion) and **read capacity that was not N+1**.

**How it was fixed / what changed.** Promotion made less eager; the rebuild defect fixed; a session
redesign (already under way) to allow steering traffic between data centers. Cloudflare's
postscript notes readers' point that this was better called an *omission* fault than Byzantine.

**Concepts.** Raft elections under asymmetric partitions (PreVote, CheckQuorum):
[`consensus`](../consensus/) §5 and 12. Failover hazards:
[`replication`](../replication/) §3. Load shedding and graceful degradation:
[`reliability`](../reliability/) §6 and 12.

**Lesson you can say in an interview.** "Gray failures defeat redundancy designed for clean
crashes; auto-failover needs corroborating signals and a cost model, because a failover can be
more expensive than waiting six minutes."

**Source.** Tom Lianza (Cloudflare), "A Byzantine failure in the real world", Cloudflare blog,
November 2020, [blog.cloudflare.com](https://blog.cloudflare.com/a-byzantine-failure-in-the-real-world/).

---

## 12. AWS Kinesis: adding capacity crossed a thread limit (2020-11-25)

Also in [`../architecture/`](../architecture/), [`../estimation/`](../estimation/),
[`../observability/`](../observability/) and [`../stream_processing/`](../stream_processing/).
Here: the dependency cascade and why restart was slow.

**What happened** (times PST)

| Time | Event |
|---|---|
| 02:44 to 03:47 | A small capacity addition to the Kinesis **front-end** fleet (auth, throttling, routing to back-end shards). Servers learn of new peers over up to an hour, adding an OS thread per peer, so the trigger lands well after the change. |
| 05:15 | First alarms for put/get errors; CloudWatch and EventBridge errors begin. New capacity removed as a precaution while many unrelated-looking errors confused diagnosis. |
| 06:15 / 07:01 | Lambda: metrics buffered locally (CloudWatch failing) cause memory contention / Cognito: a latent bug in its best-effort Kinesis buffering makes web servers block. |
| 07:51 | All candidate causes require a full front-end restart. |
| 09:39 | Root cause confirmed: the new capacity pushed **every** front-end server over the OS thread limit, so shard-map construction failed and servers could not route. |
| 10:07 | First front-end servers back; only a few hundred per hour could be added (the fleet is many thousands). |
| 22:23 | Kinesis fully normal (CloudWatch metrics and alarms 22:31; Cognito had recovered at 14:18). |

**Root cause.** Each front-end server kept operating-system threads for every other front-end
server, so per-host threads grew as $O(N)$ and fleet-wide as $O(N^2)$: with one thread per peer, 100
servers keep 99 threads each, 9,900 in total; 200 servers keep 199 each, 39,800 in total. A modest capacity addition crossed the OS limit on
all hosts at once.

**Why it got worse**
- **Adding capacity was the trigger**, which defeats the instinct to "scale out" in an incident.
- **Slow, careful cold start**: building the shard map competes with serving; servers brought back
  too fast look slow, get marked unhealthy and removed, setting recovery back.
- **Hidden dependents**: CloudWatch (metrics, logs) ran on Kinesis; Auto Scaling and Lambda
  depended on CloudWatch; Cognito buffered to Kinesis; ECS and EKS used EventBridge.
- **The status tool depended on Cognito**, and the backup tool was unfamiliar to operators.

**How it was fixed / what changed.** Larger servers (fewer peers, fewer threads); thread alarms;
testing a higher OS thread limit; the shard-map cache moved to a dedicated fleet; large internal
users such as CloudWatch moved to a separate, partitioned front-end; accelerated
**cellularization** of the front-end. Cognito's buffering made to survive Kinesis errors;
CloudWatch keeps 3 hours of metrics locally; support trained on the backup dashboard tool.

**Concepts.** Resources that grow with fleet size: [`estimation`](../estimation/) §12.
Cells cap $N$: [`architecture`](../architecture/) §10. Slow start and health checks during
recovery: [`networking`](../networking/) §10. Observability that depends on the system it
observes: [`observability`](../observability/) §13.

**Lesson you can say in an interview.** "Anything a host keeps per peer is $O(N^2)$ for the fleet:
cap $N$ with cells, alarm on the resource, and ask what happens when you *add* capacity."

**Source.** AWS, "Summary of the Amazon Kinesis Event in the Northern Virginia (US-EAST-1)
Region", November 2020, [aws.amazon.com/message/11201](https://aws.amazon.com/message/11201/).

---

## 13. Slack: cold clients and a saturated transit gateway (2021-01-04)

**What happened** (times PST)

| Time | Event |
|---|---|
| Morning | First working day of the year. An external monitor pages: errors creeping up. Soon after, Slack's **dashboarding and alerting service becomes unavailable**. |
| 06:57 | 99% of messages still sent successfully (normally above 99.999%): failures went from under 1 in 100,000 to 1 in 100, over 1,000 times more. |
| 07:00 | The top-of-hour mini-peak plus network degradation saturate the web tier; Slack becomes unavailable. |
| 07:01 to 07:15 | Autoscaling first **scaled down** (threads blocked on the network meant low CPU), then tried to **add 1,200 servers** (thread utilisation high). Health-check replacement and downscaling deprovisioned instances, killing responders' SSH sessions. |
| Next hour | `provision-service` hit the Linux open-files limit and an AWS quota; half-provisioned instances filled the autoscaling groups to their maximum. |
| ~08:15 / ~09:15 | provision-service repaired / load balancers in "panic mode" (route to all instances when most fail health checks), plus retries and circuit breaking: degraded, not down. |
| 10:40 | AWS's manual capacity increase for Slack's Transit Gateways completes; network normal. |

**Root cause.** Slack's VPCs are linked by AWS Transit Gateways (TGWs). Traffic goes from the
quietest period of the year to one of the busiest days overnight, and on the first day back
client caches are cold so clients download more than usual. The TGWs did not scale fast enough
for the packet-rate increase and dropped packets.

**Why it got worse**
- **Monitoring depended on the failing component**: the dashboard service ran in a different VPC
  from its database, across a TGW.
- **Autoscaling on misleading signals** (CPU falls when threads block on I/O) and **health checks
  that removed capacity** during a network-wide problem.
- **A provisioning path never load-tested at this burst size** hit descriptor and quota limits.
- **Cold caches** on every client raised per-user traffic exactly at the peak.

**How it was fixed / what changed.** AWS reviewed TGW scaling for large packet-rate increases;
Slack will request pre-emptive TGW upscaling before the next holiday return; the dashboard service
moves into its database's VPC; provision-service is load-tested regularly; health-check and
autoscaling configuration re-evaluated.

**Concepts.** Health checks, panic thresholds and draining: [`networking`](../networking/) §10
and [`reliability`](../reliability/) §12. Cold caches and avalanche load:
[`caching`](../caching/) §10. Monitoring that survives the outage:
[`observability`](../observability/) §13.

**Lesson you can say in an interview.** "Plan capacity for the cold-cache day, not the average day;
keep monitoring off the data path it monitors; and don't let autoscaling or health checks remove
capacity when *everything* looks unhealthy."

**Source.** Laura Nolan, "Slack's Outage on January 4th 2021", Slack Engineering, February 2021,
[slack.engineering](https://slack.engineering/slacks-outage-on-january-4th-2021/).

---

## 14. Fastly: a valid customer config hit a latent bug everywhere (2021-06-08)

**What happened** (times UTC)

| Time | Event |
|---|---|
| 12 May | A software deployment introduced a bug that a specific customer configuration could trigger under specific circumstances. |
| 8 Jun 09:47 / 09:48 | A customer pushed a **valid** configuration change meeting those circumstances; 85% of the network returned errors / Fastly's monitoring identified it within one minute. |
| 09:58 / 10:27 | Status post / engineering identified the customer configuration. |
| 10:36 / 11:00 | Recovery begins (95% of the network normal within 49 minutes of onset) / majority recovered. |
| 12:35 / 17:25 | Incident mitigated / permanent bug fix deployment began. |

**Root cause.** A latent defect, shipped almost four weeks earlier, triggered by a legal input.
Fastly did not publish the bug's internal mechanism.

**Why it got worse.** Fastly's write-up is short, so this is the structural reading: config from
*one* tenant propagated to a shared fleet *globally*, and the code processing it ran in every PoP,
so one input could fail most of the network. Detection took a minute; the next 40 went to finding
*which* configuration was the trigger.

**How it was fixed / what changed.** The configuration disabled, the bug fixed and rolled out;
Fastly committed to finding why QA missed it, faster remediation, and more isolation (WebAssembly
and Compute@Edge).

**Concepts.** Multi-tenant blast radius and noisy neighbours: [`architecture`](../architecture/)
§9. Shuffle sharding and cells so one tenant's input reaches a fraction of the fleet:
[`reliability`](../reliability/) §14. Fuzzing and staged rollouts:
[`reliability`](../reliability/) §13.

**Lesson you can say in an interview.** "In a multi-tenant system every tenant's input is an
untrusted deploy; isolate how far one tenant's config can reach and canary config per cell, not
just code."

**Source.** Nick Rockwell, "Summary of June 8 outage", Fastly blog, 8 June 2021,
[fastly.com](https://www.fastly.com/blog/summary-of-june-8-outage).

---

## 15. Facebook: backbone down, DNS withdrawn, doors locked (2021-10-04)

Also in [`../networking/`](../networking/) and [`../reliability/`](../reliability/) for the DNS
health-check design. Here: the outside view, the recovery and the retry tsunami.

**What happened** (times UTC, from Cloudflare's external observation)

| Time | Event |
|---|---|
| ~15:40 | Spike of BGP withdrawals from Facebook. A maintenance command meant to assess global backbone capacity had taken down all backbone connections; the audit tool meant to stop it had a bug. Facebook's DNS servers, unable to reach the data centers, then withdrew their own anycast announcements, as designed for a single unhealthy site. |
| 15:58 | Cloudflare saw Facebook's DNS prefixes withdrawn; resolvers returned SERVFAIL for facebook.com, whatsapp.com and instagram.com. |
| Hours | Internal tools failed with DNS and the network, out-of-band access included. Engineers went on site, slowed by physical and system security. |
| ~21:00 to ~21:20 | Renewed BGP activity (peak 21:17); facebook.com resolvable again on 1.1.1.1. Services then brought back gradually. |

**Root cause.** A maintenance command disconnected the global backbone, and a buggy audit tool
did not block it. The DNS servers' health-based BGP withdrawal then turned "data centers
unreachable" into "Facebook does not exist on the Internet".

**Why it got worse**
- **A health check that could remove 100% of capacity**: right for one sick site, fatal when every
  site fails it at once.
- **Recovery tools depended on the failed network and DNS**, out-of-band access included; security
  hardening slowed physical recovery (a trade-off Facebook judged worth it).
- **External retry storm**: Cloudflare's resolver handled about 30 times its usual queries as apps
  retried and users reloaded.
- **The restart itself was dangerous**: data centers reported power dips of tens of megawatts, and
  switching everything back at once risked electrical systems and caches.

**How it was fixed / what changed.** Backbone restored on site; services brought back carefully
using experience from "storm" drills (simulated loss of a service, data center or region);
Facebook said it would look at simulating a global backbone loss and strengthen testing and drills.

**Concepts.** Health checks that fail open: [`networking`](../networking/) §10 and 11.
Out-of-band access and dependency cycles: [`reliability`](../reliability/) §15 and
[`observability`](../observability/) §14. Ramp-up after total failure:
[`caching`](../caching/) §10.

**Lesson you can say in an interview.** "A health-based withdrawal must refuse to remove the last
healthy capacity, recovery access must not depend on the system it recovers, and bringing a
service back from zero needs its own admission control."

**Source.** Santosh Janardhan, "More details about the October 4 outage", Engineering at Meta,
5 October 2021,
[engineering.fb.com](https://engineering.fb.com/2021/10/05/networking-traffic/outage-details/);
"Understanding how Facebook disappeared from the Internet", Cloudflare blog, October 2021,
[blog.cloudflare.com](https://blog.cloudflare.com/october-2021-facebook-outage/).

---

## 16. Roblox: 73 hours on one Consul cluster (2021-10-28)

Also in [`../consensus/`](../consensus/). Here: the diagnostic dead ends, the BoltDB numbers and
the cold start.

**What happened** (times as published, Roblox local time)

| Time | Event |
|---|---|
| Oct 27 14:00 | Consul's streaming feature (adopted incrementally for months) enabled for a traffic-routing service, whose node count was also raised 50% ahead of year-end traffic. |
| Oct 28 13:37 | Vault degraded; one Consul server at high CPU; KV write p50 at 2 s instead of under 300 ms. Theory 1, bad hardware: a node replaced. |
| 16:35 | Players drop to 50% of normal, then a full outage: Consul is discovery, health checks, locking and KV for everything, and Nomad and Vault depend on it. |
| By 19:00 | Theory 2, load: cluster moved to 128-core machines with faster NVMe. No improvement. |
| Oct 29 02:00 to Oct 30 02:00 | Two return attempts: reset from a snapshot behind iptables; then non-essential Consul usage disabled, services scaled to single digits, health checks from 60 s to 10 min. Each time Consul degraded again. |
| Oct 30 12:00 to 20:00 | Profiles point at streaming. Disabled; at 15:51 KV write p50 falls to 300 ms. Some leaders still slow; they are kept from staying elected. |
| Oct 30 20:00 to Oct 31 05:00 | The caching system (normally around 1 billion requests per second) redeployed from scratch, hitting stale Consul KV data, a bad node and tooling never built for bootstrapping. |
| Oct 31 10:00 to 16:45 | Players re-admitted by **DNS steering** in roughly 10% increments while watching database and cache load. Fully up at 16:45: **73 hours**. |

**Root cause.** Two issues inside Consul. (1) Under very high read *and* write load, the
streaming implementation concentrated contention on a single Go channel, blocking writes (worse on
the dual-socket NUMA machines). (2) BoltDB, which stores Consul's Raft log, never shrinks: freed
pages go on a freelist that is rewritten on every commit. Roblox's analysis showed a 4.2 GB log
store holding only 489 MB of data, with a 7.8 MB freelist, so each Raft append of 16 kB or less
also wrote a 7.8 MB freelist to disk: roughly 490 bytes or more for every useful byte.

**Why it got worse**
- **One Consul cluster for all workloads**: a shared single point of failure.
- **Telemetry depended on Consul**, so the tools to diagnose Consul were degraded by Consul.
- **Plausible but wrong theories** (hardware, load) each cost hours; Roblox later concluded the
  bigger machines had potentially hurt stability.
- **Cold start of a system designed for steady state**: caches and tooling had never bootstrapped
  from zero.

**How it was fixed / what changed.** Streaming disabled; BoltDB compacted; telemetry made
independent of what it monitors; a second, geographically distinct data center and multiple
availability zones; critical services on dedicated Consul clusters; data moved off Consul KV and
obsolete KV deleted; an upgrade to bbolt (no unbounded freelist growth); cache deployment
redesigned to start from zero; Nomad improvements for large turn-ups.

**Concepts.** A consensus cluster serialises writes through one leader and its log:
[`consensus`](../consensus/) §6, 8 and 10. Storage-engine free-space management and write
amplification: [`storage_engines`](../storage_engines/) §10. Telemetry independence:
[`observability`](../observability/) §13.

**Lesson you can say in an interview.** "A coordination service's blast radius is everything that
depends on it: split it by workload, keep observability off it, and rehearse a cold start of the
whole stack including caches."

**Source.** Daniel Sturman et al., "Roblox Return to Service 10/28-10/31 2021", Roblox, January
2022, [about.roblox.com](https://about.roblox.com/newsroom/2022/01/roblox-return-to-service-10-28-10-31-2021).

---

## 17. AWS: network congestion sustained by retries (2021-12-07)

Also in [`../reliability/`](../reliability/) and [`../estimation/`](../estimation/) as a
metastable retry storm. Here: the **control plane vs data plane** split it revealed.

**What happened** (times PST)

| Time | Event |
|---|---|
| 07:30 | An automated activity to scale a service on the main AWS network triggered unexpected behaviour from many clients on the **internal network** (monitoring, internal DNS, authorization, parts of the EC2 control plane). The surge overwhelmed the devices between the networks; errors caused more retries; congestion persisted. |
| 07:33 | EC2 API errors begin; support case creation impaired until 14:25. |
| 08:22 | Service Health Dashboard updates working (congestion had impaired its failover to a standby region). |
| 09:28 | Internal DNS moved off the congested paths: partial relief. |
| 12:35 | EventBridge delivery disabled to cut load (re-enabled 14:35). |
| 13:34 / 14:22 | Congestion much improved / all network devices recovered. |
| 14:40 to 18:40 | EC2 launches recover; STS, API Gateway, Fargate and EventBridge work through backlogs and recycling. |

**Root cause.** A latent issue in the internal clients' back-off, in production for years, was
exposed by the scaling activity: clients did not back off as designed, so retries kept the devices
saturated after the initial surge.

**Why it got worse**
- **Monitoring was on the congested path** (operators worked from logs), and **deployment systems
  ran on the internal network**.
- **Deliberate caution**: most customer workloads were fine and had to stay so.
- **Recovery backlogs**: API Gateway hosts needed recycling via the impaired EC2 APIs; Fargate had
  a backlog of tasks to start.

**The control plane / data plane lesson.** AWS listed what kept working: running EC2 instances,
existing load balancers, Route 53 answers, direct S3 and DynamoDB access. What failed were control
planes (launch, describe, register, change DNS) and anything needing the internal network.
Architectures that only needed the data plane rode it out.

**How it was fixed / what changed.** The triggering scaling activities disabled until remediations
shipped; a fix for the back-off issue; network configuration to protect the devices; API Gateway
changes to stay healthy without the internal network; a new Service Health Dashboard and a support
system running across multiple regions.

**Concepts.** Retry amplification, budgets and jitter: [`reliability`](../reliability/) §3.
Metastability: [`reliability`](../reliability/) §7. Static stability:
[`reliability`](../reliability/) §14. Queues near 100% utilisation:
[`estimation`](../estimation/) §6.

**Lesson you can say in an interview.** "Design so that the data plane keeps serving with the
control plane down (static stability), and treat client back-off as a feature you test under real
congestion, because untested back-off is no back-off."

**Source.** AWS, "Summary of the AWS Service Event in the Northern Virginia (US-EAST-1) Region",
10 December 2021, [aws.amazon.com/message/12721](https://aws.amazon.com/message/12721/).

---

## 18. Atlassian: a cleanup script deleted 883 customer sites (2022-04-05)

**What happened** (times UTC)

| Time | Event |
|---|---|
| Before | After integrating the acquired "Insight - Asset Management" app into Jira Service Management, Atlassian needed to delete the legacy standalone app from customer sites with an existing script. A first production run on 30 sites worked (its IDs had been gathered correctly). |
| 5 Apr 07:38 to 08:01 | The next run was given **site IDs instead of app IDs**. The API accepted both and deleted whatever the ID referred to: **883 sites (775 customers)**, one after another, with no warning signal. |
| 08:17 / 08:53 | Major incident declared / script identified as the cause (not a cyberattack). |
| 8 Apr / 18 Apr | First customers restored / all sites restored. |

No customer lost more than five minutes of data (RPO met) and over 99.6% of customers were
unaffected, but some were out for up to 14 days (RTO missed).

**Root cause.** A communication gap between the team requesting the deletion and the team running
it, plus an API that accepted either kind of identifier and assumed the caller was right. Peer
review checked which endpoint the script called, not what the IDs referred to.

**Why it got worse**
- **A site is not a row**: it spans many services and stores (identity, metadata, product
  databases, apps). Atlassian could restore any single store to a point in time, but **had no
  automated way to restore many sites across all products at once**.
- **Customer contact data was deleted too**, so affected customers could not file tickets.
- **Hard delete in the normal path**: no soft-delete stage to undo within minutes.

**How it was fixed / what changed.** Universal soft deletes (customer data must go through soft
delete, with staged rollout and tested rollback); accelerated DR automation for multi-site,
multi-product restores with regular large-scale exercises; a revised large-incident process; a
communications playbook, including backup of key contacts.

**Concepts.** Multi-tenant data spread across services, and what restoring "one tenant" means:
[`architecture`](../architecture/) §9. RTO vs RPO and DR drills:
[`reliability`](../reliability/) §15. Typed, unambiguous identifiers and dangerous
operations in APIs: [`api_design`](../api_design/) §2.

**Lesson you can say in an interview.** "Meeting RPO is not enough; test RTO for the realistic
disaster, which is often an operator deleting many tenants, and make destructive APIs typed,
soft by default and progressively rolled out."

**Source.** Atlassian, "Post-Incident Review on the Atlassian April 2022 outage", 29 April 2022,
[atlassian.com](https://www.atlassian.com/blog/how-we-build/post-incident-review-april-2022-outage).

---

## 19. CrowdStrike: a content update crashed Windows hosts (2024-07-19)

**What happened** (times UTC)

| Time | Event |
|---|---|
| Feb to Apr 2024 | A new sensor capability (an IPC Template Type) and later template instances shipped as Rapid Response Content without incident. |
| 19 Jul 04:09 | A Rapid Response Content update (Channel File 291) went to Windows hosts on Falcon sensor 7.11 and above. A Content Validator bug let one of two new template instances pass despite problematic content. Hosts that loaded it crashed (blue screen), and because the sensor loads at boot many crashed again on restart. Mac and Linux were unaffected. |
| 05:27 | Update reverted; hosts coming online later were not affected. |
| Days after | Affected machines generally needed hands-on fixes (boot into recovery or safe mode, remove the file), harder with BitLocker. Microsoft estimated about 8.5 million Windows devices affected, under 1% of all Windows machines; airlines, hospitals, banks and broadcasters were visibly disrupted. |

**Root cause.** Per CrowdStrike's root-cause analysis, the sensor expected 20 input fields while
the update provided 21; the mismatch caused an out-of-bounds memory read in the Content
Interpreter, inside a kernel-mode component, so the exception could not be handled gracefully and
the operating system crashed.

**Why it got worse**
- **Content was treated as data, not code**: Rapid Response Content went to the whole eligible
  fleet at once, while sensor *code* releases were staged.
- **The validator was the only gate, and it had a bug**; no canary group crashed first.
- **Kernel-level failure**: no process boundary to contain the fault.
- **The fix could not reach hosts that could not boot**: recovery depended on the system that was
  down, times millions of machines.

**How it was fixed / what changed.** CrowdStrike committed to: more testing of Rapid Response
Content (local developer, update and rollback, stress, fuzzing, fault injection, stability,
content-interface); more Content Validator checks; better error handling in the Content
Interpreter; a **staggered deployment** starting with a canary, monitored between stages; and
**customer control** over when and where these updates deploy.

**Concepts.** Staged rollouts for config and content, bake time and automatic halt:
[`reliability`](../reliability/) §13. Blast radius: [`architecture`](../architecture/)
§10. Fault isolation boundaries (bulkheads): [`reliability`](../reliability/) §5.

**Lesson you can say in an interview.** "Anything that changes behaviour in production is a deploy
and gets a canary, even if it is called data; and if a bad change can stop the target from
receiving the fix, the rollout must be slower, because rollback is not available."

**Source.** CrowdStrike, "Falcon Content Update Preliminary Post Incident Report", July 2024,
[crowdstrike.com](https://www.crowdstrike.com/en-us/blog/falcon-content-update-preliminary-post-incident-report/);
CrowdStrike, "Executive Summary: Root Cause Analysis, Channel File 291", August 2024; Microsoft's
estimate of affected devices, Microsoft blog, 20 July 2024.

---

## Patterns across outages

Read 19 postmortems in a row and the same shapes repeat. Most large outages are a **trigger**
(often a routine change), **amplifiers** that make it large (retries, global rollout, health
checks, automation; countered by cells, staged rollout, retry budgets, fail-open checks), and
**recovery obstacles** that make it long (tools that depend on the outage, cold caches, slow
restores; countered by out-of-band access, static stability and DR drills).

### The metastable loop

A trigger pushes a system past capacity; a **sustaining effect** keeps it there after the trigger
is gone. Facebook 2010, DynamoDB 2015 and AWS 2021 followed it, and all three ended only by
**removing load from outside the loop** (site off, metadata requests paused, traffic moved).

```mermaid
flowchart TD
    TR["Trigger<br/>network blip, bad value, scaling event"] --> SL["Service slows<br/>latency near the client timeout"]
    SL --> TO["Requests time out or fail"]
    TO --> RT["Clients retry, re-query,<br/>delete cache entries, re-register"]
    RT --> LD["Offered load rises above capacity"]
    LD --> SL
    LD --> GP["Goodput falls even<br/>after the trigger is gone"]
    BR["Break the loop:<br/>retry budgets, jitter, load shedding,<br/>pause clients, admission control"] -.-> RT
    BR -.-> LD
```

### The recovery dependency cycle

The second shape: **the tools you need to recover depend on the thing that failed.**

```mermaid
flowchart LR
    SVC["Failing system<br/>network, DNS, S3, Consul, edge"]
    MON["Monitoring and dashboards"]
    ACC["Operator access<br/>SSO, VPN, badges, Access"]
    DEP["Deploy and config tooling"]
    STAT["Status page and support"]
    SVC --> MON
    SVC --> ACC
    SVC --> DEP
    SVC --> STAT
    MON -->|"blind diagnosis"| SLOW["Longer outage"]
    ACC -->|"cannot log in"| SLOW
    DEP -->|"cannot push the fix"| SLOW
    STAT -->|"customers in the dark"| SLOW
```

### The pattern table

| Failure pattern | Incidents here | Design principles that prevent or contain it | Modules |
|---|---|---|---|
| **Config, content or rule changes pushed globally** | Cloudflare 2019 (WAF rule), Fastly 2021 (customer config), CrowdStrike 2024 (content file), Google 2019 (maintenance automation), Facebook 2010 (config value) | treat config as code: validation that runs the real consumer, canary, staged rollout by cell with bake time and automatic halt, a separate drilled emergency path, kill switches | [`reliability`](../reliability/) §13, [`architecture`](../architecture/) §10 |
| **Retry storms and metastable failures** | Facebook 2010, DynamoDB 2015, AWS 2021, Facebook 2021 (30x resolver load) | retry budgets, exponential backoff with jitter, client back-off tested under load, load shedding, circuit breakers, timeouts well above normal latency, "pause clients" levers | [`reliability`](../reliability/) §3, §4, §6, §7 |
| **Dependency cycles in recovery, monitoring and comms** | S3 2017, Cloudflare 2019, Kinesis 2020, Slack 2021, Facebook 2021, Roblox 2021, AWS 2021, Atlassian 2022, CrowdStrike 2024 | out-of-band access, monitoring in a separate failure domain, multi-region status page, break-glass procedures drilled regularly, dependency graphs reviewed for cycles | [`observability`](../observability/) §13, §14, [`reliability`](../reliability/) §15 |
| **Cold caches, thundering herds and cold starts** | Slack 2021 (cold clients), Roblox 2021 (cache bootstrap, 10% DNS ramp), Facebook 2021 (power and caches), Kinesis 2020 (a few hundred servers per hour), GitHub 2018 (5M webhook backlog), S3 2017 (dependent backlogs) | capacity for cold-cache days, request coalescing, warm-up and slow start, admission control and gradual re-admission, drain backlogs at a controlled rate, rehearsed cold starts | [`caching`](../caching/) §9, §10, [`networking`](../networking/) §10, [`messaging`](../messaging/) §7 |
| **Control plane coupled to data plane** | AWS 2021 (data plane survived), Google 2019 (control plane loss withdrew routes), Cloudflare 2020 (etcd read-only triggered DB failover), Kinesis 2020 (shard map) | static stability: the data plane keeps serving on last-known-good state; persist config locally; control-plane failure must not trigger data-plane action | [`reliability`](../reliability/) §14, [`architecture`](../architecture/) §10 |
| **Capacity limits crossed by growth** | Kinesis 2020 (threads per peer), DynamoDB 2015 (membership size), S3 2017 (restart time), Slack 2021 (TGW packet rate, open files, quotas), GitLab 2017 (`max_connections`), Roblox 2021 (BoltDB freelist) | monitor per-host resources vs fleet size and per-request work size, not only rates; cells cap $N$; headroom; load-test scale-up paths and cold restarts at today's size | [`estimation`](../estimation/) §12, [`architecture`](../architecture/) §10 |
| **Single points of failure inside "redundant" systems** | Roblox 2021 (one Consul cluster), S3 2017 (index subsystem), GitLab 2017 (one primary), Facebook 2021 (all DNS sites withdraw together), Cloudflare 2020 (gray failure in a redundant pair) | independent failure domains, cells and shuffle sharding, health checks that fail open when everything looks unhealthy, testing partial and gray failures | [`reliability`](../reliability/) §12, §14, [`consensus`](../consensus/) §12 |
| **Automation that amplifies** | GitHub 2018 (cross-region failover), Cloudflare 2020 (eager promotion), Slack 2021 (autoscaling and health checks), Google 2019 (maintenance across locations), Facebook 2010 (self-repair) | rate-limit automation, cap how much capacity or how many domains it may touch at once, require corroborating signals, human approval for cross-region moves | [`reliability`](../reliability/) §12, §13, [`replication`](../replication/) §3 |
| **Human error enabled by tooling** | S3 2017 (typo), GitLab 2017 (wrong host), Atlassian 2022 (wrong IDs), Facebook 2021 (audit tool bug), Knight 2012 (manual deploy) | tools with floors, rate limits and dry runs; typed IDs; soft delete; environment-obvious prompts; automated, verified deploys; two-person rule for destructive bulk actions | [`principal`](../principal/) §14, [`api_design`](../api_design/) §2 |
| **Backups and DR that were never really tested** | GitLab 2017 (no working backup), GitHub 2018 (full-cluster restore never needed before), Atlassian 2022 (no bulk restore), Roblox 2021 (no from-zero bootstrap) | automated restore tests with an owner, PITR, RTO measured for realistic disasters (bulk tenant deletion, region loss), game days | [`reliability`](../reliability/) §15, [`storage_engines`](../storage_engines/) §5 |
| **Latent bugs and dead code** | Knight 2012 (Power Peg), Fastly 2021, AWS 2021 (back-off path), Kinesis 2020 (Cognito buffering), CrowdStrike 2024 (validator), Cloudflare 2019 (removed CPU guard) | delete dead code, never reuse flags, fuzzing and fault injection, chaos experiments that exercise error paths | [`reliability`](../reliability/) §13, §15 |
| **Clocks and leap seconds** | Linux 2012, Cloudflare 2017 | monotonic clocks for durations, logical clocks for order, leap smearing, tests with clock skew and steps | [`replication`](../replication/) §9, [`consensus`](../consensus/) §13 |

### What the remediation lists have in common

Few action items are "fix the bug"; most change the *shape* of the system so the next unknown bug
is smaller: staged rollouts for anything that changes behaviour; cells and partitioned control
planes; static stability; retry discipline and shedding as tested features; independent
observability and out-of-band access; guard rails on operator tools; headroom and alarms on hidden
dimensions; and rehearsed recovery (restores, cold starts, storm drills).

---

## How to use postmortems in a system-design interview

Staff+ interviewers listen for whether you have operated systems, not just drawn them. An outage
reference is strong evidence *if* it is tied to a mechanism in your design; name-dropping without
the mechanism is weak, and a mechanism without the name is still fine.

### When to bring one up

| Moment in the interview | Natural hook | Incident to cite |
|---|---|---|
| Discussing retries between services | "Retries need a budget and jitter, or they sustain the overload." | AWS 2021, DynamoDB 2015 |
| Adding a cache in front of a database | "What happens when this cache is empty? Cold start is a capacity requirement." | Slack 2021, Roblox 2021, Facebook 2010 |
| Choosing how config or feature flags reach servers | "Config gets the same canary as code." | Cloudflare 2019, CrowdStrike 2024, Fastly 2021 |
| Multi-region and failover | "Automatic failover within a region; cross-region is a deliberate decision, because async replication loses the last writes." | GitHub 2018 |
| A coordination service (ZooKeeper, etcd, Consul) | "One cluster per workload class; nothing in the observability path depends on it." | Roblox 2021, Cloudflare 2020 |
| Health checks and load balancing | "If every backend fails the check, fail open; never withdraw 100%." | Facebook 2021, Slack 2021 (panic mode) |
| Control plane vs data plane | "The data plane must keep serving if the control plane is down." | AWS 2021, Google 2019 |
| Fleet growth and gossip or mesh designs | "Per-peer state is $O(N^2)$; cells cap $N$." | Kinesis 2020 |
| Backups, deletes, multi-tenant admin tools | "Soft delete, PITR, and a tested RTO for bulk tenant restore." | GitLab 2017, Atlassian 2022 |
| Deploys and versioning | "Mixed versions run during every rollout; flags must not change meaning." | Knight 2012 |
| Leases, TTLs, timestamps | "Durations from monotonic clocks; leap seconds are smeared." | Cloudflare 2017, Linux 2012 |

### How to say it (the 20-second pattern)

Use **mechanism, incident, decision**:

1. *Mechanism*: "Health-based withdrawal is right for one bad site but can remove everything if
   all sites fail the same check."
2. *Incident*: "That is roughly what happened to Facebook's DNS in October 2021."
3. *Decision*: "So my edge withdraws a location only if at least N others are still healthy, and
   it fails open otherwise."

Then move on; the interviewer will ask if they want depth. Never invent details: "as I recall from
AWS's summary" is fine, made-up numbers are not.

### What principal-level use looks like

- **Generalise to the class, not the instance.** Not "Cloudflare had a bad regex" but "any
  globally distributed rule engine needs bounded per-request work and staged rollout".
- **Ask about recovery, not just failure.** "How long does a cold restart of the metadata tier
  take at today's size, and when did we last do one?" (S3 2017). Most long outages are long
  because of recovery obstacles, not because the trigger was large.
- **Look for the sustaining effect.** In a failure-mode review, ask "if the trigger disappears
  after 5 minutes, does the system come back by itself?" That one question catches most
  metastable designs.
- **Find dependency cycles before they find you.** Draw what monitoring, deploy, auth and the
  status page depend on; any arrow back into the system they observe is a finding.
- **Cost the defence.** Cells, canaries and out-of-band networks cost money and velocity; say what
  you would accept ("a canary stage slows rule deploys, so we keep a separately drilled emergency
  path for active attacks", which is exactly Cloudflare's 2019 compromise).

### Reading a postmortem yourself

For each new one, write down: the trigger (usually a change); what amplified it from local to
global; what sustained it after the trigger stopped; how long detection, diagnosis, mitigation and
recovery each took (the longest phase says where to invest); what recovery depended on; and which
action items change the shape of the system rather than fix one bug. After ten, it is instinct.

For incident response and blameless postmortems (roles, severity, writing one), see
[`../observability/`](../observability/) §14; for pre-mortems and design-review
checklists, see [`../principal/`](../principal/) §14.
