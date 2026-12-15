# custom-cli

A consumer's own command line, built from some of the engine's command
families and two commands of its own ([ADR-0037](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0037-commands-as-etcli-cpp-trees.md)).
It composes `db`, `bundle` and `run` under its own defaults and adds `tally`,
which counts the runs the principal owns, and `run latest`, a command of its own
in the engine's `run` group
([ADR-0038](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0038-a-consumer-adds-commands-to-a-family.md)).
It has no `script`, `definition`, `interaction` or `serve` command: they are
not in its tree, so its help does not list them and its parser rejects them.

```sh
make build
build/debug/bin/custom-cli db migrate
build/debug/bin/custom-cli bundle install src/examples/custom-cli/bundles
build/debug/bin/custom-cli run start greet --input '{"name":"Ada"}' --wait
build/debug/bin/custom-cli tally
# 1 run(s)
build/debug/bin/custom-cli run latest
# the newest run's identifier
build/debug/bin/custom-cli --json tally --live
# {"runs":0}
```

The database is `$CUSTOM_CLI_DATABASE`, else `custom-cli.db`, as the principal
`local` (the bundle authorizes `local`). Every command accepts `--database`,
`--principal`, `--json`, `--daemon` and `--daemon-wait`, before or after its
words.

## The pieces

| File | What it is |
|---|---|
| [cli.cppm](cli.cppm) | The binary's defaults, its capacity profile (24 commands, smaller than the default's 40), its command tree (the global options, three families, `run latest` and `tally`) and `run` |
| [cli.cpp](cli.cpp) | `tally`, which reads its typed option, and `run latest`, which reads none; each opens the same context the families get; and `run`, which builds the session and the handler table and runs them with etcli |
| [main.cpp](main.cpp) | A thin `main` over `run` |
| [bundles/greet/](bundles/greet/bundle.json) | A bundle with no activity, so the binary needs no extension of its own |
| [cli.t.cpp](cli.t.cpp) | Runs the command line end to end: the composed families, `run latest` (with no run and with one, and its place in `run`'s help), the families left out, the exit codes and a parse error |

## Walkthrough

**1. The defaults are a constant.** The tree is a compile-time value, so the
defaults that sit in it are too: the database's environment variable and file,
the principal, and `--daemon`'s default. This binary has no `serve`, so
`--daemon` starts at `never`.

**2. The tree composes the families.** `db_family()`, `bundle_family()` and
`run_family()` are subtrees, placed under the root beside
`global_options<defaults>()` and the command of its own, whose option is
declared with a kind (`boolean`). A value of another kind for any option in the
tree is a parse error with exit code 2, before a handler runs. `run_family`
also takes subcommands of the binary's own, here `latest`, and places them in
the `run` group after the engine's; a name the group already has fails
`etcli::valid`, and the build stops.

**3. One handler table, checked when it compiles.** `run` builds a `session`
(the runtime composition, the streams, the daemon's defaults), then
`handlers_of<tree>` from the families' entries and the commands' own, `run latest`
among them. A path that names no command of the tree, a command named twice and
a handler that does not fit its command each stop the build.

**4. Exit codes and errors.** A handler returns an `exit_code`; the session
turns a failure into the failure that etcli's runner reports through the
failure hook, with the engine's exit code and the same `error: ...` and
`blocked: ...` lines on stderr that `centurion-workflow` writes. Help and
parse errors are etcli's.

## Using it as a starting point

Replace `tally` and `run latest` with your commands (one for an engine group
goes in the family function's arguments, as `run latest` does), add the
activities your bundles call to the runtime options the session starts from (`runtime_options::extensions_`, as
[hello-activity](../hello-activity/README.md) does), and give the binary its
own module prefix and defaults. The families and the way a tree is composed
are described in [building another binary](../../../docs/cli.md#building-another-binary).
