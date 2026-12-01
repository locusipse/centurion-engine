# centurion-engine

A durable, deterministic workflow engine for C++26, extracted from
Centurion. Workflows are sandboxed Lua scripts. Their progress is an
append-only event history in SQLite, and every effect leaves the script as a
typed, recorded activity. Any run can be replayed from its history, and a
replay that diverges from it fails closed as `nondeterministic`.

**Status:** P0 (bootstrap) is in place: build machinery, conventions and an
empty `version` module. No engine code has moved yet. See
[`docs/extraction-plan.md`](docs/extraction-plan.md).

## What it is

- **Core library.** Run state machine, command-history replay and
  nondeterminism detection, the sandboxed Lua host, the activity scheduler
  with leases and effect-evidence reconciliation, the extension registry for
  consumer-supplied activities, workflow bundles, run control
  (pause/resume/cancel), and recovery after a crash.
- **A CLI**, `centurion-workflow`. It runs the engine in-process against one
  SQLite file, with no daemon. Commands cover migrating the database,
  installing bundles, starting and following runs, controlling runs, and
  replaying and exporting history.
- **Extensible.** A consumer links the engine and its command-line library,
  registers its own activities, writes its own command handlers, ships its
  own Lua bundles, and builds its own binary. [planar-impulsor](https://github.com/rdrsss/planar-impulsor)
  is the first consumer.

## What it is not

Centurion's agent runtime, model router, tool gateway, console, gRPC daemon
and TUI stay in Centurion. Centurion becomes a consumer of this engine.

## Documents

| Topic | Document |
|---|---|
| What moves, in what order, and what has to change | [docs/extraction-plan.md](docs/extraction-plan.md) |
| Layers, module names and the module map | [docs/architecture.md](docs/architecture.md) |
| Decisions | [docs/adr/](docs/adr/README.md) |
| Data model: tables, relationships, state machines | [docs/data-model.md](docs/data-model.md) |
| Building: toolchain, presets, gates | [docs/toolchain.md](docs/toolchain.md) |
| Third-party packages | [docs/dependencies.md](docs/dependencies.md) |
| Contributor and agent rules | [CLAUDE.md](CLAUDE.md) |
