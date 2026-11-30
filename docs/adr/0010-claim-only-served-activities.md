# ADR 0010 — Workers claim only the activities they serve

**Status** · Proposed

## Context

An activity worker claims work with `activity_repository::claim_next`. The
claim filters on status, timeout, the run's control intent and cancellation
generation, and on pinned contracts, but only when the worker passes a
resolvable-contract list. It doesn't filter on the activity's type.

What happens after the claim:

- **A type with no registration here** is claimed anyway. The worker finds no
  handler and fails the activity terminally, with class
  `unregistered_activity`. The run gets the failure as the activity's result.
  A v1 or v2 script usually fails with it.
- **A registered type whose recorded effect class differs** is treated the
  same way. The worker treats the registration as missing.
- **A worker with no extensions passes no contract list** (`std::nullopt`), so
  it claims pinned activities too, and fails them the same way.

This came over from Centurion unchanged. There, one daemon owned the
database and registered every activity type. Failing an unknown type was
fail-fast: a script with a misspelt type failed at once instead of hanging.

The engine breaks that assumption: several processes can open one database.
The engine's own `centurion-workflow` registers no activities. Consider it
pointed at a database a consumer also serves, such as herdr-prompter's
scenario runner or Centurion's daemon after P5:
- `run start --wait` or `serve` claims the consumer's pending activities.
- It fails them, and with them the consumer's runs.

Nothing fences this, because the claim is correct by every rule the store
enforces. The CLI guide now warns against sharing a database this way. A
warning doesn't stop it happening.

This changes the activity lifecycle's semantics across processes: who may
take a lease, and what an unserved activity's history records. The repo's
rules require an ADR for that.

## Decision

A worker claims an activity only if it can run it: a registration for the
activity's type and effect class, and, for a pinned activity, a resolvable
contract. Anything else stays `pending`, untouched, for a process that
serves it.

### The claim

- `claim_activity_request` gains **`served_`**: the `(activity_type, effect)`
  pairs of the worker's registrations. The claim query selects only pending
  activities whose type and effect are in that set.
- **The contract filter always applies.** `resolvable_contracts_` stops being
  optional. A worker with no extensions passes an empty list, so it claims no
  pinned activity. The rule "a pinned contract is claimable only by a worker
  that can resolve it exactly" no longer has an exception for workers that
  pass nothing.
- **The pairs include the effect class** because the worker already treats a
  registration with a different effect as no registration. Filtering the same
  way leaves a mismatched activity for a process whose registration matches.
  It doesn't claim and fail it.
- The registry is fixed when the runtime opens, so the worker computes the
  pairs once.

### What stays

- **The worker's `unregistered_activity` failure stays** as a guard. A claim
  can no longer reach it, but a defensive failure is better than running the
  wrong handler if the two ever disagree.
- **Leases, recovery, timers, retries and cancellation don't change.**
  Recovery returns an expired lease to `pending`, whoever held it. Every
  process sees timers fire, but a fired activity is claimed only by a
  process that serves it.
- **Replay doesn't change.** Which process claims an activity was never part
  of a run's history. Histories already recorded keep their
  `unregistered_activity` failures and replay as they are.

### Seeing an unserved activity

Fail-fast goes away. A script with a misspelt type, or one whose serving
process isn't running, now waits in `waiting_activity` instead of failing.
The engine makes that visible instead of silent:

- **`activity_repository::unserved_activities(served, resolvable_contracts)`**
  is a read-only report: pending activities this process can't claim,
  grouped by type and effect, with their oldest `created_at` and their run
  counts. It sits next to the existing `unavailable_contracts`.
- **The `command` policy's `blocked` reason names the type**
  ([ADR-0009](0009-runtime-scheduling-policies.md)). For example, "it waits
  on activity type `herdr.send` (idempotent), which no handler in this
  process serves". `--wait` exits 4 with that on stderr, at once.
- **`run show` lists a run's pending activities**, each marked with whether
  this process serves it.

## Consequences

- **Processes can share a database safely.** Each serves the activities it
  registers. `centurion-workflow` can run `--wait`, `serve`, `run replay` or
  `run cancel` against a consumer's database without touching the consumer's
  work. A consumer can split its activities across processes.
- **A typo or a missing worker now waits instead of failing.** For a single
  owner like Centurion's daemon, this is a change: such a run used to fail at
  once. Now it waits for the run's deadline, or for an operator, while
  `unserved_activities` and the `blocked` reason show why. Centurion's own
  activity types are all registered in its daemon, so its normal runs behave
  as before.
- **A behaviour moved from Centurion changes, so its test changes.** "worker
  terminally fails a claimed activity with no matching handler" becomes "a
  worker leaves an activity it doesn't serve pending". A new test shows that
  two workers on one database, each serving one type, take only their own.
- **A known gap gets more visible.** A pending activity whose `timeout_at` has
  passed is never claimed, and nothing fails it. It was already possible, but
  rare while every type was claimed at once. It stays out of scope here (see
  question 3).
- **No migration.** The type filter is a condition on `activity_type` and
  `effect_class`, columns `activities` already has. `activities_ready_idx`
  still selects the pending rows. An index on `(status, activity_type)` can
  come later if a measurement asks for one.

## Open questions for the owner

1. **Filter on type and effect class**, as proposed, or on type alone? With
   type alone, a registration whose effect differs from the recorded one
   would still be claimed and failed. That's fail-fast for a contract
   mismatch, but it would steal from a process whose registration matches.
   Recommended: type and effect.
2. **An opt-in for exclusive owners.** Should a runtime option such as
   `claim_unserved_` keep today's fail-fast for a process that knows it owns
   the database? Recommended: no option now. A database owner's typo is better
   reported than silently failed, and an option can come in P5 if Centurion
   needs one.
3. **Pending activities past their timeout** are never claimed or failed.
   Should the pass fail them, as a step next to lease recovery, in this
   change or a separate one? Recommended: a separate ADR, because it records a
   new kind of failure in history.
4. **Order.** Recommended: implement this before P6, alongside ADR-0009's PRs,
   since herdr-prompter's scenario runner is the first process expected to
   share a database with `centurion-workflow`.

## References

- The claim: `src/store/activity.cpp` (`activity_repository::claim_next`), `src/store/api.cppm` (`claim_activity_request`, `unavailable_contracts`)
- The worker: `src/activity/activity.cpp` (`activity_worker::dispatch_one`, the `unregistered_activity` failure)
- The test that changes: `src/activity/activity_worker.t.cpp`, "worker terminally fails a claimed activity with no matching handler"
- [ADR-0009](0009-runtime-scheduling-policies.md), the `blocked` outcome and its reason
- The CLI guide's warning: [CLI, host surfaces](../cli.md#host-surfaces)
- Centurion ADR-0052 (extension contracts and the resolvable-contract filter)
