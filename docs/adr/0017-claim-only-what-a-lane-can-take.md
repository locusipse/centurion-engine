# ADR 0017 — A claim takes only what its type's limit has room for

**Status** · Proposed

## Context

A consumer bounds how many attempts of one activity type run at once with
`extension::activity_descriptor::max_concurrent_attempts_`. media-vault
calls these lanes: gallery enumeration 2, thumbnails 2, analysis 1,
metadata 1 (use case S14).

The limit is checked only **after** the claim. Here is the sequence:

1. `activity_worker::dispatch_one` claims the oldest pending activity
   among the types this process serves (ADR-0010). The claim's `served_`
   list names every registered type, whether its lane is full or not.
2. The claim commits: an attempt row, a lease, and a resource reservation
   against the run's budget (ADR-0012).
3. When the handler adapter starts on its executor, it checks the type's
   in-memory count (`live_instances`) against the limit
   (`src/extension/extension.cpp`, around line 393).
4. If the lane is full, the attempt fails with `capacity_exhausted`
   (`{"code":"resource_exhausted","retryable":true}`) and
   `retry_after_` set to 1 s.

So a lane doesn't queue; it bounces. Each bounce costs:

- **Latency.** A bounced attempt waits a full second even if the lane frees
  within milliseconds. In the capacity-lanes example, eight 50 ms thumbnails
  in a lane of four take over a second, not 100 ms.
- **The run's attempt budget.** Every bounce is a settled attempt, and
  settled attempts count against the root run's `attempt_ceiling` (default
  16). Once the ceiling is used up, the claim fails the activity with
  `resource_exhausted` / `attempt_ceiling`, which waiting can't fix. Measured
  on 2026-12-04: 24 one-second jobs in a lane of one completed only 15 runs.
  The other 9 failed after about 16 bounces each, though nothing was wrong
  with them. Any queue longer than the ceiling, measured in seconds of
  waiting, loses work.
- **History and the process limit.** Each bounce writes an attempt, its
  failure, and a retry timer. It also holds one of the process-wide slots
  (`scheduler::limits::activities_`) while it bounces.

The other limits do queue. The process-wide limit gates dispatch, and a
run's `activity_concurrency` makes the claim return nothing while a slot is
held (`claim_next`, "A slot or bytes held by an attempt still running").
Only the per-type limit is enforced after the fact.

This changes when the engine admits concurrent work (the concurrency
topology), so it needs an ADR first.

## Decision

The claim enforces the per-type limit itself, inside its own transaction:
it doesn't claim an activity whose type already has `limit` attempts
running under this worker.

- **The limit travels with what the worker serves.** `store::served_activity`
  gains an optional `max_running_`. `activity_registry::served()` fills it
  from the registration, and the extension adapter sets it from
  `max_concurrent_attempts_`. A plain `activity_registration` without a limit
  stays unlimited, as today. The `served_` array bound to the claim becomes
  `[type, effect, limit]`, with `limit` null when unlimited.
- **The claim counts in SQL.** `claim_next` keeps a candidate only when its
  served entry has no limit, or this worker's `running` attempts of that type
  (`lease_owner = worker_id_`) are fewer than it. The count and the claim
  happen in the same `BEGIN IMMEDIATE` transaction, so two dispatches can't
  both take the last slot.
- **Everything else stays queued, in order.** An activity of a full type
  stays `pending` and is claimed, oldest first, when a slot frees. Other
  types are claimed meanwhile: a fast lane runs while a slow one is full. A
  freed slot needs no new wake source; the attempt's completion commits,
  which already wakes the scheduler.
- **The in-memory check stays, as a guard.** For one worker, the stored count
  is never lower than the live one. A claim counts in SQL before its handler
  starts. The handler's slot is released before the worker commits the row
  out of `running`. So the post-claim check can't fire for a single worker.
  It stays because two workers might share one registry. If it does fire,
  the attempt still bounces as today, and the worker logs a warning, since it
  points to a bug or an unusual composition.
- **Counted per worker, as the limit is defined.** `max_concurrent_attempts_`
  is a per-process limit. Counting rows held by `worker_id_` keeps it so,
  even with several processes on one database. A remote worker (ADR-0014)
  claims under its own session's worker ID and limits, by the same rule.

### Alternatives

- **Filter the `served_` list in memory before each claim.** This leaves out
  a full type using `live_instances`. But a claim takes its slot only once
  the handler starts on the executor, so two dispatches in one pass can both
  see the last slot free. That would need an in-memory reservation taken at
  claim time and given back on every path. It is the same count, kept by
  hand and out of step with the store. Rejected.
- **Don't count bounces against the attempt ceiling.** This fixes the lost
  work but keeps the latency, the history noise and the wasted process
  slots. A lane would still not be a queue. Rejected.
- **A store-wide per-type limit across processes.** That is a different
  limit, for a different need (a shared external quota). It would need
  per-type configuration in the database. Out of scope; a later ADR can add
  it.

## Consequences

- A lane is a queue. A job waiting behind a full lane is claimed as soon as a
  slot frees, without a one-second bounce and without using up its run's
  attempt ceiling. The 24-job measurement above completes all 24.
- A type with a limit no longer writes bounce attempts, failures and retry
  timers into history.
- Each claim with a limited type in `served_` does one count of `running`
  rows by worker and type. The existing indexes cover `status`. If this
  shows up in a profile, an index on `(status, lease_owner, activity_type)`
  is a schema change with its own migration.
- `store::served_activity` gains a field and the claim's bound array gains
  an element. This is source-compatible for consumers: the field defaults to
  unlimited.
- The capacity-lanes example's test that pins the bounce ("a lane retries
  rather than queues") is replaced by one that pins the queue. Its README
  section "A lane isn't a queue" is rewritten.
- Unchanged: the process-wide limit, a run's budget, the effect classes,
  recovery, and the schema.

## References

- [`src/extension/extension.cpp`](../../src/extension/extension.cpp) (the adapter's concurrency check and `capacity_exhausted`),
  [`src/activity/activity.cpp`](../../src/activity/activity.cpp) (`activity_registry::served`, `activity_worker::dispatch_one`),
  [`src/store/activity.cpp`](../../src/store/activity.cpp) (`claim_next`).
- [ADR-0010](0010-claim-only-served-activities.md): workers claim only what they serve.
- [ADR-0012](0012-consumer-run-budgets.md): run budgets and the attempt ceiling.
- [ADR-0014](0014-shared-engine-daemon.md): remote workers claim under their own worker IDs.
- [capacity-lanes](../../src/examples/capacity-lanes/README.md), and use case S14 in [docs/use-cases.md](../use-cases.md).
