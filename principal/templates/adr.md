# ADR-\<number>: \<short decision title, imperative, e.g. "Use Postgres for the payments ledger">

> **Status:** proposed / accepted / deprecated / superseded by ADR-\<n> · **Date:** \<date>
> **Deciders:** \<names/roles> · **Consulted:** \<teams> · **Door type:** one-way / two-way

An Architecture Decision Record captures *one* decision, the context that forced it and the
consequences you accepted, so that someone joining in two years understands why the system is
the way it is. ADRs are immutable: to change a decision, write a new ADR that supersedes this one.
Aim for one page.

## Context

The forces at play, stated as facts and numbers: requirements, constraints, current scale and
expected growth, team skills, deadlines, what we tried before. No solution yet.

## Decision

"We will \<decision>." One paragraph. Include the scope (which services/teams it applies to).

## Options considered

| Option | Summary | Key pro | Key con |
|---|---|---|---|
| \<chosen> | | | |
| \<alternative 1> | | | |
| \<alternative 2> | | | |

Decision-matrix weights and the flip point, if one was used (see `principal/tradeoff_matrix.hpp`):
"\<chosen> wins unless \<criterion> is weighted above \<value>."

## Consequences

- **Positive:** what gets easier.
- **Negative / accepted costs:** what gets harder, what we pay (money, latency, lock-in, skills).
- **Follow-ups:** work this decision creates (migrations, runbooks, training).

## Revisit when

Concrete, observable triggers: "write QPS above 20k sustained", "a second region is required",
"vendor price rises above \$X/month", "the owning team changes".
