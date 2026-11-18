# System-design interview scorecard

Fill this in right after a mock interview (as the candidate, the interviewer, or both).
Score each signal 1–4 using the anchors, write the *evidence* (what was said or drawn, with the
minute), then run `python principal/mock_interview.py --grade s1,s2,s3,s4,s5,s6,s7` for the
level signal. Evidence beats adjectives: "picked fan-out on write after computing 231k
inserts/s at minute 14" is useful; "good trade-offs" is not.

> **Problem:** <interviews/NN-name.md> · **Format:** 45 / 60 min · **Date:** <date>
> **Interviewer:** <name> · **Candidate:** <name> · **Target level:** senior / staff / principal

Anchors: **1** missed or needed rescue · **2** adequate with prompting · **3** solid without
prompting · **4** insightful: changed the framing of the problem.

| # | Signal | Score (1–4) | Evidence (minute: what happened) | Senior bar | Staff bar | Principal bar |
|---|---|---|---|---|---|---|
| 1 | Scope & requirements | | | 3 | 3 | 4 |
| 2 | Handling ambiguity | | | 2 | 3 | 4 |
| 3 | Trade-offs | | | 2 | 3 | 4 |
| 4 | Technical depth | | | 3 | 3 | 3 |
| 5 | Communication | | | 3 | 3 | 4 |
| 6 | Drive / ownership of the clock | | | 2 | 3 | 4 |
| 7 | Operability & cost | | | 2 | 3 | 4 |

## Time check

| Phase | Budget (45 / 60) | Actual start–end | Over/under |
|---|---|---|---|
| Clarify & scope | 5 / 7 | | |
| Estimate & SLOs | 4 / 5 | | |
| API & data model | 6 / 8 | | |
| High-level design | 10 / 12 | | |
| Deep dives | 15 / 20 | | |
| Wrap-up: failures & evolution | 5 / 8 | | |

## Red flags observed (tick any)

- [ ] Started drawing before agreeing on scope or scale
- [ ] Numbers estimated but never used for a decision
- [ ] Chose a technology by name without the property that mattered
- [ ] Deep-dived an easy component; skipped the hard one
- [ ] No failure modes discussed before the last two minutes
- [ ] Ignored or argued with an interviewer hint instead of engaging
- [ ] Could not say what they would do differently at 10x or with a smaller team

## Summary

- **Strongest moment:**
- **Biggest gap (one sentence, actionable):**
- **Drill before the next mock:** <e.g. "estimation chain in < 4 minutes", "state trade-offs with the X/A/B/C/D template">
- **Hire signal at target level:** strong no / no / lean no / lean yes / yes / strong yes
