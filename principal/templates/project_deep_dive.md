# Past-project deep dive: \<project name>

Many staff+ loops include a round where *you* bring the system: "tell me about the most complex
system you designed or significantly changed". There is no problem to solve, so the interviewer
grades the same signals as in a design round, but on evidence from your past: did you find the
real problem, make the hard decision with alternatives, ship it safely, and can you prove the
impact in numbers? Fill this in **before** the loop for two or three projects, then rehearse each
against the clock with `./run principal/mock_interview --deep-dive`.

> **Your role:** \<tech lead / main designer / one of N engineers> · **Team size:** \<n> ·
> **Duration:** \<months> · **When:** \<year> · **Still running?** yes / no / replaced by \<x>

## 0. Choosing the project

Pick the one where you can answer every probe below from first-hand knowledge. Prefer, in order:

1. **You made the decision** (not "we", not "my manager decided"), and it was contested.
2. **It had a hard technical core** you can draw and go three levels deep on.
3. **The impact is measurable**: before/after numbers you can state without looking them up.
4. **Something went wrong** and you can say how you found out and what you changed.

A smaller project you drove end to end beats a famous project where you owned one box.

## 1. One-sentence frame (minute 0–3)

"\<System> does \<what> for \<whom> at \<scale>; I \<role> and it was hard because \<the constraint>."

## 2. Context in numbers (minute 3–8)

| Before | Number | Source you could show |
|---|---|---|
| Scale (QPS, data size, users, events/s) | | |
| The pain (p99, error rate, cost, toil hours, incident count) | | |
| Constraints (deadline, team, budget, compliance, an existing system) | | |

What would have happened if nobody did this for a year?

## 3. Architecture and your part (minute 8–16)

- One diagram: before and after. Mark the boxes **you** designed or changed.
- Where the state lives, who owns each component, what the critical path is.
- The one-way doors in it (data model, IDs, public contracts) and why they are right.

## 4. The hard decision (minute 16–26)

| Option | How it works | Pros | Cons | Why rejected / chosen |
|---|---|---|---|---|
| \<chosen> | | | | |
| \<alternative 1> | | | | |
| \<alternative 2 or "do nothing / buy"> | | | | |

The trade-off sentence: *"\<X> gave us <A> at the cost of <B>; we accepted it because \<C>; we
would have revisited if \<D>."* Who disagreed, what their argument was, how it was resolved
(data, a prototype, a disagree-and-commit).

## 5. Execution and failure (minute 26–34)

- Rollout and migration: phases, rollback at each step, the point of no return.
- What went wrong in production, how you detected it (metric, alert, customer), time to mitigate.
- What you cut to hit the date, and whether that was right.

## 6. Impact in numbers (minute 34–40)

| Metric | Before | After | How measured |
|---|---|---|---|
| \<latency / availability / cost / throughput / toil> | | | |
| \<business metric it moved, if any> | | | |

Quantifying impact well: state the baseline and the measurement window; attribute honestly
("the cache cut p99 from 900 to 250 ms; half of the cost saving came from the reserved-instance
change that shipped the same quarter"); convert to money or people-time when you can
(\$/month, engineer-hours/week of toil, incidents/quarter); say what you could not measure.

## 7. Reflection (minute 40–45)

- What you would do differently today, and what you would not build again.
- What changes at 10x, and what the system looks like a year or two later.
- What it changed for the team or organization (a standard, a platform, a practice).

## The probes, and what a strong answer contains

| Probe | Strong answer contains |
|---|---|
| "What exactly did *you* do?" | Your decisions by name; credit to others by name; no "we" for your own choices. |
| "What alternatives did you reject?" | Two real options with numbers, not straw men; when you would choose them. |
| "Who disagreed?" | The opposing argument stated fairly, how it was resolved, what you learned. |
| "How do you know it worked?" | A metric, its baseline, the window, the attribution caveat. |
| "What went wrong?" | A specific incident with detection, impact and the fix; no "nothing". |
| "What would you change?" | A concrete reversal with the trigger that would have told you earlier. |
| "What if it were 10x bigger?" | The first component to break and the fix, with a number. |

## Red flags

- [ ] Could not say which part was personally theirs
- [ ] No numbers before or after, or numbers that were not theirs to claim
- [ ] Only one option was ever considered
- [ ] "Nothing went wrong"
- [ ] Blamed other teams for every problem
- [ ] Could not go deeper than the boxes when probed on the hard part
