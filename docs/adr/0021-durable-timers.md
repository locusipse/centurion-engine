# ADR 0021 — Durable timers

**Status** · Accepted

## Context

Both consumers need a workflow to wait for a time ([use cases](../use-cases.md),
shape S10):

- **Centurion** has `timer.sleep`.
- **media-vault** runs its startup steps one second apart and debounces
  publication.

Today the only pattern is an activity that sleeps. It holds a lease, an
activity slot and a worker for the whole wait. A crash loses the wait, and
the run's attempt budget pays for it.

What the engine has:

- **Retry timers only.** `durable_timers` holds only `activity_retry` timers.
  Its schema enforces this: `timer_type` is checked to be `activity_retry`,
  and `activity_id` is required.
  - `fire_due_timers` returns a timer's activity to pending.
  - `next_deadline` wakes the scheduler for it (ADR-0009).
  - Cancelling a run cancels its activities' timers.
- **An unused run status.** `waiting_retry` exists, but nothing writes it.
- **Interaction expiry** is the other timed wait. A pass expires due
  interactions, and the next deadline includes them.
- **Lua has no clock.** Replay must be deterministic, so a script can't read
  the time. An absolute time can only come from its input or from a recorded
  result.

The Lua surface, the run state machine and the schema all change, so this
needs an ADR. It lands on a new engine version.

## Decision

Add **`lua-5.5-v8`** (`host_api::durable_v8`), a superset of v7, with durable
timers. A timer is **one durable command**: the run waits on it as it waits on
an activity, and no worker is involved.

### The Lua surface

```lua
-- Wait for a duration, from when the timer is recorded. Returns the time it fired, in epoch milliseconds.
local fired_at = workflow.sleep("settle", 1000)

-- Wait until an absolute time, in epoch milliseconds. A time already past fires at the next pass.
workflow.sleep_until("publish", job.publish_at)
```

- **The command.** Each call takes an explicit, stable command key, as
  `workflow.activity` does.
  - `sleep` takes 0 to 2,592,000,000 ms (30 days).
  - `sleep_until` takes a non-negative integer.
  - Anything else fails the run with `invalid_argument`, which `pcall`
    can't catch.
- **The return value is the recorded fire time**, the moment the pass fired
  the timer, never the clock at replay. That gives a script a deterministic
  "now" after any sleep. `workflow.sleep(key, 0)` is the cheapest way to get
  one: it costs one pass and one evaluation.

### Durability and replay

- **Recording.** A new evaluation that reaches a sleep records the timer and
  the event `timer.scheduled`. The payload is
  `{"command_key", "kind": "sleep"|"until", "duration_ms"|"until_ms", "fire_at"}`.
  The run moves to a new status, **`waiting_timer`**.
  - For `sleep`, `fire_at` is the recording time plus the duration.
  - For `sleep_until`, `fire_at` is the requested time.
- **Firing.** A scheduler pass fires due timers, as it fires retry timers
  today. It marks the timer `fired`, records `timer.fired` with
  `{"command_key", "fired_at"}`, and moves the run from `waiting_timer` to
  runnable. A paused or cancelling run's timer waits, as retry timers do.
- **The next deadline includes pending workflow timers**, so the scheduler
  sleeps until the earliest one.
- **Replay.**
  - The script's call must match the recorded command: the same key, the
    same kind, and the same requested `duration_ms` or `until_ms`. Anything
    else is nondeterminism.
  - `fire_at` itself is not compared, because it depends on when the timer
    was recorded.
  - `expected_command_order` gains a `timer` kind.
  - A recorded timer that has fired returns its `fired_at`. One still
    pending stops the evaluation again, which only a race can cause.
- **Run control.**
  - **Pause** is allowed in `waiting_timer`. **Resume** returns the run to
    `waiting_timer` while its timer is pending, and to runnable once it has
    fired.
  - **Cancel** cancels the run's pending timers.
  - **Recovery** needs nothing new: a timer is a row, not a lease.

### Schema

Migration 0005 makes two changes:

- **It rebuilds `durable_timers`.** `activity_id` becomes nullable, and the
  table gains `run_id` and `command_key`. `timer_type` allows
  `workflow_sleep`, with these checks:
  - an `activity_retry` timer has an `activity_id` and no `command_key`;
  - a `workflow_sleep` timer has a `run_id` and a `command_key`, and is
    unique per `(run_id, command_key)`.
- **It adds `waiting_timer`** to the run statuses. Like migration 0003, it
  rebuilds `workflow_runs` and `run_control_outcomes`, because SQLite can't
  change a check constraint.

Its down migration refuses a database with a run in `waiting_timer`, or with
a `workflow_sleep` timer still pending.

### Not reused

`waiting_retry` stays unused. Naming a sleeping run `waiting_retry` would
mislead everyone reading `run list`, and its existing transitions describe
activity retries.

## Consequences

- **S10 is covered without a worker.** A sleeping run holds no lease, no
  activity slot and no attempt, and it survives restarts. A debounce is a
  `sleep` in a loop, bounded as any loop is.
- **A deterministic clock comes for free.** The value a sleep returns lets a
  script stamp records or compute the next deadline without an activity.
- **Long sleeps run into the run deadline.** ADR-0012's deadline (30 minutes
  by default, 24 hours at most) is checked when an activity is claimed. A
  run that sleeps past it fails `run_deadline_exceeded` at its next
  activity. The engine doesn't refuse the sleep, because a run may end with
  no further activity. A consumer that sleeps for hours raises the deadline
  in its run budget. Longer-lived runs are the separate
  `continue_as_new` gap.
- **Precision.** A timer fires at or after `fire_at`, within the scheduler's
  wake latency. A process that isn't running fires it when it next runs.
- **Costs.**
  - A second table rebuild of `workflow_runs`, with the same migration
    pattern and tests as 0003.
  - One more query in the next-deadline union.
  - One more event pair per sleep in the run's history.
- **Deferred.**
  - A standalone `workflow.now()`: use `sleep(key, 0)`.
  - Timers inside a `workflow.children` group.
  - Cancelling one pending sleep from outside, which needs signals (S12).
  - Schedules and cron (S11), which belong to the daemon.

## References

- Use case S10: [docs/use-cases.md](../use-cases.md)
- Retry timers and the next deadline: `src/store/activity.cpp` (`fire_due_timers`, `next_deadline`)
- [ADR-0009](0009-runtime-scheduling-policies.md): deadlines wake the scheduler
- [ADR-0012](0012-consumer-run-budgets.md): the run deadline
- [ADR-0015](0015-child-workflows-and-fan-out.md): a command the run waits on, and the 0003 rebuild pattern
- [ADR-0020](0020-call-options-and-failures-as-values.md): `lua-5.5-v7`, which v8 extends
