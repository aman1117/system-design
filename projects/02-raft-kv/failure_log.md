# Failure log

Every failure found by the load test, the nemesis, the checker or by reading logs goes here,
and **every entry gets a reproduction and a regression run** (a seed + nemesis schedule that
the project's `run` program replays on every change). A failure you cannot reproduce is a lead,
not a fix: keep it `open` until you can.

| # | First seen | Source (load test / nemesis / checker / logs) | Category | Reproduction (seed, schedule, command) | Frequency | Symptom | Root cause | Fix | Regression run added | Status |
|---|------------|-----------------------------------------------|----------|----------------------------------------|-----------|---------|------------|-----|----------------------|--------|
| 1 | YYYY-MM-DD | | | | | | | | | open |

**Categories to start from:** lost acknowledged write · stale read · lost update ·
duplicate processing · ordering violation · split brain (two leaders acting) ·
unknown outcome treated as failure · election storm · livelock / no progress ·
torn write or missing `fsync` · recovery bug (crash during recovery) · clock-skew bug ·
retry storm · metastable overload · unbounded queue or memory · slow recovery ·
hot key / hot partition · timeout too short or too long · checker bug ·
load-generator bug (coordinated omission) · configuration error.

**Severity rule of thumb:** anything the checker flags (a correctness violation) outranks
any latency problem. Fix correctness first, then availability, then latency, then cost.
