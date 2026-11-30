# ADR 0003 — Generic run ownership

**Status** · Accepted (owner decision, 2026-11-29; store split D2)

## Context

Centurion authorizes run control and interactions through two arms
(Centurion ADR-0018, ADR-0019, ADR-0057). A console may control or answer
for a run only through a durable `console_run_links` row of its
`console_sessions`; a bundle-admitted run is controlled by the principal on
its `bundle_run_admissions` row. Two schema triggers make the arms mutually
exclusive. The engine's own store code joins the console tables to check
this, its request types carry `console_session_id`, interaction paging works
only through a console, and `interactions.session_id` references Centurion's
`agent_sessions` ([store split map](../store-split-map.md), X5, X6, X14,
X16, X22). Both production callers pass a null `session_id`.

## Decision

The engine owns a generic ownership record and checks it inside its own
transaction.

- A new engine table, `run_owners(run_id, principal, lineage_kind,
  lineage_ref)`. `lineage_kind` is an opaque consumer-defined label (for
  Centurion: `console` or `bundle`); `lineage_ref` is an opaque reference
  (a console session id, a bundle admission id). A run has owners of exactly
  one `lineage_kind`, enforced in the schema, which replaces the two
  mutual-exclusion triggers.
- The engine writes the owner row when it admits a bundle run. A consumer
  writes owner rows through engine operations
  ([ADR-0004](0004-composable-engine-transactions.md)), for example when
  Centurion links a run to a console.
- Run control, interaction paging and interaction answers take
  `(principal, optional lineage_ref)` and are authorized against
  `run_owners` in the same transaction as the change. Interaction paging is
  owner-scoped, so a bundle-admitted run's interactions can be paged too.
- `interactions.session_id` and its lineage trigger leave the engine schema.
  An interaction may carry an opaque, nullable `requester_ref` with no
  foreign key; a consumer that wants it validated adds its own trigger.

**Clarified while implementing (P2a, 2026-11-29).** `lineage_ref` is
nullable, and it selects the arm: a request that names a `lineage_ref`
matches only owner rows with that ref (Centurion's console arm, ref = the
console session); a request that names none matches only rows without one
(the bundle arm). This keeps Centurion ADR-0057's rule that the two bases are
never a fallback chain, with nothing console-specific in the engine.

**Clarified while implementing (P2c, 2026-11-29).** Run control and
interaction answers authorize the scope of their request identity as the
principal, as Centurion authorized the ledger principal; authorization runs
on every call, replays included. Owners are added through
`run_control_repository::add_owner`, which composes into the caller's
transaction (ADR-0004) and treats a repeated owner as a no-op.

## Consequences

- No engine code or schema refers to console or agent-session tables.
- Centurion keeps `console_run_links` for its console behaviour and writes the
  matching owner row in the same transaction. The P5 migration backfills
  `run_owners` from `console_run_links` and `bundle_run_admissions`.
- Authorization stays inside the writer transaction, which ADR-0018's safe
  quiescence relies on.

## References

- Centurion ADR-0018, ADR-0019, ADR-0047, ADR-0057.
- [Store split map](../store-split-map.md), sections 2.1 and 2.3.
