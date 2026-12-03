# ADR 0013 — A settled wait reads its run on the scheduler's thread

**Status** · Accepted

## Context

[ADR-0009](0009-runtime-scheduling-policies.md) runs all engine work for
the `daemon` and `command` policies on one serialized `thread_executor`.
The runtime's repositories share one SQLite connection. It is opened
`SQLITE_OPEN_FULLMUTEX`, so each API call is serialized, but a statement
and a transaction belong to the connection, not to a thread.

`runtime::run_until_settled` (the `command` policy) breaks that topology.
After each pass it reads the run (`workflows->run(run_id)`) on the
**calling** thread, through the shared connection, while the scheduler's
thread keeps working. When the idle check holds, it also reads pending
activities and the run's definition there, for the blocked reason.

That read holds a WAL read snapshot for the whole connection until its
statement is reset. If another connection commits in that window, the
snapshot is stale. A `BEGIN IMMEDIATE` on the scheduler's thread then
can't upgrade it, and SQLite returns `SQLITE_BUSY_SNAPSHOT` (extended code
517) at once, without waiting out the busy timeout. The writer might be a
consumer's own tables, another process, or a CLI command.

planar-impulsor hit this as a flaky test:
- Its campaign teardown releases the campaign on its own connection while
  the engine waits for the teardown run.
- Under parallel load, 4 to 9 of 40 copies of the test failed with
  `complete activity: begin activity completion: database is locked`. The
  run ended as a `driver_error`.
- The calling thread's open `SELECT ... FROM workflow_runs` and the
  scheduler thread's failing `BEGIN IMMEDIATE` were traced to the two
  threads.

Raising the busy timeout doesn't help, because the error comes back at
once. Routing the consumer's writes through the engine's connection would
mix transactions across threads. A consumer polling on a connection of its
own would lose the early `blocked` return.

## Decision

While the scheduler runs on its thread, `run_until_settled` touches the
store only on that thread.

- **Watches.** A wait registers its run ID as watched, under the mutex
  that already guards the latest pass report, and removes it when the wait
  ends.
- **Reads on the scheduler's thread.** After each pass, the pass callback
  reads every watched run on the scheduler's thread. This is between
  passes, with no transaction open. When the pass is idle and the run
  unsettled, the callback also computes the blocked reason there. It
  publishes the readings with the pass report, atomically.
- **The calling thread waits only.** It waits on the condition variable
  and decides from what was published: `settled`, `blocked` (the reason
  is the callback's), or `timed_out` with the last reading.
- **Before the thread exists, reads stay on the caller.** When the
  scheduler isn't running yet, the wait still reads the run once on the
  calling thread before it starts the scheduler. No other thread uses the
  connection then, and a run that is already settled returns without
  starting anything.
- **No reading yet.** If the scheduler was already running and no pass
  reports before the timeout, the wait returns `timed_out` with no run
  (`wait_report::run_` is already optional).

The rule this records for the runtime: **while the scheduler's thread
runs, no runtime method uses the shared connection from another thread.**
`drain` already holds to it: it refuses to run while the thread does. The
repository accessors (`runtime::workflows()` and the others) remain public.
Using them from another thread while the scheduler runs is outside this
contract; a consumer that needs to read while it runs opens a connection
of its own.

## Consequences

- A wait no longer races the scheduler on its own connection. A consumer
  or another process committing during a wait can't make the scheduler's
  next write fail with `SQLITE_BUSY_SNAPSHOT`.
- Each pass reads one row per watched run on the scheduler's thread. A
  wait watches one run, so the cost is one indexed read per pass.
- `not_found` for a run that doesn't exist comes after the first pass,
  not before it, when the scheduler was already running.
- Behaviour, history and replay don't change: a wait decides on the same
  rows, read on another thread.
- Out of scope: the repository accessors are not yet guarded or marshalled
  onto the scheduler's thread. That is a larger change to the public
  consumer API and would need its own ADR.

## References

- [`src/runtime/runtime.cpp`](../../src/runtime/runtime.cpp) (`run_until_settled`, `run_scheduler`),
  [`src/runtime/runtime.cppm`](../../src/runtime/runtime.cppm).
- [ADR-0009](0009-runtime-scheduling-policies.md): the scheduling policies and the executor topology.
- [ADR-0004](0004-composable-engine-transactions.md): one connection shared by the repositories.
- planar-impulsor's flaky campaign test `real steps`, diagnosed on 2026-12-02.
