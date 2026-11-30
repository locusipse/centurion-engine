# Architecture

How the engine's code is laid out and which way its dependencies point. The
general rules are the [conventions](conventions/organization.md); this page
applies them to the engine. What the engine does at runtime (replay, the Lua
host, activities) is described with the code as each module arrives; until
then, Centurion's `docs/workflow-engine.md` at `b98cb4aa` is the reference.

## Names

- The project prefix is `centurion.engine`. A module is
  `centurion.engine.<name>` and its namespace is `centurion::engine::<name>`.
  The directory names `libs/` and `cmds/` do not appear in module names.
- A module's CMake target is `centurion_engine_<name>` with the alias
  `centurion_engine::<name>`. Consumers link the alias.
- The CLI binary is `centurion-engine`.

Recorded in [ADR-0001](adr/0001-conventions-naming-and-public-dependencies.md).

## Layers

```text
src/cmds/centurion-engine ──► src/<domain> ──► src/libs/<library> ──► vendor/
```

| Layer | Directory | Holds |
|---|---|---|
| lib | `src/libs/<library>/` | facilities with no workflow concepts: version, error, JSON, logging, async (libuv), notify, crypto, identity |
| domain | `src/<domain>/` | the engine itself: store, workflow, lua, activity, extension, and the runtime composition |
| cmd | `src/cmds/<command>/` | the `centurion-engine` entry point; the reusable CLI library is a domain module so consumers can extend it |

`cmake/architecture.cmake` enforces this at configure time: libraries depend
only on libraries, a domain module depends on libraries and on domains it is
explicitly allowed to use (`centurion_engine_allow_domain_dependency`), and
the graph must be acyclic. Targets are created only through
`centurion_engine_add_module()` and `centurion_engine_add_executable()` in
`cmake/targets.cmake`, which apply C++26, `import std`, warnings and
sanitizers and register the target with the checker.

## Module map

Where each Centurion module lands. "Status" is the current state of this
repository.

| Engine module | Layer | From Centurion | Phase | Status |
|---|---|---|---|---|
| `version` | lib | (new) | P0 | built |
| `error` | lib | `etc.error` | P1 | planned |
| `json` | lib | `etc.json` | P1 | planned |
| `log` | lib | `etc.log` | P1 | planned |
| `async` | lib | `centurion.async` | P1 | planned |
| `notify` | lib | `centurion.notify` | P1 | planned |
| `crypto` | lib | `centurion.crypto` | P1 | planned |
| `identity` | lib | `centurion.identity` | P1 | planned |
| `store` | domain | engine part of `centurion.store` | P2 | planned |
| `workflow` | domain | `centurion.workflow` | P3 | planned |
| `activity` | domain | `centurion.activity` | P3 | planned |
| `extension` | domain | `centurion.extension` | P3 | planned |
| `lua` | domain | `centurion.lua` | P3 | planned |
| `runtime` | domain | minimal composition (plan 3.4) | P4 | planned |
| `cli` | domain | (new) | P4 | planned |

Each domain module is its own domain directory under `src/` (for example
`src/store/`), with its allowed edges declared next to it, mirroring the
imports listed in the [extraction plan](extraction-plan.md#library-modules-srclib).

## Tests

Unit and component tests sit next to their module as `*.t.cpp` and build into
`<target>_tests`, one binary per module, registered with CTest per case.
Centurion's `tests/<module>/` suites move next to the module they test.
System scenarios (for example the CLI's install, run, replay and export
flow) go in `integration_tests/<domain>/`.
