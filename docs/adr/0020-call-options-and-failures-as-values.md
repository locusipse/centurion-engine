# ADR 0020 — Retry policy and timeouts per call, and activity failures as values

**Status** · Proposed

## Context

Two gaps come first for both consumers ([use cases](../use-cases.md), shapes S15 and S8):

- **S15, retries and timeouts per call.** media-vault retries transient
  failures only, after `min(60, 2^n)` seconds with jitter. Centurion gives
  its agent calls a deadline. A script can set neither.
- **S8, compensation.** media-vault's `GalleryIngestion` records a refresh
  failure and then fails. Centurion keeps its evidence when it aborts. Both
  need the script to see a failed step and act on it. Today the only
  workaround is an activity that reports an expected failure as a successful
  result (`{"ok":false}`).

Here is what the engine does today, on `lua-5.5-v5` and `lua-5.5-v6`:

- **`workflow.activity(key, type, input)` takes no options.** Every command
  freezes `retry_policy_json = {"max_attempts":1}` and `timeout_at = nil`
  (`run_activity` in `src/lua/lua.cpp`). Both are stored on the `activities`
  row and compared exactly on replay (`command_matches`) and on a repeated
  schedule.
- **Nothing reads `retry_policy_json`.** The handler alone decides whether
  to retry: the worker schedules a retry when the handler returns
  `retry_after_` and doesn't otherwise. The store's `fail` turns that into
  `waiting_retry` and a durable `activity_retry` timer when repeating is
  safe, `reconciliation_required` when it isn't, and `failed` otherwise. So
  `{"max_attempts":1}` is a label, not a limit. Attempts are bounded only by
  the run tree's `attempt_ceiling` (ADR-0012, default 16), checked at claim.
  The engine has no backoff of its own.
- **`timeout_at` is only a claim filter.** A claim skips an activity whose
  `timeout_at` has passed, but nothing fails it, and the scheduler's next
  deadline ignores it. An activity past its `timeout_at` would stay pending
  forever. No such row exists today, since Lua always leaves the column
  null. A running attempt has no time limit: its lease (30 s, renewed by
  heartbeats) detects a lost worker, not a slow handler. Handlers already
  receive a `std::stop_token` for cancellation.
- **A failed activity ends the run.** The next evaluation replays to the
  failed row, which raises a boundary sentinel. Per ADR-0007, `pcall` never
  catches a boundary, so the run fails with the activity's `error_json`, and
  the script never runs past it.
- **A script can't fail a run with a structured error.** There is
  `workflow.complete(result)` but no `workflow.fail`. `error()` fails the run
  as a script error.
- **Handlers already classify their failures.** An `error_json` carries
  `"retryable": true|false` (the extension layer's refusals use
  `failed_precondition` and `resource_exhausted`), and `error_class_` is a
  stable string.

The Lua host surface changes, so this lands on a new engine version.
Applying a retry policy changes the activity layer's durable behaviour, so
it needs an ADR.

## Decision

Add **`lua-5.5-v7`** (`host_api::durable_v7`), a superset of v6, with four
changes. Runs on v1 to v6 behave exactly as before.

### 1. Options on `workflow.activity`

`workflow.activity` takes an optional fourth argument:

```lua
local body = workflow.activity("fetch", "media.fetch@1", input, {
  retry = {
    max_attempts  = 5,          -- 1 to 100; default 1
    initial_ms    = 1000,       -- first delay; 0 to 86,400,000; default 1000
    backoff       = 2,          -- multiplier, 1 to 10; default 2
    max_ms        = 60000,      -- delay cap; default 60000
    jitter        = true,       -- a uniform delay in [d/2, d]; default true
    non_retryable = { "not_found", "invalid_argument" },  -- error codes never retried
  },
  attempt_timeout_ms = 30000,   -- one attempt; 1,000 to 86,400,000; default none
  timeout_ms         = 600000,  -- the whole activity, retries included; default none
})
```

Lua validates the table. An unknown key, a value of the wrong type or a
value out of bounds fails the run with `invalid_argument`. Lua writes the
policy as a **canonical document** in the existing `retry_policy_json`
column, with every field filled in:

```json
{"attempt_timeout_ms":30000,"backoff":2,"initial_ms":1000,"jitter":true,"max_attempts":5,
 "max_ms":60000,"non_retryable":["invalid_argument","not_found"],"schema_version":2,"timeout_ms":600000}
```

The document freezes with the command and replay compares it exactly, as
it already does today. A call without options on v7 still writes
`{"max_attempts":1}`, and that **legacy document keeps today's meaning**:
the handler decides. Only a `schema_version: 2` document turns on the
engine's policy. Existing runs are therefore unaffected, whatever their
version.

### 2. The engine applies a version-2 policy

When an attempt of an activity with a version-2 policy fails, the worker
applies the policy:

- **Retryable?** The failure is retryable when either:
  - the handler set `retry_after_`; or
  - its `error_json` says `"retryable": true`.

  It is not retryable when its code is in `non_retryable`. A failure with no
  `error_json`, or no `retryable` field, is not retryable. So the handler
  says *whether* a failure is transient, and the script says *how often* and
  *how fast* to try again.
- **Attempts left?** A retry needs `attempt_count < max_attempts`.
  `attempt_count` counts claims, so an attempt lost to a lease expiry counts
  too. A claim also refuses an activity that has used up its `max_attempts`,
  and that activity fails with its last attempt's error.
- **Delay.** The delay for attempt *n* is
  `min(max_ms, initial_ms × backoff^(n−1))`. With `jitter`, it is drawn
  uniformly from [d/2, d]. A handler's `retry_after_` is a floor, never
  shortened. The worker computes the delay and stores it in
  `activity_attempts.retry_after_at` and the retry timer, so replay never
  sees it and randomness doesn't break determinism.
- **Safety still wins.** The store's `fail` keeps its rules. An
  `at_most_once` or `reconcilable` effect that was dispatched goes to
  `reconciliation_required`, never to a retry, whatever the policy says.
- **The budget still wins.** A retry consumes the tree's `attempt_ceiling`
  as every attempt does. An exhausted budget fails the run with
  `resource_exhausted`, as ADR-0012 decides.

### 3. Timeouts the engine enforces

- **`timeout_ms` covers the whole activity, retries included.**
  - Lua leaves the command's `timeout_at` null, as now. When the store
    schedules the activity, it sets the column to `scheduled_at +
    timeout_ms`.
  - Replay compares the policy document. The derived column is checked
    only when a command sets it, and no v7 command does.
  - When the time passes, a scheduler pass expires the activity:
    - **Pending or `waiting_retry`:** it fails with
      `{"code":"activity_timed_out","retryable":false}`, and its retry
      timer is cancelled.
    - **Running:** the store asks the attempt to stop through its stop
      token and fences it, so a late result is discarded under the late
      result policy, as for a cancelled activity. The activity then fails
      as above if repeating it would be safe. Otherwise it goes to
      `reconciliation_required`, since the effect's outcome is unknown.
  - The scheduler's next deadline includes the earliest such `timeout_at`,
    so the pass happens on time. A reversible migration adds a partial index
    on `activities(timeout_at)` over the unsettled statuses.
- **`attempt_timeout_ms` covers one attempt.** The worker arms a timer when
  it starts the handler.
  - On expiry it requests stop on the handler's token, which it combines
    with the run's cancellation. It then records the attempt as failed with
    `{"code":"attempt_timed_out","retryable":true}`, and the policy decides
    the retry.
  - The attempt is fenced, so a handler that returns later can't complete
    the activity.
  - Cancellation is cooperative: a handler that ignores its token keeps its
    capacity slot until it returns.
  - A lost worker is still detected by the lease, as today.

### 4. Failures as values, and a structured failure

- **`workflow.try_activity(key, type, input [, options])`** takes the same
  arguments as `workflow.activity` and records the same command. It returns
  `result_json` when the activity completed. When the activity ended
  `failed`, it returns `nil, error_json`: the recorded error, an object with
  at least `code`, `message` and `retryable`. The script continues after it,
  so it can compensate, branch, or fail.
- **Engine limits still end the run.** Some failures are not values:
  - an exhausted budget (`resource_exhausted` from the attempt ceiling);
  - a passed run deadline (`run_deadline_exceeded`);
  - a `cancelled` or `abandoned` activity.

  These fail the run under `try_activity` too, which keeps ADR-0007's rule
  that a script can't catch the engine's limits. Contract resolution errors
  (`unknown_contract`, `unauthorized_contract`) also still fail the run:
  they are errors in the run's configuration, not in the step.
- **`try` is not recorded.** Whether the script calls `activity` or
  `try_activity` changes only how Lua treats a recorded row. A run's
  definition is frozen, so a replay makes the same call. History, events and
  replay checks are unchanged.
- **`workflow.fail(error_json)`** ends the run `failed` with that error,
  which must be a JSON object with a string `code`. This is the end of a
  compensation path: clean up, then fail with a structured reason. It uses
  the `fail` disposition the worker already has, including `workflow.closing`
  when owned children are live (ADR-0015).

`pcall` is unchanged. It still can't catch `workflow.activity`'s failure, so
v6 scripts mean the same thing on v7.

## Consequences

- **S15 and S8 are covered from Lua.**
  - A script states retries, backoff and deadlines per call.
  - A handler only has to classify its failures, which most already do
    through `retryable`.
  - Compensation is plain Lua: `try_activity`, cleanup, then
    `workflow.fail`.
  - The `retry-backoff` example becomes buildable, and `compensation` moves
    from its pattern to the host functions.
- **No change to the core schema's shape.** The policy rides in
  `retry_policy_json` and the deadline in `timeout_at`. The only migration
  is one partial index. No new event types: a timeout is an
  `activity.failed` with its own code.
- **A handler that marks nothing retryable is never retried under a policy.**
  The engine doesn't guess which failures are transient. This is
  deliberate, but it means a consumer's handlers must set `retryable` for
  `max_attempts` to matter. The bundled extensions already do.
- **Fixes a latent hang.** A pending activity past its `timeout_at` now
  fails instead of waiting forever.
- **Cooperative attempt timeouts.** The engine can't stop a handler that
  ignores its stop token. It discards that handler's late result, but the
  slot stays taken until the handler returns.
- **Costs.**
  - Each pass gains a timeout query, served by the new index.
  - The worker holds one timer per running attempt with an
    `attempt_timeout_ms`.
- **Deferred.**
  - `workflow.try_child`: `workflow.children` with `collect_all` already
    gives child failures as values.
  - Retry policies for `workflow.child`.
  - Heartbeat timeouts per call: the lease covers liveness.
  - Default policies per activity type in a registration or bundle
    manifest. If added later, they would fill in a call's missing fields
    when the command is recorded, so replay stays unchanged.

## References

- Use cases S8 and S15 and the gaps table: [docs/use-cases.md](../use-cases.md)
- The Lua host: `src/lua/lua.cpp` (`run_activity`, `evaluate_with`), sandbox boundaries in `src/lua/sandbox.cpp`
- The worker and the store's `fail`: `src/activity/activity.cpp`, `src/store/activity.cpp`
- [ADR-0007](0007-lua-v5-standard-library-and-json.md): `pcall` never catches a boundary
- [ADR-0012](0012-consumer-run-budgets.md): the attempt ceiling and run deadline
- [ADR-0015](0015-child-workflows-and-fan-out.md): engine versions as supersets, `workflow.closing`
- [ADR-0019](0019-intent-gates-dispatch.md): when a dispatched effect may be repeated
