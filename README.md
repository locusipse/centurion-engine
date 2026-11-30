# centurion-engine

A durable, deterministic workflow engine for C++23 and later, extracted from
Centurion. Workflows are sandboxed Lua scripts. Their progress is an
append-only event history in SQLite, and every effect leaves the script as a
typed, recorded activity. Any run can be replayed from its history, and a
replay that diverges from it fails closed as `nondeterministic`.

**Status:** extraction planned. There is no code here yet. See
[`docs/extraction-plan.md`](docs/extraction-plan.md).

## What it is

- **Core library.** Run state machine, command-history replay and
  nondeterminism detection, the sandboxed Lua host, the activity scheduler
  with leases and effect-evidence reconciliation, the extension registry for
  consumer-supplied activities, workflow bundles, run control
  (pause/resume/cancel), and recovery after a crash.
- **A CLI**, `centurion-engine`. It runs the engine in-process against one
  SQLite file, with no daemon. Commands cover migrating the database,
  installing bundles, starting and following runs, controlling runs, and
  replaying and exporting history.
- **Extensible.** A consumer links the core library and the CLI library,
  registers its own activities and commands, ships its own Lua bundles, and
  builds its own binary. [herdr-prompter](https://github.com/rdrsss/herdr-prompter)
  is the first consumer.

## What it is not

Centurion's agent runtime, model router, tool gateway, console, gRPC daemon
and TUI stay in Centurion. Centurion becomes a consumer of this engine.

## Documents

| Topic | Document |
|---|---|
| What moves, in what order, and what has to change | [docs/extraction-plan.md](docs/extraction-plan.md) |
