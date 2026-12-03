# ADR 0015 — Child workflows and fan-out

**Status** · Accepted

## Context

Both consumers need a workflow that starts other workflows
([use cases](../use-cases.md), shapes S6 and S7, gap G3):

- **media-vault.** `LibraryScan` starts one `SourceScan` child per source
  and waits for them. Each `SourceScan` starts one `GalleryIngestion` child
  per gallery, often thousands, and waits (`fanOutAndWait` in
  `src/MediaVaultWorkflows/Runtime/WorkflowExecutionContext.swift`). A
  parent whose children failed still settles **succeeded**: the repository
  records one `workflow_child_failure` finding per failed descendant.
  `GalleryIngestion` also starts `ThumbnailWarmup` children that it doesn't
  wait for (`enqueueFollowUpChildren`). Those keep their lineage but play no
  part in the parent's settlement.
- **Centurion** plans coder waves and a coder/reviewer pipeline. Its
  normative semantics (`docs/tech-spec.md` ~1100-1120 and
  `docs/workflow-engine.md` "Invariants" at `b98cb4aa`) are:
  - every child has one parent command and one frozen definition;
  - parallel children have stable item keys, bounded concurrency,
    deterministic result order, and an explicit `fail_fast` or `collect_all`;
  - cancelling a parent cancels its non-detached children;
  - a parent's completion waits for its owned children;
  - recursion depth, child count and parallelism have ceilings.

  Detached children were deferred there "initially".

What the engine has today:

- **Lineage columns, unused by Lua.** `workflow_runs` has `parent_run_id`,
  `root_run_id` and `parent_command_key`. Run control already walks the
  owned tree through `parent_run_id` (`load_control_tree`): a pause or cancel
  of a run covers its descendants. The store refuses a descendant whose
  policy or budget differs from its root's, and ADR-0012 states that child
  runs inherit their root's budget.
- **One outstanding command per evaluation.** An evaluation ends with
  exactly one disposition (`workflow::evaluation_status`): complete, fail,
  schedule one activity, or request one interaction. The run then waits on
  that single command. Replay re-executes the script and matches each call to
  a recorded command by key and content, in order.
- **No way to start a run from Lua.** S7 works only through a pattern: a
  consumer activity calls `start_bundle_run` with a request key derived from
  the run and the step. S6 doesn't work at all.

Scale matters. A run admits at most 65,536 activity attempts, and the whole
tree shares that count. Each evaluation replays the whole history, so
per-child events in the parent's history make every evaluation O(children).
The Lua sandbox has 4 MiB of memory and a 1,000,000-instruction budget per
evaluation.

The Lua host surface, the history, the schema's invariants and the run state
machine all change, so this needs an ADR. It lands on a new engine version.

## Decision

Add owned child workflows, fan-out groups and detached starts to a new
engine version, **`lua-5.5-v6`** (`host_api::durable_v6`), a superset of v5.
A fan-out group is **one durable command**: the parent waits on it as it
waits on an activity, and the engine, not Lua, starts the children, bounds
their concurrency and settles the group.

### The Lua surface

Inputs and results stay JSON strings, as on v5. Every call takes an
explicit, stable command key first, as `workflow.activity` does.

```lua
-- One owned child: start it and wait. Returns its result JSON.
local summary = workflow.child("scan-source", "media.source_scan", json.encode({ source = id }))

-- A fan-out group: start, bound, wait for all.
local outcome = workflow.children("ingest", {
  workflow    = "media.gallery_ingestion",       -- default for every item
  items       = { { key = "g-01", input = "{...}" }, { key = "g-02", input = "{...}" } },
  concurrency = 8,                               -- 1 to 256; default 8
  on_failure  = "collect_all",                   -- or "fail_fast"; required
})
-- outcome = { total = 2, succeeded = 1, failed = 1, cancelled = 0, skipped = 0,
--             failures = { { key = "g-02", status = "failed", error = "{...}" } },
--             failures_truncated = false, triggered_by = nil }
local status, body = workflow.child_result("ingest", "g-01")  -- "completed", result JSON

-- Start and forget: a detached run. Returns its run id at once.
local run_id = workflow.start("warmup", "media.thumbnail_warmup", json.encode({ gallery = id }))
```

- **`workflow.child(key, workflow, input [, options])`** is a group of one
  with `fail_fast`. It returns the child's result. If the child doesn't
  complete, the parent fails with `child_failed`, and the error carries the
  child's run id, status and error. This is how an activity failure behaves
  today. A script that needs the failure as a value uses `workflow.children`
  with `collect_all`.
- **`workflow.children(key, spec)`** starts a group and waits until it
  resolves.
  - `items` is an array of `{key, input, workflow?}`. Item keys are unique
    within the group, 1 to 128 bytes from the liveness-label charset.
  - The array order is the **start order and the result order**.
  - A group has at most 10,000 items. The items table must also fit in the
    evaluation's memory, which in practice limits each input to a few
    hundred bytes at that size. Pass references, not data (S20).
- **`on_failure`** decides when the group resolves.
  - `collect_all` resolves when every item has settled.
  - `fail_fast` resolves at the first item that doesn't complete (failed,
    cancelled, nondeterministic or refused). The engine then cancels the
    items that have started and marks the rest `skipped`.
- **The outcome** is a summary table, not a list of results: counts by
  status, and the failures in item order (the first 100, with
  `failures_truncated`). `triggered_by` names the item that resolved a
  `fail_fast` group. Results are read on demand with
  **`workflow.child_result(key, item_key)`**, which returns the item's
  status and its result or error JSON. Only items settled before the group
  resolved have a result; any other returns `"unsettled"`. A parent that
  fans out to thousands of children never holds all their results at once.
- **`workflow.start(key, workflow, input [, options])`** starts a **detached**
  run (S7) and returns its id. The parent neither waits for it nor owns it.
- **`workflow`** names an installed bundle (`name`, or `name@version`) or a
  consumer-registered built-in ([ADR-0006](0006-consumer-registered-builtin-workflows.md)).
  - A bare name resolves to the published version when the command is
    first recorded, and is frozen there. A replay never re-resolves it.
  - The run's owning principal must be authorized for the bundle, and each
    input must satisfy the bundle's input contract.
  - A refusal is the item's outcome (`refused`, with the reason). It doesn't
    stop the evaluation.
  - A child may use any engine version. Its definition is its own.

### What history records

The parent's history stays O(groups), not O(children):

| Event | When | Payload |
|---|---|---|
| `children.requested` | the evaluation that issues `child` or `children` commits | command key, item count, concurrency, `on_failure`, and a SHA-256 **group digest** over the ordered `(item_key, definition_id, input_sha256)` list |
| `children.resolved` | the group's wait condition holds | command key, counts, `triggered_by`, and `settled_through`: the last settlement ordinal the outcome includes |
| `child.started` | a detached start commits | command key, the new run id, its definition |
| `workflow.closing` | the script finishes while owned children are live | the decided outcome (result or error), held until they are terminal |

The items live in a new table, **`workflow_child_items`**. Each row holds:

- the parent run, the command key and the item key;
- the item's ordinal, its resolved definition, its input and the input's
  hash;
- `child_run_id`, set when the child starts;
- `status`: `waiting`, `started`, `settled` or `skipped`;
- `settle_ordinal` (1, 2, 3 … within the group, in commit order) and the
  child's terminal status.

The child's run carries `parent_run_id`, `root_run_id` (the parent's root) and
`parent_command_key`, as the columns already intend.

**Determinism on replay.** Replay matches the issued command against
`children.requested`, by key and by group digest. A different item set,
order, input or target makes the run `nondeterministic`, as a changed
activity input does. The outcome Lua sees is computed from the items whose
`settle_ordinal` is at most the recorded `settled_through`, and
`child_result` reads the terminal child's row, which is immutable. Children
that settle after the group resolved, such as the cancellations `fail_fast`
causes, never change what a replay sees. Which child failed first is
recorded, not re-decided.

### One outstanding command, kept

The rule stays: an evaluation ends with one disposition, and the run waits
on one command.

- **Two new dispositions.** `start_children` carries the group and moves the
  run to a new status, `waiting_children`. `start_detached` carries a
  detached start. It commits the new run and `child.started` and makes the
  parent runnable again, so a detached start costs one extra evaluation.
- **No futures, no select.** Lua can't start a group and keep scheduling
  activities while the group runs. The concurrency is inside the group,
  where the engine owns it. A later ADR can add a `select` over several
  outstanding commands if a consumer needs one.
- **A parent is evaluated once per group**, when the group resolves, not
  once per child settlement.

### How the engine runs a group

- **The pass gains a step**, between admitting pending runs and dispatching
  evaluations ([ADR-0009](0009-runtime-scheduling-policies.md)): **start
  children**.
  - For each open group whose parent has no control intent, it creates child
    runs for `waiting` items, in ordinal order, until the group's
    `concurrency` items are live.
  - It skips this while the root's child ceiling is exhausted.
  - Each start is one transaction: the child run, its owners (copied from
    the root's `run_owners`), and the item set to `started`.
  - The children are then admitted and evaluated like any run. This is a
    reordering of the pass, and the ADR records it as one.
- **Settling a child settles its item** in the same transaction as the
  child's terminal transition:
  - the item takes the group's next `settle_ordinal`;
  - if the group's condition now holds, `children.resolved` is appended to
    the parent and the parent becomes `runnable`;
  - under `fail_fast`, the same transaction requests cancellation of the
    group's started children (control origin: the parent) and marks its
    `waiting` items `skipped`.
- **A parent finishes only after its owned children.** If the script
  completes or fails while owned children are still live, the engine
  records `workflow.closing` with the outcome, requests their cancellation,
  and keeps the run in `waiting_children`. Owned children are those of a
  `fail_fast` group that resolved early, or of a group the parent abandoned
  by failing. The terminal status is written once the last child is
  terminal. A caller that sees `completed` knows the whole owned tree is
  done.

### Lineage, ownership, budgets

- **Owned children** sit in the parent's tree:
  - `parent_run_id` is the parent and `root_run_id` the root;
  - they share the root's policy and budget (the existing invariant);
  - their owners are the root's, so the principal that sees the parent sees
    its children (ADR-0003, ADR-0014);
  - depth is limited to 8 levels below the root, and a deeper start is
    `refused`.
- **Detached runs** are new roots:
  - `parent_run_id` is null, so no control reaches them through the parent;
  - two new nullable columns, `started_by_run_id` and
    `started_by_command_key`, record where they came from;
  - they take the parent's owners and a fresh budget from the starting
    runtime's profile (provenance `profile`, ADR-0012);
  - a detached start is idempotent by its command: replay finds the recorded
    run id and never starts another.
- **Children count against the root's budget.** The tree is the unit of
  accounting, which is what bounds a runaway fan-out:
  - attempts, live attempts, bytes and the deadline are tree-wide;
  - the budget gains **`child_ceiling`**, the number of owned child runs
    started over the tree's life. The default is 64 and the maximum 65,536.
    Values set on a start or a profile follow ADR-0012's provenance rules.
  - The attempt ceiling's upper bound rises from 65,536 to 1,048,576
    (2^20). Its default stays 16. A `LibraryScan` over 20 sources of 2,000
    galleries, at three activities a gallery, needs about 120,000 attempts
    in one tree. ADR-0012 is not edited; this ADR records the new bound.
  - The 24-hour bound on the run deadline is unchanged and tree-wide. Longer
    campaigns wait on the history-rollover and deadline gap (S5, S17).

### Control

- **Cancel** of a parent cancels its owned descendants (unchanged,
  `load_control_tree`) and marks every `waiting` item `skipped`.
- **Pause** of a parent pauses its owned descendants and stops new child
  starts. **Resume** releases the matching lineage, and starts continue.
- **A child controlled on its own** works like any run. A child cancelled
  by its owner settles `cancelled`, which counts as a failure for its group.
  A paused child holds its group open until it is resumed.
- **Detached runs** are never reached by the parent's controls.

### A parent that succeeds with failed children

`collect_all` exists for this. The group resolves when all items have
settled, the outcome lists the failures as values, and the script decides:
`SourceScan` completes with a result that names the failed galleries, as
media-vault's findings do today. The engine keeps the durable record in
`workflow_child_items` and in each child's run. It never fails a parent on a
child's behalf except through `fail_fast` or `workflow.child`, which the
script chose.

### Scale

| Cost | Grows with | For 5,000 children |
|---|---|---|
| Parent history | groups | 2 events per group |
| Parent evaluations | groups | 1 per group, plus 1 to issue it |
| Rows | children | 5,000 item rows and 5,000 child runs, each with its own short history |
| Parent memory at fan-in | what the script reads | the summary, plus each `child_result` it asks for |
| Item table built in Lua | children × input size | must fit the 4 MiB sandbox; inputs are references |

Settlement writes one item row in the child's terminal transaction. The
start step writes one run per free slot. Both are bounded by the scheduler's
existing concurrency limits.

### Schema

One reversible migration pair, `0002_child_workflows`, adds:

- `workflow_child_items`;
- the `waiting_children` status, in the run state machine and in
  `run_control_outcomes`. SQLite can't alter a check constraint, so both
  tables are rebuilt;
- `started_by_run_id` and `started_by_command_key` on `workflow_runs`;
- `child_ceiling` and its usage on `run_resource_budgets`.

[Schema](../schema.md) and the diagrams in the [data model](../data-model.md)
change with it. Earlier engine versions never issue these commands, so
their histories replay unchanged.

## Consequences

- S6 and S7 become workflow code. media-vault's `LibraryScan` →
  `SourceScan` → `GalleryIngestion` → `ThumbnailWarmup` chain is three
  `workflow.children` calls and one `workflow.start`. Centurion's coder
  waves are groups with `fail_fast`.
- Fan-out costs the parent two events and one evaluation per group, however
  many children it has.
- `waiting_children` is a new status. Consumers that switch on run status
  (the CLI's renderers, `runtime::settled`, which treats it as unsettled)
  must handle it.
- The pass gains a step, and the run state machine gains a status and its
  transitions. Both need tests at the scheduler and store levels, including
  a crash between a child's terminal commit and the parent's wake.
- A tree-wide budget means one large fan-out can starve its siblings of
  attempts. That is deliberate, and visible as `resource_exhausted`.
- `run show` and ADR-0014's `run.get` should report a group's counts. The
  parent's follow stream shows only `children.requested` and
  `children.resolved`; progress per child comes from following the child
  or from those counts.

## Alternatives considered

1. **Children as activities** (today's S7 pattern, extended to waiting). An
   activity would hold a lease for the child's whole life. Cancellation
   wouldn't propagate, the child's budget would be separate, and lineage
   would be invisible to the store. Rejected; the pattern remains fine for
   detached starts on v5.
2. **One history event per child start and settlement.** It is simple, and
   each child's progress would show in the parent's stream. But history and
   every evaluation become O(children): 10,000 events for a 5,000-gallery
   scan, replayed on each evaluation. Rejected in favour of a digest and
   item rows.
3. **Futures in Lua** (`start` returns a handle, `await` later, several
   outstanding commands). More expressive, but it ends the one-command rule
   and makes replay ordering depend on which command settles first.
   Deferred to a later `select` ADR.
4. **Creating every child run up front, `pending`.** Admission would know
   nothing of the group's bound, and `fail_fast` would leave thousands of
   pending runs to cancel. Rejected.
5. **A separate budget per child.** It would avoid the raised attempt bound,
   but a fan-out could then consume without limit. Rejected for owned
   children; detached runs get their own.
6. **Lua closures as children.** Command identity must be serializable, so
   children are named workflows with JSON inputs, as Centurion decided.
   Rejected.

## Questions settled at acceptance

The owner accepted the decision as written, so each question below takes the
answer this ADR proposes. Any of them can be reopened by a later ADR.

1. Is raising the attempt ceiling's bound to 2^20 right, or should a group be
   able to give each child a budget slice of its own?
2. Should the 24-hour run-deadline bound stay tree-wide until the deadline
   gap (S17) has its own ADR?
3. A parent that finishes with live owned children waits for them
   (`workflow.closing`), as Centurion specified. Is that preferred to
   cancelling them and settling the parent at once?
4. Should `workflow` also accept generated script definitions, or only
   bundles and built-ins?
5. Are the defaults right: concurrency 8, at most 10,000 items per group,
   `child_ceiling` 64, depth 8?

## References

- [Use cases](../use-cases.md): S6, S7, S8, S19, S20, H3, the gap table (G3).
- [ADR-0003](0003-generic-run-ownership.md) (run owners),
  [ADR-0006](0006-consumer-registered-builtin-workflows.md) (built-ins),
  [ADR-0009](0009-runtime-scheduling-policies.md) (the pass),
  [ADR-0011](0011-deterministic-table-iteration-on-v5.md) (outcome tables
  iterate deterministically),
  [ADR-0012](0012-consumer-run-budgets.md) (budgets, provenance),
  [ADR-0014](0014-shared-engine-daemon.md) (callers see children through
  their owners; proposed).
- `src/workflow/workflow.cppm` (`evaluation_status`, `replayed_command`),
  `src/lua/lua.cppm` (`host_api`), `src/store/detail.cppm`
  (`load_control_tree`), `src/store/workflow.cpp` (descendants share the
  root's budget), `migrations/0001_engine_core.up.sql` (`workflow_runs`).
- Centurion at `b98cb4aa`: `docs/workflow-engine.md` (planned child
  workflows, run control, invariants), `docs/tech-spec.md` ~1100-1120,
  `docs/gap-analysis.md` ~420-431.
- media-vault: `src/MediaVaultWorkflows/Runtime/WorkflowExecutionContext.swift`
  (`fanOutAndWait`, `enqueueFollowUpChildren`), `Workflows/LibraryScan.swift`,
  `Workflows/SourceScan.swift`, `Store/WorkflowRepository.swift` (child
  failures recorded as findings).
