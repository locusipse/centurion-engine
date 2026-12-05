# ADR 0023 — Deduplicated starts and exclusive keys

**Status** · Proposed

## Context

media-vault puts two keys on every workflow it starts
([use cases](../use-cases.md), shape S13):

- **A deduplication key.** A second request for the same work joins the run
  already doing it, instead of starting another. A source scan requested
  twice while the first is still scanning is one scan; its spec says the
  runner "should return the active run instead of creating another one".
- **A concurrency key, with a limit of one.** At most one run per key is
  active, and the next one waits for it rather than being refused: one
  face scan per workspace, one ingestion per gallery. Its admission queues
  a candidate until the key is free.

The two usually name the same resource (`gallery_ingestion` uses the
gallery for both), but not always (`face_scan` deduplicates per request
and excludes per workspace).

What the engine has:

- **Idempotent starts** ([ADR-0002](0002-engine-owned-request-idempotency.md)).
  A request key makes a start idempotent for one principal and key, and
  replays its outcome forever, finished runs included. That is a retry
  guard, not "join whatever is running now": two callers with different
  keys, or one caller after the first run ended, get separate runs.
- **Admission.** A new run is `pending` until a scheduler pass admits it
  (`workflow_worker::admit_pending`, `pending` to `runnable`). Nothing
  holds a run back there today.
- **Lanes** ([ADR-0017](0017-claim-only-what-a-lane-can-take.md)) bound how
  many attempts of an activity *type* run at once, across runs. They say
  nothing about which *runs* may be active together.
- **Owners** ([ADR-0003](0003-generic-run-ownership.md)) are rows in
  `run_owners`: immutable once written, all of one lineage kind per run, and
  new rows may be added.

A consumer can't build either key on top: a check-then-start from outside
races with another caller doing the same, and holding a run back needs the
admission step. The schema, the start API and the run lifecycle change, so
this needs an ADR.

## Decision

A start may carry a **dedup key** and an **exclusive key**. Both are opaque
strings the consumer computes (media-vault would derive them from the
workflow and its input, as it does today), frozen on the run when it is
created. Neither changes the Lua surface or any engine version.

### Dedup keys: a start joins the active run

- **Scope.** A dedup key is scoped to the workflow's name: the bundle name
  for a bundle start, the definition name for a script run. Two workflows
  can use the same key without meeting.
- **What "active" means.** A run is active for its dedup key from creation
  until it reaches a terminal status (`completed`, `failed`, `cancelled`,
  `nondeterministic`). Paused, suspended and waiting runs are active. A
  start after the run ended creates a new run.
- **A start with a key that has an active run joins it** instead of
  creating one. It returns that run, marked `joined`, and its input is
  ignored: the key says it is the same work. The version a bundle start
  resolves doesn't matter either; the joined run keeps its own.
- **Who may join.** A join is authorized as a start would be: the caller
  must be allowed to start that workflow (a bundle's authorized principals,
  or, for a script run, the same principal). The joiner is then added to
  the run's owners, with the run's lineage kind, so it can follow, pause,
  signal and answer the run it was handed. A joiner whose lineage kind
  differs from the run's is refused `conflict`, since one run has owners of
  one kind.
- **Enforced by the database.** A partial unique index allows one active
  run per scope and key, so two concurrent starts can't both create one:
  the loser of the race reads the winner's run and joins it, in the same
  transaction as its ledger entry.
- **With a request key.** The request ledger still applies first: a retried
  start replays its first outcome, `created` or `joined`, with the same run.

### Exclusive keys: one admitted run per key

- **Scope.** An exclusive key is global to the database, because it names
  a resource (a gallery, a workspace) that runs of different workflows may
  share. Consumers prefix keys to keep them apart.
- **Holding.** A run holds its key from the pass that admits it until it
  reaches a terminal status, whatever it does between: waiting, paused or
  suspended runs keep it. The run's terminal transition releases it in the
  same transaction, as a child's terminal transition settles its item
  ([ADR-0015](0015-child-workflows-and-fan-out.md)).
- **Queueing.** A run whose key is held stays `pending`. Each scheduler
  pass admits pending runs in creation order and skips one whose key is
  held, so the next run for a key is admitted in the pass after the holder
  ends. There is no new run status: `pending` already means "created, not
  yet admitted", and a blocked wait reports which key and which run hold it
  back.
- **Enforced by the database.** A partial unique index allows one holder
  per key, so two processes admitting at once can't both take it; the loser
  leaves its run pending.
- **One key per run**, and a limit of one. Neither consumer needs a run to
  hold several resources or a key to admit several runs. Several keys could
  come later as an all-or-nothing admission (no deadlock, since nothing is
  held while waiting).
- **Control.** A queued run can be paused or cancelled like any pending
  run. Cancelling it releases nothing, since it held nothing.

### Surface and schema

- **Starts.** `runtime::script_start` and the bundle start request gain
  `dedup_key_` and `exclusive_key_`, each 1 to 256 bytes with no control
  characters, or empty. Start results gain `joined_`. The CLI's `run start`
  and `script run` take `--dedup-key` and `--exclusive-key`, and print
  `joined` for a joined run.
- **Inspection.** `run show` prints a run's keys; the blocked reason of a
  queued run names the key and the run holding it.
- **Schema.** Migration 0007 adds nullable columns to `workflow_runs`
  (`dedup_scope`, `dedup_key`, `exclusive_key`, and the flags
  `dedup_active` and `exclusive_held`), two partial unique indexes over the
  flagged rows, and a trigger that clears both flags in a run's terminal
  transition. `ALTER TABLE ... ADD COLUMN` needs no rebuild. Its down
  migration refuses while a run is queued behind a held key, so no run is
  admitted early by losing the constraint.
- **Children and detached starts** carry no keys. A Lua surface for keys on
  `workflow.start` can come with a later engine version.

### Alternatives considered

- **Locks taken from the script (`workflow.lock(name)`)** would exclude only
  part of a run, but need deadlock detection, a lease when a run stops
  without releasing, and a new engine version. Whole-run keys cover both
  consumers' cases.
- **Refusing a duplicate instead of joining** is what the request ledger
  already does for a reused key; both consumers want the running run back.
- **A key limit above one** (a semaphore) is what lanes do for activity
  types; no consumer has asked for it per run.
- **A new `queued` run status** would rebuild `workflow_runs` again for a
  state `pending` already describes.

## Consequences

- **S13 is covered**: media-vault's dedup and concurrency keys map onto
  start options, enforced by SQLite indexes rather than check-then-act.
- **Admission does more.** Each pass skips pending runs whose key is held;
  with many runs queued behind one key, it scans them each pass. An index
  on the pending runs' keys keeps that bounded.
- **Joining shares a run.** The joiner becomes an owner, so it can cancel
  the work the first caller started. That is the point (both asked for it),
  but it is a wider grant than an idempotent replay gives.
- **Fairness is creation order per key**, and a long holder starves the
  runs behind it. A run deadline ([ADR-0012](0012-consumer-run-budgets.md))
  still bounds a holder.
- **History rollover** (`continue_as_new`, not built) will have to pass a
  run's keys to its continuation in the same transaction, so the key is
  never free in between.

## References

- [Use cases](../use-cases.md), shape S13 and its gap row.
- media-vault `docs/tech_spec.md` (the `concurrency_key` contract) and
  `WorkflowCoordinator+Admission.swift` (the concurrency admission value).
- [ADR-0002](0002-engine-owned-request-idempotency.md),
  [ADR-0003](0003-generic-run-ownership.md),
  [ADR-0015](0015-child-workflows-and-fan-out.md),
  [ADR-0017](0017-claim-only-what-a-lane-can-take.md).
- Affected: `migrations/`, `src/store` (`create_run`, starts, admission),
  `src/workflow` (`admit_pending`), `src/runtime` (starts, blocked reason),
  the CLI's `run start`, `script run` and `run show`.
