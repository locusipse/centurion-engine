# ADR 0009 — Scheduling policies in the engine

**Status** · Accepted (owner decision, 2026-11-30)

## Context

Two supervisors decide when the engine does work. Their timing is fixed,
whatever process hosts them:

- **`workflow::workflow_supervisor`** loops forever. On each pass it
  reconciles run controls (pause and cancel intents, interaction expiry),
  admits pending runs, and dispatches evaluations up to `max_concurrency_`.
  Then it sleeps for `poll_interval_` (50 ms by default) or until the run
  notifier signals a commit, whichever comes first.
- **`activity::activity_supervisor`** loops forever too. On each pass it
  recovers expired leases, fires due durable timers, and dispatches
  activities up to `max_concurrency_`. Then it sleeps for `poll_interval_`.
  It doesn't subscribe to the notifier, so an activity a workflow has just
  scheduled waits out the rest of the interval.
- **Both run on one `thread_executor`**, a single serialized event-loop
  thread, inside a `task_scope`, until the process stops them.

That suits a long-running daemon roughly, and the other ways the engine is
hosted badly:

- **`centurion-workflow run start --wait`** (the CLI from P4) starts both
  supervisors, polls the store every 20 ms until the run settles, then
  stops them. Every step pays up to a poll interval of latency. A run
  blocked on something this process can't do, such as an activity whose
  handler isn't registered here, isn't recognised as blocked. The command
  waits out its whole timeout.
- **Tests and embedders** want to drive the engine to quiescence on their
  own thread, deterministically, with no sleeps and no background thread.
  Today they hand-wire workers and a `manual_executor`.
- **A daemon** wants the opposite of polling. It should wake when there is
  work, sleep until the next deadline (a retry timer, a lease expiry, an
  interaction's expiry), and keep a slow fallback scan only for writes it
  can't be notified about, such as those from another process.

Centurion's daemon composes the same supervisors in its own runtime
(`src/lib/runtime/engine.cpp` at `b98cb4aa`). It also creates a
libuv-backed `io_executor`, but only for network I/O: the HTTP client for
model calls and the gRPC listeners. libuv plays no part in workflow
scheduling and stays in Centurion when Centurion moves onto the engine (P5).

The repo's rules put this behind an ADR: it changes the concurrency
topology, which supervisors run where and on which executor, and the
public API consumers compose the engine with.

## Decision

Separate **what** the engine does on each pass from **when** passes run.
The engine owns both, in a new domain module, **`centurion.engine.scheduler`**,
and the "when" becomes a policy chosen in `runtime_options`.

### One pass

The scheduler owns one operation, a **pass**, that does in a fixed order
what the two supervisor loops do today:

1. reconcile run controls: pause and cancel intents, quiescence, interaction expiry
2. recover expired activity leases, and reconcile what recovery parks
3. fire due durable timers
4. admit pending runs
5. dispatch workflow evaluations up to the workflow concurrency limit
6. dispatch activities up to the activity concurrency limit

A pass returns what it did and the **next deadline**: the earliest pending
timer `fire_at`, running lease `lease_expires_at`, activity
`next_attempt_at`, or pending interaction `expires_at`. The store gains
read-only queries for these, and the indexes they need already exist in
`0001_engine_core`, so there's no migration.

This order is a correctness property, not a policy. Controls are applied
before anything is admitted or dispatched, and leases are recovered before
activities are claimed. No policy may reorder or skip a step.

### Wake sources

The scheduler knows four reasons to run another pass:

- **A commit in this process.** The run notifier fires on every commit,
  including those from activity completion and scheduling.
- **A child finished.** An evaluation or an activity in flight completed,
  so a slot is free.
- **The next deadline arrived.**
- **A fallback interval elapsed.** This catches writes the notifier can't
  see, such as another process writing the same file.

### Three policies

| Policy | For | Runs passes | Returns |
|---|---|---|---|
| **`daemon`** | a long-running service (Centurion's daemon, `centurion-workflow serve`) | on every wake source, on the runtime's `thread_executor`; sleeps until the next deadline or the fallback interval (default 1 s) when there's nothing to do | only when stopped |
| **`command`** | a command whose lifetime is one operation (`run start --wait`, `script run --wait`) | the same as `daemon` | when the target run settles; or as **blocked** when nothing is in flight, nothing can be dispatched by this process, and no deadline falls within the command's timeout; or as **timed out** |
| **`immediate`** | tests, embedders, a single-threaded caller | back to back on the caller's thread with a `manual_executor`, with no background thread and no sleeping; it waits only for work already in flight | when quiescent: nothing in flight and nothing dispatchable now, reporting the next deadline (if any) and leaving it to the caller |

Every result names why it returned: settled, blocked (and on what: an
interaction answer, a resume, an activity type this process doesn't
serve), timed out, or quiescent with a next deadline. The CLI maps these to
its exit codes. A blocked `--wait` exits with `run_waiting` at once,
instead of after its timeout.

### Where it lives

`centurion.engine.scheduler` is a domain module between the workers and the
runtime. It depends on `store`, `workflow`, `activity`, `async` and
`notify`, and `runtime` depends on it.

- **It owns** the pass, the deadline queries' use, the wake sources, the
  three policies and their results, and run-control reconciliation
  (`reconcile_run_controls` moves here from `runtime`, since it is step 1 of
  the pass).
- **It doesn't own** composition (opening the store, registering
  evaluators and extensions), startup recovery of runs
  (`recover_workflows`), bundles or run starts. Those stay in `runtime`.
- **It doesn't depend on `extension`.** What recovery parks is still
  reconciled through a hook the runtime supplies, as `after_recovery_` is
  supplied today.

### The public surface

- `scheduler` exports the policy settings (`daemon_policy`,
  `command_policy`, `immediate_policy`): concurrency limits, the fallback
  interval, and, for `command`, the timeout. It also exports the result
  type naming why a policy returned.
- `runtime_options::scheduling_` holds the concurrency limits and the
  fallback interval the runtime passes to the scheduler.
- `runtime::start` and `runtime::stop` serve `daemon`.
- `runtime::run_until_settled(run_id, timeout)` serves `command`, and
  replaces `wait_until_settled` with its 20 ms polling.
- `runtime::drain(clock)` serves `immediate`. Its clock is supplied by the
  caller, so a test can step time across a deadline and drain again.
- `workflow_supervisor` and `activity_supervisor` are removed from
  `workflow` and `activity`. Their loop bodies become the pass. The workers
  (`workflow_worker`, `activity_worker`) keep their current interfaces.

### What doesn't change

- **History.** A policy decides only when a pass runs, never what it
  decides. The commands a run records, their order and their outcomes are
  the same under every policy; only wall-clock timestamps differ. Replay is
  unaffected.
- **Fencing between processes.** Two processes on one database (a daemon
  and a CLI command with `--wait`, say) stay safe as they are today. An
  activity claim is fenced by its lease generation, and a run transition by
  its expected status and sequence.
- **The executor topology for `daemon` and `command`.** All engine work
  runs on one serialized `thread_executor`. Activity handlers that do I/O
  on other executors keep doing so, as Centurion's model calls do on its
  `io_executor`.

## Consequences

- The CLI stops polling. Latency between steps becomes the time to notice
  a commit, not a poll interval. `--wait` on a run that needs an answer or
  an unavailable activity returns at once with the reason.
- A daemon sleeps until its next deadline instead of scanning every 50 ms.
  Idle cost drops to the fallback scan.
- Tests and embedders get a supported way to drive the engine
  deterministically (`drain`) and can stop hand-wiring supervisors.
- **Centurion's runtime gets simpler in P5.** It picks the `daemon` policy
  instead of composing supervisors, and keeps libuv for its network I/O.
- The activity side gains a notifier subscription, a behaviour change that
  needs its own test: an activity scheduled by an evaluation is claimed
  without waiting for a poll.
- **Moving the supervisors out of the public API breaks anyone composing
  them directly.** Today that's only the engine's own runtime and Centurion's
  runtime, which is being replaced in P5.
- Fairness between runs stays first come, first dispatched, in store order,
  as today. A per-root or weighted fairness rule for busy daemons can be
  added to `daemon_policy` later without changing the pass.

## Decisions on the open questions

The owner decided these on 2026-11-30:

1. **A fixed set of engine-owned policies**, selected and tuned through
   options, not a public policy interface. The pass order is a correctness
   property, and a public interface would invite policies that break it.
   An interface can come later, through a new ADR, if a consumer needs one.
2. **A separate `centurion.engine.scheduler` module**, not part of
   `centurion.engine.runtime`.
3. **The `daemon` fallback interval is 1 s.** It bounds how long a write
   from another process can go unnoticed.
4. **This lands before P6's `lua-5.5-v5` work**, because the herdr-prompter
   scenarios that P6 unblocks will run through `--wait` and `drain`.

## References

- The supervisors it replaces: `src/workflow/workflow.cpp` (`workflow_supervisor::run`), `src/activity/activity.cpp` (`activity_supervisor::run`)
- The composition: `src/runtime/runtime.cpp` (`runtime::start`, `wait_until_settled`)
- Executors: `centurion.engine.async` (`thread_executor`, `manual_executor`, `task_scope`)
- The notifier: `centurion.engine.notify` (`run_notifier`)
- Deadline indexes: `migrations/0001_engine_core.up.sql` (`durable_timers_due_idx`, `activities_expired_lease_idx`, `interactions_pending_expiry_idx`)
- The CLI's `--wait` and exit codes: [CLI](../cli.md)
- [Architecture](../architecture.md); Centurion's `src/lib/runtime/engine.cpp` at `b98cb4aa`
