# Architecture

How the engine's code is laid out and which way its dependencies point. The
general rules are the [conventions](https://github.com/locusipse/project-standards/blob/main/cpp/docs/organization.md); this page
applies them to the engine. What the engine does at runtime (replay, the Lua
host, activities) is in the [host surfaces](cli.md#host-surfaces), the
[data model](data-model.md) and the [ADRs](adr/README.md).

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

```text
src/cmds/centurion-workflow ──► src/<domain> ──► src/libs/<library> ──► vendor/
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

Where each Centurion module lands. "Status" is the current state of this
repository.

| Engine module | Layer | From Centurion | Phase | Status |
|---|---|---|---|---|
| `version` | lib | (new) | P0 | built |
| `async` | lib | `centurion.async`, without `io_executor` | P1 | built |
| `notify` | lib | `centurion.notify` | P1 | built |
| `wire` | lib | (new, [ADR-0014](adr/0014-shared-engine-daemon.md)) the daemon protocol's framing, handshake and envelope ([protocol](protocol.md)) | after P4 | built |
| `crypto` | lib | `centurion.crypto` | P1 | built |
| `error` | lib | `etc.error` | before P2 | built |
| `json` | lib | `etc.json` (over Glaze) | before P2 | built |
| `log` | lib | `etc.log` (over Quill) | before P2 | built |
| `store.sqlite` | domain | the SQLite layer of `centurion.store` (connection, transactions, helpers, migrator) | P2a | built |
| `store` | domain | engine part of `centurion.store`: the schema (P2a), the workflow and activity repositories (P2b), run control, interactions and bundles (P2c) | P2 | built |
| `workflow` | domain | `centurion.workflow` | P3 | built |
| `activity` | domain | `centurion.activity` | P3 | built |
| `extension` | domain | `centurion.extension` | P3 | built |
| `capability` | domain | (new, [ADR-0030](adr/0030-capabilities-and-grants-on-the-run.md)) the capability interface a host implements, the registry of what a runtime serves, the grant check every call passes, and an attempt's calls recorded in the effect log ([ADR-0032](adr/0032-the-effect-log.md)) under ADR-0031's retry rules. The engine ships no capability | after P4 | built |
| `lua` | domain | `centurion.lua`; also runs Lua activities on `lua-5.5-activity-v1` ([ADR-0031](adr/0031-lua-activities-over-capabilities.md)) | P3 | built |
| `scheduler` | domain | (new, [ADR-0009](adr/0009-runtime-scheduling-policies.md)) the pass and when it runs; replaces the workflow and activity supervisors and takes run-control reconciliation from `runtime` | after P4 | built |
| `runtime` | domain | minimal composition (plan 3.4): recovery, bundle loading and starts, and starting the scheduler | P4 | built |
| `client` | domain | (new, [ADR-0014](adr/0014-shared-engine-daemon.md)) the daemon's C++ client: connect, handshake, call an operation, follow a run, and serve activities as a remote worker ([protocol](protocol.md)) | after P4 | built |
| `transport` | domain | (new, [ADR-0014](adr/0014-shared-engine-daemon.md)) the daemon lock and the Unix-socket server: handshake, principals, reads, following, mutations posted to the scheduler's thread, and remote workers through proxy extensions ([protocol](protocol.md), [ADR-0028](adr/0028-remote-workers-through-proxy-handlers.md)) | after P4 | phase 3 worker operations built |
| `cli` | lib | `etc.argpcli` (over CLI11): command trees, global options, help and usage | P4 | built |
| `commands` | domain | (new, [ADR-0025](adr/0025-consumer-binaries-share-the-engine-commands.md)) the command families, one per domain, for any binary ([CLI](cli.md#layout)) | after P4 | built |
| `centurion-workflow` | cmd | (new) the engine's binary: every command family with its own defaults ([CLI](cli.md)) | P4 | built |

Not moving:

- `io_executor` (the libuv-backed executor in `centurion.async`) stays in
  Centurion, which uses it for its HTTP client and gRPC listeners. It
  implements the engine's `executor` interface.
- `centurion.identity` holds the fixed IDs of Centurion's own built-in
  workflows. The engine's store should not know a consumer's workflows; how
  built-ins are registered is settled with the P2 store split.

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
them. Tests may cross these edges (the workflow worker's tests evaluate
through `lua`).

Each domain module is its own domain directory under `src/` (for example
`src/store/`), with its allowed edges declared next to it, mirroring the
imports listed in the [extraction plan](extraction-plan.md#library-modules-srclib).

What each library is for, and how the `etc` replacements differ from `etc`,
is in [libraries](libs/README.md).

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
