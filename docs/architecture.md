# Architecture

How the engine's code is laid out and which way its dependencies point. The
general rules are the [conventions](https://github.com/locusipse/project-standards/blob/main/cpp/docs/organization.md); this page
applies them to the engine. What the engine does (replay, the Lua host,
activities, limits) is in the [spec](spec.md); why each choice was made is in
the [ADRs](adr/README.md).

## Names

- The project prefix is `centurion.engine`. A module is
  `centurion.engine.<name>` and its namespace is `centurion::engine::<name>`.
  The directory names `libs/` and `cmds/` do not appear in module names.
- A binary's own modules are `centurion.engine.cmd.<binary>.<name>`, with
  the binary's name in `snake_case`: `centurion.engine.cmd.centurion_workflow.application`.
  They are private to the executable target.
- An example's modules are `centurion.engine.example.<example>.<name>`, with
  the example's name in `snake_case`: `centurion.engine.example.hello_activity.greeter`.
- A module's CMake target is `centurion_engine_<name>` with the alias
  `centurion_engine::<name>`. Consumers link the alias.
- The library is `centurion-engine`; its CLI binary is `centurion-workflow`.

Recorded in [ADR-0001](adr/0001-conventions-naming-and-public-dependencies.md).

## Layers

```mermaid
flowchart LR
  cmd["cmd<br/>src/cmds/centurion-workflow"] --> domain["domain<br/>src/&lt;domain&gt;"]
  example["example<br/>src/examples/&lt;example&gt;"] --> domain
  domain --> lib["lib<br/>src/libs/&lt;library&gt;"]
  cmd --> lib
  example --> lib
  lib --> vendor["third-party<br/>vendor/"]
```

| Layer | Directory | Holds |
|---|---|---|
| lib | `src/libs/<library>/` | facilities with no workflow concepts: version, error, JSON, logging, async, notify, crypto, command-line parsing, the daemon protocol's wire format |
| domain | `src/<domain>/` | the engine itself: store, workflow, lua, activity, extension, capability, the scheduler, the runtime composition, the daemon's transport, and the command families any binary can add |
| cmd | `src/cmds/<command>/` | a binary: its entry point and the assembly of its command tree |
| example | `src/examples/<example>/` | a small consumer of the engine, built and tested but never installed ([examples](../src/examples/README.md)) |

`cmake/architecture.cmake` enforces this at configure time: libraries depend
only on libraries, a domain module depends on libraries and on domains it is
explicitly allowed to use (`centurion_engine_allow_domain_dependency`), a
command depends on libraries and domains, an example on those and on other
examples' modules (their shared `support`), and the graph must be acyclic. Targets are created only through
`centurion_engine_add_module()` and `centurion_engine_add_executable()` in
`cmake/targets.cmake`, which apply C++26, `import std`, warnings and
sanitizers and register the target with the checker.

## Module map

Every module of this repository. "Status" is its current state. Which
Centurion module each one came from, and in which extraction phase, is
[history](extraction-plan.md#9-where-each-module-landed).

| Engine module | Layer | Holds | Status |
|---|---|---|---|
| `version` | lib | the engine's version | built |
| `async` | lib | executors and tasks | built |
| `notify` | lib | commit notifications between connections | built |
| `wire` | lib | the daemon protocol's framing, handshake and envelope ([protocol](protocol.md), [ADR-0014](adr/0014-shared-engine-daemon.md)) | built |
| `crypto` | lib | digests and identifiers | built |
| `error` | lib | the error type every module returns | built |
| `json` | lib | JSON over Glaze | built |
| `log` | lib | logging over Quill | built |
| `cli` | lib | command trees, global options, help and usage, over CLI11 | built |
| `store.sqlite` | domain | the SQLite layer: connection, transactions, helpers, migrator | built |
| `store` | domain | the engine schema and its repositories: workflows, activities, run control, interactions, bundles | built |
| `workflow` | domain | runs, their history and the workflow worker | built |
| `activity` | domain | activities, attempts, leases, evidence and reconciliation | built |
| `extension` | domain | the registry of activity contracts and handlers | built |
| `capability` | domain | the capability interface a host implements, the registry of what a runtime serves, the grant check every call passes, and an attempt's calls recorded in the effect log ([ADR-0030](adr/0030-capabilities-and-grants-on-the-run.md), [ADR-0032](adr/0032-the-effect-log.md)) under ADR-0031's retry rules. The engine ships no capability | built |
| `lua` | domain | the sandboxed evaluator and its host surfaces; also runs Lua activities on `lua-5.5-activity-v1` ([ADR-0031](adr/0031-lua-activities-over-capabilities.md)) | built |
| `scheduler` | domain | the pass and when it runs ([ADR-0009](adr/0009-runtime-scheduling-policies.md)), including run-control reconciliation | built |
| `runtime` | domain | the composition: open, recovery, bundle loading and starts, and starting the scheduler ([Runtime composition](#runtime-composition)) | built |
| `client` | domain | the daemon's C++ client: connect, handshake, call an operation, follow a run, and serve activities as a remote worker ([protocol](protocol.md)) | built |
| `transport` | domain | the daemon lock and the Unix-socket server: handshake, principals, reads, following, mutations posted to the scheduler's thread, and remote workers through proxy extensions ([protocol](protocol.md), [ADR-0028](adr/0028-remote-workers-through-proxy-handlers.md)) | phase 3 worker operations built |
| `commands` | domain | the command families, one per domain, for any binary ([ADR-0025](adr/0025-consumer-binaries-share-the-engine-commands.md), [CLI](cli.md#layout)) | built |
| `centurion-workflow` | cmd | the engine's binary: every command family with its own defaults ([CLI](cli.md)) | built |

`centurion.engine.store` is split by area rather than kept as one
implementation unit: `:api` (an exported partition with the types and
repository classes), `:detail` (an internal partition with the helpers the
repositories share), and one implementation unit per repository
(`workflow.cpp`, `activity.cpp`, and in P2c `control.cpp`, `interaction.cpp`
and `bundle.cpp`).

Domain edges, declared in `src/CMakeLists.txt` and enforced at configure
time: `workflow`, `activity`, `extension` and `lua` build on `store`;
`extension` builds on `activity`; `capability` builds on `store`; `lua` builds on `workflow`, `extension` and `capability`;
`scheduler` builds on `workflow` and `activity`; `runtime` builds on all of
them; `transport` builds on `runtime` and the domains it serves remote
workers from; `commands` builds on `runtime`, `transport` and `client`.
`client` uses only libraries. Tests may cross these edges (the workflow
worker's tests evaluate through `lua`).

```mermaid
flowchart BT
  workflow --> store
  activity --> store
  extension --> store
  extension --> activity
  capability --> store
  lua --> store
  lua --> workflow
  lua --> extension
  lua --> capability
  scheduler --> store
  scheduler --> workflow
  scheduler --> activity
  runtime --> scheduler
  runtime --> lua
  runtime --> capability
  transport --> runtime
  transport --> extension
  transport --> capability
  commands --> runtime
  commands --> transport
  commands --> client
```

The diagram leaves out edges a module also reaches through another (for
example `runtime` to `store`); `src/CMakeLists.txt` lists them all.

Each domain module is its own domain directory under `src/` (for example
`src/store/`), with its allowed edges declared next to it, mirroring the
imports listed in the [extraction plan](extraction-plan.md#library-modules-srclib).

What each library is for, and how the `etc` replacements differ from `etc`,
is in [libraries](libs/README.md).

## Runtime composition

`runtime::runtime` assembles one process's engine. `runtime::open` opens and
migrates the database, registers the Lua host surfaces (`lua-5.5-v3` and
`lua-5.5-v4` only when the options carry an `extension::registry`) and
composes the store's repositories, the workflow and activity workers and the
scheduler. Nothing runs until the host calls `recover`, which suspends runs
an earlier process left mid-evaluation and releases expired activity leases.
Then the host drives the scheduler in one of three ways: `run_until_settled`
for one run, `start` until `stop` on a thread of its own, or `drain` by hand.
Work from other threads reaches the scheduler's thread through `post`.

Each scheduler pass reconciles run controls and expires interactions,
recovers expired leases, fires due timers, admits pending runs, and then
dispatches evaluations and activities up to its limits
([ADR-0009](adr/0009-runtime-scheduling-policies.md)). An evaluation is a
fresh Lua state that replays the run's history against its frozen source and
stops at its next durable command; nothing in Lua outlives it. An activity is
claimed under a lease by a worker that serves its type
([ADR-0010](adr/0010-claim-only-served-activities.md)), runs its handler, and
completes with its result and evidence, which makes the run runnable again.

### Start and settle an embedded run

```mermaid
sequenceDiagram
  participant Host as Host program
  participant RT as runtime
  participant Sch as scheduler
  participant Lua as lua (fresh state)
  participant Ext as activity handler
  participant DB as SQLite store
  Host->>RT: open(options), recover()
  Host->>RT: start_bundle_run(name, input)
  RT->>DB: insert run (pending), owner, request key
  Host->>RT: run_until_settled(run, timeout)
  RT->>Sch: pass
  Sch->>DB: admit run (runnable)
  Sch->>Lua: evaluate(source, history)
  Lua-->>Sch: command: activity(key, type, input)
  Sch->>DB: append command, insert activity (waiting_activity)
  Sch->>Ext: claim under a lease, run handler
  Ext-->>Sch: result (and evidence)
  Sch->>DB: complete attempt, append result event (runnable)
  Sch->>Lua: evaluate again: replays, then complete(result)
  Sch->>DB: run completed
  RT-->>Host: settled run
```

### Recover after a crash

A process that stops mid-run leaves its state in the store. The next one to
open the database recovers it. An activity's effect class decides what
recovery may do with an attempt that never finished
([ADR-0019](adr/0019-intent-gates-dispatch.md); the
[at-most-once example](../src/examples/at-most-once/README.md)).

```mermaid
sequenceDiagram
  participant Host as New process
  participant RT as runtime
  participant DB as SQLite store
  Host->>RT: open(options), recover()
  RT->>DB: runs left running: suspend, then resume (auto_resume)
  RT->>DB: attempts whose lease expired
  alt terminal evidence recorded
    RT->>DB: accept the recorded outcome, no repeat
  else idempotent or pure, or no intent published yet
    RT->>DB: activity back to pending, retried
  else effect may have happened
    RT->>DB: park in reconciliation_required, the run waits
  end
  Host->>RT: start() or run_until_settled
```

### A daemon, a caller and a remote worker

`serve` takes the daemon lock and serves the [protocol](protocol.md) on a
Unix socket. Mutations a caller sends are posted to the scheduler's thread;
a remote worker's contracts are served by proxy handlers in the daemon
([ADR-0028](adr/0028-remote-workers-through-proxy-handlers.md)).

```mermaid
sequenceDiagram
  participant C as Caller (client)
  participant D as Daemon (transport + runtime)
  participant W as Remote worker (client::worker)
  participant DB as SQLite store
  W->>D: handshake, worker.register(contracts)
  C->>D: handshake (principal), run.start_bundle
  D->>DB: start run, owned by the principal
  C->>D: run.follow(run)
  D->>DB: evaluation schedules an activity
  W->>D: activity.claim
  D-->>W: attempt and input
  W->>D: activity.heartbeat, activity.evidence
  W->>D: activity.complete(result)
  D->>DB: record result, run continues
  D-->>C: history events, then the run's end
```

### A Lua activity calling capabilities

A Lua activity runs on a thread of its own and reaches the world only
through the run's granted capabilities; each call is written to the effect
log before and after it runs ([ADR-0031](adr/0031-lua-activities-over-capabilities.md),
[ADR-0032](adr/0032-the-effect-log.md)).

```mermaid
sequenceDiagram
  participant Lua as Lua activity (lua-5.5-activity-v1)
  participant Cap as capability module (attempt calls)
  participant Log as effect log (capability_calls)
  participant Impl as host capability
  Lua->>Cap: capability.call(name, input)
  Cap->>Cap: check the run's grant
  Cap->>Log: memoized from an earlier attempt?
  alt finished before
    Log-->>Lua: recorded value (memoized)
  else
    Cap->>Log: write call started
    Cap->>Impl: call
    Impl-->>Cap: value and record form
    Cap->>Log: settle finished or failed
    Cap-->>Lua: value
  end
```

## Related construction documents

- [Libraries](libs/README.md): the `src/libs/` modules.
- [Dependencies](dependencies.md) and [vendor/](../vendor/README.md):
  third-party packages and how to add one.
- [Toolchain](toolchain.md): compilers, presets and gates.
- [Schema](schema.md): the migration series.
- [CLI layout](cli.md#layout): where a binary's handlers go, and
  [building another binary](cli.md#building-another-binary).

## Tests

Unit and component tests sit next to their module as `*.t.cpp` and build into
`<target>_tests`, one binary per module, registered with CTest per case.
Centurion's `tests/<module>/` suites move next to the module they test.
System scenarios (for example the CLI's install, run, replay and export
flow) go in `integration_tests/<domain>/`.

Store tests open their databases through
[`src/store/store_testing.hpp`](../src/store/store_testing.hpp). The default
is `memory_database`, a uniquely named in-memory database on SQLite's memdb
VFS that every connection to its path shares. Tests that make a claim about
the file use `file_database`, a SQLite file in its own temporary directory:
committed state surviving a reopen, WAL mode, or contention between
connections. Any path the store opens can be in memory, because
`store::database` asks SQLite whether the database has a file rather than
matching `:memory:`.

A module whose fixtures another module's tests need keeps them in a
`<module>_testing.hpp` next to its tests, in the namespace
`centurion::engine::<module>::testing`. The scheduler's tests reuse
[`activity_testing.hpp`](../src/activity/activity_testing.hpp) and
[`workflow_testing.hpp`](../src/workflow/workflow_testing.hpp) that way.
