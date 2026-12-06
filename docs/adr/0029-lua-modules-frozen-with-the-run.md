# ADR 0029 — Workflows load Lua modules, frozen with the definition

**Status** · Proposed (2026-12-06). Needs the owner's approval.

## Context

A workflow is one Lua file. A bundle names one `entry`, `script run` takes
one file, and the sandbox has no `require`. The definition records that
file's source and digest, and replay evaluates exactly that source, so a
run's code can never change underneath it.

Consumers have outgrown one file:

- **Shared helpers.** media-vault's workflows (use cases S1–S19) repeat the
  same pieces: building a batch, a retry policy table, validating an input.
  Today each workflow has to copy them.
- **A host's own library.** Centurion wraps its activities in Lua modules
  (`model.lua`, `claude.lua`), and its eval framework loads an eval file
  beside the module it evaluates, `<name>_eval.lua` (Centurion ADR-0061,
  proposed). Neither can work without loading a second file.

A consumer could concatenate files into one source before installing. But
then the engine can't tell a module's code from the entry's, error locations
point into a generated blob, and every consumer would build its own
bundler. The engine-boundary test passes: an application with no AI in it
needs shared Lua code as much as Centurion does.

## Decision

**A workflow can `require` a module by name, and every module it can load is
frozen with its definition.** This lands on a new engine version,
`lua-5.5-v10` (v9 plus `require`). Earlier versions are unchanged.

### Where modules come from

1. **The bundle.** Every `.lua` file in the bundle directory other than the
   entry is a module, named by its path with `/` as `.` and without `.lua`.
   For example, `lib/batch.lua` is `lib.batch`. A module name is 1 to 128
   characters of `a-z`, `0-9`, `_` and `.`; a file whose path can't be named
   that way is refused at install. `script run` gets the same from
   `--modules DIR`.
2. **The host.** A consumer registers named modules in `runtime_options`
   (`lua_modules_`), for example Centurion's `claude`. A bundle module with
   the same name as a host module is refused at install, so a name always
   means one thing.

### Frozen with the definition

- At install, the engine stores each module's source content-addressed, in a
  new table of module sources keyed by SHA-256. It records the definition's
  module map (name to digest) for every bundle module and every host module
  registered then.
- The definition's identity covers the map. Installing the same entry with a
  changed module is a new definition version, as a changed entry is today.
- **A run loads modules only from its definition's map, from the stored
  sources.** Replay never reads the bundle directory or the host's current
  modules. A host that changes `claude.lua` affects new definitions only, and
  an old run replays the code it ran with. This is what lets a consumer pin
  everything but one input (Centurion's evals).

### `require` in the sandbox

- `require(name)` runs the module's source once per evaluation, in the same
  sandbox, metered against the same memory and instruction limits, and
  returns what it returned. A second `require` of the same name returns the
  same value.
- A name not in the map raises a catchable error naming it. A module that
  requires itself, directly or in a cycle, raises an error naming the cycle.
- Modules see the same host surface as the entry. They can schedule
  activities and child runs, and those commands are the workflow's own.
- There is no file access and no `package` table. `require` resolves only
  through the map.

### Inspecting it

A new command, `definition modules <id>`, lists a definition's modules with
their digests, and `--source NAME` prints one module's stored source. There
is no definition command today, so this is its first.

## Consequences

- Bundles can share code, and a host can ship a Lua library with versions
  that replay correctly.
- The schema gains a table of module sources and a definition's module map:
  a reversible migration pair, docs/schema.md and the data-model diagrams.
- Module sources are stored once per digest, so a host library shared by
  many definitions costs one copy.
- A host module registered after a definition was installed isn't in that
  definition's map. Reinstalling picks it up, as a new version.

## Alternatives rejected

- **Concatenate into one source in the consumer.** Every consumer would build
  a bundler, and error locations point into a generated blob.
- **Load modules from disk at evaluation.** Replay would read code that may
  have changed since the run started, which breaks the replay model.
- **Record each `require` as a durable command.** That costs a history entry
  per load, for something that is fixed when the definition is installed.

## References

- [ADR-0022](0022-signals.md) (`lua-5.5-v9`, the version this extends),
  [ADR-0015](0015-child-workflows-and-fan-out.md),
  [use cases](../use-cases.md) (media-vault's workflows).
- Centurion [ADR-0059](https://github.com/locumipsum/centurion/blob/main/docs/adr/0059-model-call-activity-and-content-blocks.md)
  and [ADR-0061](https://github.com/locumipsum/centurion/blob/main/docs/adr/0061-lua-evals-beside-the-code.md)
  (both proposed): the Lua modules and evals that need this.
- `src/lua/` (the sandbox), `src/store/` (definitions), `src/runtime/`
  (bundles and `runtime_options`).
