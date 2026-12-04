# ADR 0018 — Evaluation leases on runs

**Status** · Accepted

## Context

A run being evaluated is `running`, and nothing records who is evaluating it.
`workflow_runs` has no owner and no lease, unlike an activity attempt, which
has `lease_owner`, `lease_expires_at` and `lease_generation`. Two things
follow.

**A crashed evaluator strands its run.** If the evaluating process dies, its
run stays `running` until some process calls `runtime::recover()`. Consumers
call it once, at startup. Another process that keeps running never frees the
run; it reports it `blocked`, "another process is evaluating it". ADR-0016
covered graceful stops and deferred this case.

**`recover()` can't tell a dead evaluator from a live one.** It suspends
*every* `running` run (`src/runtime/runtime.cpp`, `recover_workflows`), and
it isn't only called at startup by a lone process.
`centurion-workflow run start --wait` and `script run --wait` call it on
every invocation (`drive`, in `handlers/shared/shared.cpp`). ADR-0009
explicitly allows such a command next to a daemon on one database. When the
command's `recover()` lands during one of the daemon's evaluations:

1. it suspends the run (its fence, the status and sequence it read, holds:
   an evaluation commits nothing until it finishes);
2. the daemon's evaluation then commits, and its fence fails;
3. with no control intent on the run, `workflow_worker::execute` throws
   `store_failure` (`src/workflow/workflow.cpp`, "commit workflow
   evaluation");
4. a child task that throws ends the scheduler's loop with `child_failed`
   (`src/scheduler/scheduler.cpp`).

So a CLI `--wait` can stop another process's scheduler. The window is the
length of one evaluation, short for Lua but unbounded for a consumer's own
C++ evaluator (ADR-0006).

A Lua evaluation is capped at about a million VM instructions
(`lua::sandbox_limits::instructions_`). A built-in evaluator isn't capped and may
`co_await`. Any ownership record therefore has to outlive a slow evaluation
without trusting it to be short.

This changes the durability model and the schema, so it needs an ADR first.

## Decision

A run being evaluated carries an **evaluation lease**, like an activity
attempt's. Only an expired lease, or none, lets another process take the run
back.

- **Schema.** A reversible migration pair adds two nullable columns to
  `workflow_runs`: `evaluation_owner` (the worker ID) and
  `evaluation_lease_expires_at` (milliseconds). A trigger clears both when a
  run's status leaves `running`, so no code path can leave a stale lease
  behind. The down migration drops the trigger and the columns. Existing
  `running` rows have no lease and are treated as expired.
- **Claim.** `workflow_worker::dispatch_one`'s `runnable → running`
  transition also sets the owner (the worker's ID) and the expiry
  (`now + evaluation_lease_`). `evaluation_lease_` is a new runtime option,
  30 s by default, the same as an activity lease.
- **Renewal.** While an evaluation is still running at a third of its lease,
  the worker extends the lease. The renewal is fenced on owner, status
  `running` and sequence, and repeats every third of a lease. A Lua
  evaluation finishes long before the first renewal, so in practice only a
  slow built-in evaluator renews.
- **Recovery takes only expired leases.**
  - `recover()` suspends a `running` run only when its lease has expired or
    it has none. A live lease is left alone and counted as `deferred`. So a
    `--wait` command can't take a run from a live daemon, or the reverse.
  - Every scheduler pass also returns runs whose evaluation lease expired,
    as `recover_expired` already does for activity attempts. It uses
    ADR-0016's transitions with reason `evaluation_lease_expired`: suspended,
    then resumed if `auto_resume_` is set. A crashed process's runs are then
    freed by any live process within one lease, without a restart.
- **Losing a lease isn't an error.** If an evaluation's commit fails its
  fence because the run was taken back (its status is no longer `running`,
  or its sequence moved), `execute` drops the result, logs a warning and
  returns. Today the same case throws and ends the scheduler.
  `expected_control_race` becomes a "lost the run" check covering control
  and recovery alike. The evaluation committed nothing, so dropping it is
  safe; whoever holds the run re-evaluates it from history.
- **The blocked reason tells the truth.** A run with a live lease held
  elsewhere is "being evaluated by worker W until T". One whose lease
  expired isn't blocked: the next pass recovers it.

### Alternatives

- **Process identity instead of a lease.** Record the evaluating process's
  pid and start token, as `extension::classify_process_ownership` does for
  activity processes, and take a run back when that process is gone. This
  needs no renewals, and a restart could recover at once instead of after a
  lease. But it can't free a run from a process that is alive and hung, and
  it only works on one host. A later ADR could add it to shorten recovery
  after a crash. Not chosen as the base.
- **Make `--wait` commands skip `recover()`.** That removes one way to hit
  the problem, but not the hazard: any host may call `recover()`, and a
  crashed evaluator still strands its run. Not enough on its own. The CLI
  keeps calling `recover()`, which becomes safe.
- **Rely on ADR-0014's daemon lock.** The lock keeps two `serve` processes
  apart, but not a daemon and an embedded host or a `--wait` command, which
  ADR-0009 allows. Not enough.

## Consequences

- A process can't take a run another process is evaluating. A `--wait`
  command next to a daemon no longer risks the daemon's scheduler.
- A crashed evaluator's runs are freed by any live process within one lease
  (30 s by default), not only at the next restart. After a restart, a run
  the crash left `running` waits out its lease before re-evaluation, as an
  activity attempt does. Graceful stops are unaffected: ADR-0016's handback
  leaves `running` and the trigger clears the lease.
- A fence lost to recovery, or to run control, drops the evaluation instead
  of stopping the scheduler.
- Cost:
  - two columns and a trigger on `workflow_runs`, plus a migration pair,
    with `docs/schema.md` and `docs/data-model.md` updated;
  - one extra write per renewal, which only slow built-in evaluators reach;
  - one indexed scan per pass for expired evaluation leases, sharing the
    `status = 'running'` filter.
- Unchanged: history, replay, the Lua surface, run control, activity leases,
  and ADR-0016's stop handback.
- Out of scope: the process-identity shortcut for restarts, above.

## References

- [`src/runtime/runtime.cpp`](../../src/runtime/runtime.cpp) (`recover_workflows`, `blocked_reason`),
  [`src/workflow/workflow.cpp`](../../src/workflow/workflow.cpp) (`dispatch_one`, `execute`, `expected_control_race`),
  [`src/scheduler/scheduler.cpp`](../../src/scheduler/scheduler.cpp) (`child_failed`),
  [`src/cmds/centurion-workflow/handlers/shared/shared.cpp`](../../src/cmds/centurion-workflow/handlers/shared/shared.cpp) (`drive`).
- [ADR-0006](0006-consumer-registered-builtin-workflows.md): built-in evaluators.
- [ADR-0009](0009-runtime-scheduling-policies.md): several processes on one database, fenced.
- [ADR-0014](0014-shared-engine-daemon.md): the daemon lock.
- [ADR-0016](0016-stop-returns-interrupted-evaluations.md): graceful stops hand runs back; this record covers crashes and live owners.
- [docs/schema.md](../schema.md), [docs/data-model.md](../data-model.md).
