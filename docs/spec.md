# Spec: what the engine does

The anchor for the engine's behaviour. It states what the engine does in
its own words and links the documents that hold the detail of one area;
those keep their names and stay the source for their area
([Specialized documents](#specialized-documents)). How the engine is built
is in the [architecture](architecture.md). Why each choice was made is in
the [ADRs](adr/README.md).

Status (2026-12-07): everything below is built unless it says otherwise.

## What the engine is

An embedded, durable, deterministic workflow engine for C++26 programs.
Workflows are sandboxed Lua scripts. Anything that touches the outside world
leaves the script as a typed **activity** that the host program implements.
Every decision and every activity result is recorded in an append-only
history in one SQLite file. The engine guarantees three things:

- **A run survives a crash.** A process that opens the database recovers the
  run and continues from its history. Completed activities don't run again.
- **A run can be replayed.** Evaluating the script again against its history
  reproduces the same decisions. A replay that diverges fails closed: the run
  becomes `nondeterministic`.
- **Effects are accounted for.** Each activity declares how safe it is to
  repeat. One with an outside effect records evidence of what it did, so
  after a crash the engine can tell whether the effect happened instead of
  guessing.

The engine knows nothing specific to AI: it never learns the words model,
prompt, token or tool ([ADR-0033](adr/0033-the-engine-boundary.md)).

## Definitions, bundles and runs

- A **definition** is a workflow's source frozen with its engine version and
  its Lua modules. A run keeps its definition for life, so running runs keep
  their code while new runs use new code.
- A **bundle** is a directory with a manifest and a Lua entry, installed,
  published and retired by version. A start checks its input against the
  bundle's input contract, and only authorized principals may start it.
  Installing a changed bundle under an installed version is refused
  ([CLI, bundles](cli.md#bundles)).
- A **script run** installs one Lua file as a generated definition and
  starts it.
- A start is idempotent for one principal and request key: a retried start
  returns the first answer ([ADR-0002](adr/0002-engine-owned-request-idempotency.md)).
- Every run has owners. Only a run's owners may see, control, signal or
  answer it ([ADR-0003](adr/0003-generic-run-ownership.md),
  [ADR-0014](adr/0014-shared-engine-daemon.md#principals-and-isolation),
  [ADR-0027](adr/0027-own-uid-callers-are-principals-by-scope.md)).
- A run moves through the states in the
  [data model](data-model.md#runs): pending, runnable, running, the waiting
  states, paused, suspended, and an end (completed, failed, cancelled or
  nondeterministic).

## Workflows: the Lua host surface

A workflow runs in a sandbox with no I/O. Every evaluation is a fresh Lua
state that replays the run's history and stops at its next durable command,
so no Lua state outlives an evaluation. What a script may call depends on
its engine version, from `lua-5.5-v0` to `lua-5.5-v11`; each new capability
lands on a new version, and a definition keeps the version it was installed
with. The versions, what each adds and when each is served are in
[host surfaces](cli.md#host-surfaces). In short, the newest surface gives a
workflow:

- activities, with retry and timeout options per call, and failures as
  values ([ADR-0020](adr/0020-call-options-and-failures-as-values.md));
- a safe standard-library subset, JSON and regular expressions
  ([ADR-0007](adr/0007-lua-v5-standard-library-and-json.md),
  [ADR-0008](adr/0008-regular-expressions-over-re2.md)), with table
  iteration in a fixed order ([ADR-0011](adr/0011-deterministic-table-iteration-on-v5.md));
- child runs and fan-out, and detached starts
  ([ADR-0015](adr/0015-child-workflows-and-fan-out.md));
- durable timers ([ADR-0021](adr/0021-durable-timers.md));
- signals from outside the run ([ADR-0022](adr/0022-signals.md));
- questions for a person (`workflow.interact`), answered by the run's owner;
- Lua modules frozen with the definition
  ([ADR-0029](adr/0029-lua-modules-frozen-with-the-run.md);
  [Lua modules](cli.md#lua-modules));
- grants a child keeps from its parent
  ([ADR-0030](adr/0030-capabilities-and-grants-on-the-run.md)).

How to write a workflow that replays (keys, activity names, what never to
do) is in project-standards'
[Lua guide](https://github.com/locusipse/project-standards/tree/main/lua).

## Activities

- An activity has a frozen **contract** in the extension registry: name and
  version, schema digests, effect class and required capabilities.
- Its **effect class** says how safe it is to repeat: `pure`, `idempotent`,
  `reconcilable`, `at_most_once` or `unsafe`. Handlers publish intent and outcome
  **evidence**. After a crash, terminal evidence is accepted without
  repeating the effect; a crash before the intent is retried when the
  handler declares that it publishes its intent first
  ([ADR-0019](adr/0019-intent-gates-dispatch.md)); any other unclear crash
  parks the activity in `reconciliation_required` and the run waits.
  Activity states are in the [data model](data-model.md#activities).
- An attempt holds a **lease** and heartbeats it. A lease that expires is
  recovered by the next scheduler pass.
- A worker claims only the activities it serves
  ([ADR-0010](adr/0010-claim-only-served-activities.md)), and only when the
  type's concurrency limit has room
  ([ADR-0017](adr/0017-claim-only-what-a-lane-can-take.md)).
- A proven outcome larger than its reservation settles in full, marked as an
  overrun ([ADR-0024](adr/0024-proven-overruns-settle-in-full.md)).

## Capabilities, grants, Lua activities and the effect log

- A **capability** is native code the host implements and registers; it is
  the only code that touches the world. The engine ships the interface and
  no capability. A run holds **grants** fixed at its start, and every call
  is checked against them
  ([ADR-0030](adr/0030-capabilities-and-grants-on-the-run.md);
  [capabilities and grants](cli.md#capabilities-and-grants)). A call carries
  its run's root and its definition's identity and origin
  ([ADR-0036](adr/0036-calling-run-provenance-in-capability-context.md)).
- A **Lua activity** is an activity contract implemented in Lua over the
  run's capabilities, retried call by call
  ([ADR-0031](adr/0031-lua-activities-over-capabilities.md);
  [Lua activities](cli.md#lua-activities)).
- Every capability call is recorded in the run's **effect log**, beside the
  history and never read by replay
  ([ADR-0032](adr/0032-the-effect-log.md);
  [the effect log](cli.md#the-effect-log)).

## Coordination and control

- **Run control.** Pause, resume and cancel are durable, from any process
  that opens the database as the run's owner. A pause lets the step in
  flight finish; a cancel interrupts it.
- **Budgets.** Each run gets a resource budget, set by the host's profile or
  per start; a budget that can't admit an attempt fails it, naming the
  ceiling ([ADR-0012](adr/0012-consumer-run-budgets.md);
  [Limits](#limits)).
- **Scheduling.** One scheduler pass reconciles run controls, recovers
  expired leases, fires timers, admits runs and dispatches evaluations and
  activities ([ADR-0009](adr/0009-runtime-scheduling-policies.md)).
  Evaluations hold leases on their runs
  ([ADR-0018](adr/0018-evaluation-leases.md)). Stopping the scheduler hands
  back the runs it interrupted
  ([ADR-0016](adr/0016-stop-returns-interrupted-evaluations.md)).

## Hosting

- **Embedded.** A program opens a `runtime::runtime` over its database,
  calls `recover`, and drives runs with `run_until_settled` (one run, then
  stop), `start` until `stop` (a long-lived scheduler on its own thread), or
  `drain` (by hand, for tests). Other threads reach the scheduler through
  `post`. The guide
  [Embedding the engine](guides/embedding.md#using-it-from-your-project)
  shows the steps.
- **A shared daemon.** `centurion-workflow serve` owns the database and
  serves callers on a Unix socket, each as its own principal
  ([ADR-0014](adr/0014-shared-engine-daemon.md); [protocol](protocol.md)).
  While a daemon serves the file, the CLI starts runs through it
  ([client mode](cli.md#client-mode)).
- **Remote workers.** A process with only the client serves activity
  contracts over the daemon's socket
  ([ADR-0028](adr/0028-remote-workers-through-proxy-handlers.md);
  [remote workers](protocol.md#remote-workers)). A caller or worker can be
  written in any language from the protocol.
- **Other binaries.** A consumer builds its own CLI on the engine's command
  families ([ADR-0025](adr/0025-consumer-binaries-share-the-engine-commands.md);
  [building another binary](cli.md#building-another-binary)).

Which workflow shapes and hosting topologies this covers, shape by shape,
is in [use cases](use-cases.md).

## Durable state

One SQLite file in WAL mode holds the engine's tables, with its own
migration series and version table. A consumer may keep its own tables and
migrations in the same file, may reference engine tables, and writes engine
tables only through engine operations
([ADR-0004](adr/0004-composable-engine-transactions.md),
[ADR-0005](adr/0005-engine-schema-ownership-and-sqlite-layer.md);
[schema](schema.md); [data model](data-model.md)).

## Limits

| Limit | Default | Range | Source |
|---|---|---|---|
| Activity attempts per run tree | 16 | 1 to 1,048,576 | budget validation in `src/store/detail.cppm` |
| Input, result and evidence bytes per run, each | 1 MiB | 1 byte to 1 GiB | as above |
| Live activity attempts per run | 4 | 1 to 65,536 | as above |
| Run deadline | 30 minutes | up to 24 hours | as above |
| One workflow evaluation | 4 MiB of memory, about 1M instructions | fixed | `src/lua/lua.cppm` |
| One Lua activity attempt | 64 MiB of memory, 100M instructions | set per contract | `src/lua/lua.cppm`; [Lua activities](cli.md#lua-activities) |
| Children in a run tree | 64 | fixed | [ADR-0015](adr/0015-child-workflows-and-fan-out.md) |
| Items in one child group | — | 1 to 10,000 | [ADR-0015](adr/0015-child-workflows-and-fan-out.md) |
| One `workflow.sleep` | — | 0 to 30 days | [ADR-0021](adr/0021-durable-timers.md) |
| Unread signals per run | — | at most 1,000; payloads up to 64 KiB | [ADR-0022](adr/0022-signals.md); [schema](schema.md) |
| Effect log payload bytes per run | 64 MiB | set in the run budget | [ADR-0032](adr/0032-the-effect-log.md) |

## Not built yet

Status (2026-12-07). Unordered. Each needs an ADR before it lands, unless
one is named.

- The workflow shapes the engine doesn't support yet: a configurable child
  ceiling, deduplicated starts and exclusive keys
  ([ADR-0023](adr/0023-deduplicated-starts-and-exclusive-keys.md), accepted),
  history rollover and runs over 24 hours, schedules and triggers, pushed
  activity progress and priorities, settling an ambiguous effect from
  outside evidence, cheaper evaluation of long runs, forking a run from
  history, a keyed rate limiter and a content-addressed blob store. Each is described, with the shapes it affects, in
  [use cases](use-cases.md#not-supported-yet).
- A remote worker serving Lua activities: Lua activities run in the
  engine's own worker only ([Lua activities](cli.md#lua-activities)).
- A daemon started on demand that retires when idle
  ([ADR-0026](adr/0026-on-demand-daemon-and-idle-retirement.md), proposed).
- Callers on other machines: the daemon serves a Unix socket only.
- `run history --follow`. Re-run `run history`, use `--wait` on the start,
  or follow the run through the daemon (`run.follow`).
- Bundles embedded in a consumer's binary. Point `bundle install` at a
  directory instead.
- Installable packages and releases. Build the engine as a CMake
  subproject ([embedding](guides/embedding.md#using-it-from-your-project)).

## Specialized documents

| Area | Document |
|---|---|
| The CLI: commands, global options, client mode, exit codes; and the Lua host surfaces, modules, capabilities, effect log and Lua activities | [cli.md](cli.md) |
| The daemon protocol: frames, handshake, operations, remote workers | [protocol.md](protocol.md) |
| Tables, relationships and state machines | [data-model.md](data-model.md) |
| The migration series, and what consumers may do with the schema | [schema.md](schema.md) |
| Workflow shapes and hosting topologies, supported or not | [use-cases.md](use-cases.md) |
| The reusable libraries' API | [libs/README.md](libs/README.md) |
| Examples, one per shape, built and tested | [src/examples/](../src/examples/README.md) |

## Decisions

Every decision behind this behaviour is an ADR, indexed in
[docs/adr/README.md](adr/README.md).
