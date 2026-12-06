# ADR 0025 — Consumer binaries share the engine's commands

**Status** · Accepted

## Context

A consumer builds its own binary on `centurion.engine.cli` and
`centurion.engine.runtime`, so the binary can serve the consumer's activities
through `runtime_options::extensions_` ([CLI guide](../cli.md#building-another-binary)).
The engine's own commands (`db`, `bundle`, `script`, `run`, `interaction`,
`serve`) are private to `centurion-workflow`. They live in
`src/cmds/centurion-workflow/`, as `centurion.engine.cmd.centurion_workflow.*`
modules, and the CLI guide says a second binary would promote them.

`centurion-workflow` itself can't serve a consumer's activities. So a
consumer that wants `run start --wait`, `run history`, `run replay` or
`bundle install` against its own activities has two choices today:

- **Copy the handlers.** They are about 1,900 lines, and copies drift from
  the engine's.
- **Write its own.** The behaviour would differ from the engine's
  documented commands, exit codes and JSON output.

Two consumers need these commands now. Centurion (its
[ADR-0058](https://github.com/locumipsum/centurion/blob/main/docs/adr/0058-centurion-consumes-centurion-engine.md))
builds a `centurion` binary whose Lua loops call its own activities, and
needs those commands for them. impulsor wrote its own `run` command, which is
specialised for scenarios. Nothing about the commands is specific to AI, so
media-vault could use them too.

The handlers already take a `runtime::runtime_options` base, and they reach
everything else through a `context` built from the global options. Moving
them changes their location and visibility, not their behaviour.

## Options

1. **Keep them private.** Consumers copy the handlers or write their own.
2. **Promote them to a library.** A consumer adds the command families it
   wants to its own `cli::application`, over its own runtime options.
3. **Run `centurion-workflow` against the consumer's database.** It can't
   serve the consumer's activities, so runs that call them never progress.

## Decision

Adopt option 2.

- **A new domain-layer module, `centurion.engine.commands`** (target
  `centurion_engine::commands`). It holds today's `context`, `exit_code`,
  handler signature, `bind`, `add_globals` and the six command families, plus
  their shared helpers. The handler code moves unchanged.
- **Consumers choose the defaults.** `add_globals` takes the consumer's
  defaults: the database environment variable and file name (today
  `$CENTURION_WORKFLOW_DATABASE` and `centurion-workflow.db`) and the default
  principal. `add_commands(application, base, families)` adds the selected
  families over the consumer's `runtime_options`, including its extensions.
- **`centurion-workflow` becomes a thin binary:** `main` plus a
  `make_application` that adds every family with its current defaults. Its
  behaviour, help text, exit codes and output don't change, and its existing
  tests stay where they are and keep passing.
- **The commands become public API.** Command paths, options, exit codes and
  `--json` output are part of the consumer API. An incompatible change
  raises the engine's major version, as `centurion.engine.version` defines
  for every public API change. [docs/cli.md](../cli.md) documents them once,
  for every binary that includes them.
- **A consumer may refuse a family.** It adds only what it wants, and may
  add its own commands next to them. The CLI library already refuses a
  duplicate path.

## Consequences

- Centurion's `centurion` binary gets `run`, `bundle`, `script` and the
  others over its own activities. That meets ADR-0058's last exit criterion.
- impulsor may adopt the shared families, for example `run history` and
  `run replay` next to its own `run`, in its own change. Nothing requires it.
- Changing a command's output now affects every consumer binary, so changes
  need care, and docs/cli.md stays their single source.
- The architecture doc and the CLI guide's "Layout" and "Building another
  binary" sections change in the same commit as the move.

## References

- [docs/cli.md](../cli.md): commands, exit codes, layout, building another
  binary.
- `src/cmds/centurion-workflow/`: `context.cppm`, `application.cppm`,
  `handlers/*`.
- Centurion [ADR-0058](https://github.com/locumipsum/centurion/blob/main/docs/adr/0058-centurion-consumes-centurion-engine.md).
