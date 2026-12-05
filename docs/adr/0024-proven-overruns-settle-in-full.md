# ADR 0024 — A proven outcome settles its actual size, marked as an overrun

**Status** · Accepted

Amends [ADR-0012](0012-consumer-run-budgets.md).

## Context

ADR-0012 gives every root run a frozen byte budget. Each activity attempt
reserves result and evidence bytes against it when it is claimed
(`activity_attempt_resource_reservations`). The reservation is settled once,
with what the attempt actually used, and the root's `run_resource_budgets`
row is charged in the same transaction. An attempt whose usage is unknown
(its worker vanished after dispatch) keeps its reservation `uncertain`. An
uncertain reservation still holds capacity: nothing more is claimed against
it until it settles.

A worker completion must fit its reservation. Since the fix for
oversized completions, a result over the reservation is refused, and the
worker fails the activity with `result_exceeds_reservation`. That is right:
the worker can still decline to commit a result it holds.

A **proven outcome** is different. Reconciliation accepts an outcome after
the fact, from durable terminal evidence (`accept_reconciled_outcome`,
called by `extension::reconcile_recovered_activities`). The effect has
already happened, and its result is the evidence's content. Today the
settlement only matches a row when the proof fits the reservation, but the
acceptance commits either way. A proof over its reservation therefore:

- completes the activity, and the workflow resumes with the result;
- leaves the reservation `uncertain` for good, so it holds capacity that
  is never returned;
- never charges the run for what the effect produced.

The engine's red test, "a proven outcome larger than its reservation
settles what it actually consumed", shows all three on `master`.

The same bound applies in `activity_repository::reconcile_resource`. That
is the public operation a consumer calls to settle an uncertain reservation
with usage it measured itself. A reported result or evidence size over the
reservation is refused as `conflict`, with the same outcome: the
reservation stays `uncertain` for good.

Options considered:

1. **Refuse a proof over its reservation.** The activity would stay in
   `reconciliation_required` for good, and so would its run. The effect
   happened; refusing to record it hides a fact and stalls the run.
2. **Settle the reservation at its reserved size.** The run would be
   charged less than the effect produced, and the stored usage would be
   false.
3. **Settle the actual size, and mark the reservation as overrun.** The run
   is charged what was produced. The overrun stays visible to an operator
   and to a consumer reading the reservation.

## Decision

Adopt option 3.

- **A proven outcome settles its actual result and evidence size.**
  `accept_reconciled_outcome` no longer bounds the settlement by the
  reservation. The reservation becomes `settled`, and the root's budget is
  charged in full, in the same transaction as the acceptance.
- **`reconcile_resource` does the same for result and evidence bytes.**
  The caller reports usage of an effect that already happened. Input bytes
  stay bounded: an attempt's input is known, and reserved in full, before
  it runs, so a larger input figure is a caller error and is still refused.
- **The overrun is recorded.** A new column,
  `activity_attempt_resource_reservations.overran` (0 or 1, default 0), is
  set when the settled result or evidence exceeds what was reserved. The
  reservation read (`activity_repository::resource_reservation`) exposes it
  as `overran_`.
- **A worker completion stays bounded.** Only reconciliation, which records
  what already happened, may settle above a reservation.
- **No new admission rule.** If an overrun takes the run's usage past its
  ceiling, the next claim that needs capacity is refused as ADR-0012
  already defines: the activity fails with `resource_exhausted`, and so
  does the run. A ceiling is a limit on admission; it cannot undo an effect
  already admitted.

Migration 0007 adds the column, as a reversible pair. Its down migration
drops the column. The settled usage stays; only the marker is lost. Replay
doesn't read reservations, so no engine version changes.

## Consequences

- An effect proven after a crash always settles, so its reservation returns
  its capacity, and other attempts of the run can be claimed again.
- A run's recorded usage is the truth even when an effect overran, and the
  overrun is visible per attempt.
- Usage may now exceed a ceiling. Anything that assumed `used <= ceiling`
  must treat a ceiling as an admission limit only. The store has no such
  check constraint, and claim admission already refuses once nothing
  remains.
- A consumer of `reconcile_resource` that relied on the refusal to detect a
  wrong usage figure no longer gets it for result and evidence bytes. It
  must report what was measured.
- Centurion's embedded copy of the engine made the same change for its
  `accept_reconciled_outcome` (task 6942, migration 0036, commit `f35f03bc`
  on `task/1047-process-supervision`). It left `reconcile_resource`
  unchanged.

## References

- `src/store/activity.cpp`: `accept_reconciled_outcome`,
  `reconcile_resource`, `resource_reservation`. `src/store/api.cppm`:
  `activity_attempt_resource_reservation`.
- `src/extension/extension.cpp` (`reconcile_recovered_activities`).
- `migrations/0001_engine_core.up.sql`: the reservation table and its
  settlement trigger.
- [ADR-0012](0012-consumer-run-budgets.md): run budgets and
  `resource_exhausted`.
- The fix for oversized worker completions:
  [centurion-engine#73](https://github.com/locumipsum/centurion-engine/pull/73).
- [PR #21 assessment](https://github.com/locumipsum/centurion/blob/docs/pr-21-assessment/docs/assessments/2026-12-05-pr-21-process-supervision.md#2-belongs-in-centurion-engine),
  which found the gap.
