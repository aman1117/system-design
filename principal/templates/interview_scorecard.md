# System-design interview scorecard

Fill this in right after a mock interview (as the candidate, the interviewer, or both).
Score each signal 1–4 using the anchors, write the *evidence* (what was said or drawn, with the
minute), then run `./run principal/mock_interview --grade s1,s2,s3,s4,s5,s6,s7` for the
level signal. Evidence beats adjectives: "picked fan-out on write after computing 231k
inserts/s at minute 14" is useful; "good trade-offs" is not.

> **Problem:** \<interviews/NN-name.md> · **Format:** 45 / 60 min · **Date:** \<date>
> **Interviewer:** \<name> · **Candidate:** \<name> · **Target level:** senior / staff / principal

Anchors: **1** missed or needed rescue · **2** adequate with prompting · **3** solid without
prompting · **4** insightful: changed the framing of the problem. A 4 is rare and specific: use
the per-signal anchor below, and do not give a 4 for "a very good 3".

| # | Signal | Score (1–4) | Evidence (minute: what happened) | Senior bar | Staff bar | Principal bar |
|---|---|---|---|---|---|---|
| 1 | Scope & requirements | | | 3 | 3 | **4** |
| 2 | Handling ambiguity | | | 2 | 3 | 3 |
| 3 | Trade-offs | | | 2 | 3 | **4** |
| 4 | Technical depth | | | 3 | 3 | 3 |
| 5 | Communication | | | 3 | 3 | 3 |
| 6 | Drive / ownership of the clock | | | 2 | 3 | 3 |
| 7 | Operability & cost | | | 2 | 3 | 3 |

**How the bars combine** (`level_from_scores()` in `mock_interview.hpp`): senior and staff may be
one point below the bar on at most one signal if the total still meets the bar's total; staff
never on technical depth or drive. **Principal** has no
slack: 4 on scope and trade-offs, nothing below 3, **plus any two other signals at 4** (e.g.
4,3,4,3,3,4,4). Nobody reframes all seven signals in 45 minutes.

**What a 4 looks like, per signal** (write the minute next to it):

| Signal | Level-4 anchor: the observable moment |
|---|---|
| Scope & requirements | Found a requirement nobody stated (a cost ceiling, residency, an existing system to migrate from, the worst day) and it visibly reshaped the design. |
| Handling ambiguity | Named the assumption the design is most sensitive to, what changes if it is wrong, and how they would find out before building. |
| Trade-offs | Every major choice had the full sentence (A at the cost of B, because C, revisit if D), and at least one was sized to its reversibility ("two-way door, pick and move on"). |
| Technical depth | Went three levels down on the hard part (mechanism, numbers, failure and policy) and said where depth was *not* worth spending. |
| Communication | A third person could read the board cold: requirements box, numbered write path, decisions column; check-ins came with proposed defaults. |
| Drive / ownership of the clock | Chose the deep dives from the numbers, re-planned out loud when the interviewer's interest shifted, and finished every phase on time. |
| Operability & cost | Raised blast radius, the dominant monthly \$ line with its lever, and who owns and operates each part, unprompted and before minute 40. |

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
