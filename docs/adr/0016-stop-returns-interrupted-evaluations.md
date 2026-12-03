# ADR 0016 — Stopping the scheduler returns the runs it interrupted

**Status** · Accepted

## Context

The scheduler stops in two ways:

- the consumer calls `runtime::stop()`;
- `run_until_settled` on a stopped runtime started the scheduler itself, and
  stops it when its own run settles.

A stop requests stop on the scheduler's task scope and joins it. Two kinds of
work can be in flight.

**Activity attempts.** The stop interrupts them, and since #42 the worker
releases their leases. Recovery then treats each attempt as it treats an
expired lease, and the next scheduler acts on it at once.

**Evaluations.** Before evaluating, `workflow_worker::dispatch_one` claims the
run: `runnable → running`, fenced by the expected sequence.
`workflow_worker::execute` then runs the evaluator. It writes nothing until
the evaluator returns; its results are committed afterwards. When the scope's
stop token is set by then, `execute` returns without committing anything
(`src/workflow/workflow.cpp`, "if (cancellation.stop_requested() …)"). The run
stays `running`, and nothing in the process will move it again:

- A run has no evaluation lease, unlike an activity, so it never expires
  back.
- `dispatch_one` only claims `runnable` runs.
- Only `runtime::recover()` turns `running` runs back, and only when the
  consumer calls it, which consumers do once at startup. It suspends every
  `running` run with the reason `daemon_restart`, then resumes the ones whose
  `auto_resume_` is set (`src/runtime/runtime.cpp`, `recover_workflows`).

So until the process next opens the database and recovers, the run is
stranded. A wait on it in the same process returns `blocked`, saying "another
process is evaluating it", which is false. The pattern that hits this is
[start-and-forget](../../src/examples/start-and-forget/README.md): wait on one
run while others are mid-evaluation. #42's first runtime test hit it under
parallel load.

Calling `recover()` from `start()` would fix the symptom but is unsafe. It
moves *every* `running` run, including one another process is evaluating
right now. ADR-0009 allows two evaluating processes on one database and
relies on fencing to keep them safe; ADR-0014's daemon lock covers `serve`,
not embedded hosts. A fix may touch only the runs this process interrupted.

This changes how the durability model treats an interrupted evaluation, so it
needs an ADR first.

## Decision

When the scheduler's stop interrupts an evaluation, the worker returns that
run before the stop completes, by the same transitions startup recovery uses.

- **Where.** In `workflow_worker::execute`'s stop path, on the scheduler's
  thread, before the task finishes. `stop()` joins the scope, so the stop
  completes only once every interrupted run has been returned (or the return
  has failed).
- **Which runs.** Only a run whose evaluation the *scope's* stop token
  interrupted, so the scheduler is stopping, not the run. When a pause or
  cancel (`control_stop_`) ended the evaluation, nothing changes: run-control
  reconciliation settles that run, as it does today.
- **What.** Two fenced transitions, each its own transaction:
  1. `running → suspended`: event `workflow.suspended`, error class
     `scheduler_stopped` ("workflow evaluation was interrupted"), payload
     reason `scheduler_stopped`.
  2. If the run's `auto_resume_` is set, `suspended → runnable`: event
     `workflow.resumed`, payload reason `scheduler_stopped`.

  These are the edges and event types recovery already writes
  (`running → suspended` and `suspended → runnable` in
  [data-model.md](../data-model.md)), with a new *reason* value so history
  tells a stop from a restart, rather than new event types (the owner's
  choice on acceptance). Neither sets `record_replay_`, so neither counts as
  an evaluation and replay doesn't change.
- **Fencing.** The first transition expects status `running` and the
  sequence the claim produced (`state->run_.last_event_sequence_`). If it is
  refused (the run moved, or a control intent arrived), the worker leaves the
  run alone: whoever moved it owns it, and run-control reconciliation settles
  a controlled run.
- **Failure never fails the stop.** A store error is logged at `warn`, and
  the run stays `running`, as it does today, until the next `recover()`.
  A crash during the stop has the same outcome.
- **`auto_resume_` keeps one meaning.** "After an interrupted evaluation,
  continue without a person." A consumer that turned it off for a run, so a
  person decides after a restart, gets the same after a stop: the run waits,
  `suspended`, for an explicit resume.

Each returned run costs two events per stop that interrupts it. The next
scheduler, in the same process or another, re-evaluates the run from its
history, as it would have after a restart.

### Alternatives

- **`running → runnable` directly, one event.** Cheaper, but it adds an edge
  to the state machine, hides the interruption in history, and resumes runs
  whose consumer opted out of automatic resumption. Rejected.
- **`recover()` in `start()`.** Unsafe with a second evaluating process, as
  above. Rejected.
- **An evaluation lease on runs**, expiring like an activity's. This would
  also free a run stranded by a process that crashed, without waiting for a
  restart. It needs a schema change (lease columns on `workflow_runs`), a
  heartbeat for long evaluations, and recovery of expired evaluations on
  every pass. It is the right answer for several evaluating processes, and
  not needed for this one. Deferred; a later ADR can add it on top of this
  one.
- **Leave it and document it.** The wrong `blocked` reason, and a run
  stranded until restart, would remain for every embedded host. Rejected.

## Consequences

- A stop leaves no run `running` behind it in this process. A later
  `start()` or `run_until_settled` re-evaluates the interrupted runs at once,
  and a wait on one no longer returns a false `blocked`.
- `start-and-forget` and other H2 hosts can wait on one run while others are
  mid-evaluation.
- History gains `workflow.suspended` and `workflow.resumed` events with
  reason `scheduler_stopped`. A consumer reading events should treat that
  reason as it treats `daemon_restart`.
- A stop takes slightly longer: up to two short transactions per interrupted
  evaluation, after the evaluator returns.
- Unchanged: the schema, the state machine's edges, replay, the Lua surface,
  run control, and `recover()`, which still returns runs a crashed or killed
  process left `running`.
- Out of scope: runs stranded by a *crashed* process while another keeps
  running (the evaluation-lease alternative), and the runtime not logging
  when its scheduler loop ends with an error.

## References

- [`src/workflow/workflow.cpp`](../../src/workflow/workflow.cpp) (`workflow_worker::execute`, `dispatch_one`),
  [`src/runtime/runtime.cpp`](../../src/runtime/runtime.cpp) (`recover_workflows`, `blocked_reason`, `stop`).
- [ADR-0009](0009-runtime-scheduling-policies.md): scheduling policies, and fencing between evaluating processes.
- [ADR-0014](0014-shared-engine-daemon.md): one daemon per database.
- #42: interrupted activities release their leases; its first test hit this gap.
- [docs/use-cases.md](../use-cases.md), H2 and the gap row "Releasing an evaluation the scheduler's stop interrupts".
