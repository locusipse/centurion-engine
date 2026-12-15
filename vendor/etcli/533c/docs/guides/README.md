# Guides

One topic per guide. Start with the [quickstart](../quickstart.md).

| Guide | What it covers |
|---|---|
| [Commands and trees](commands-and-trees.md) | Declaring a tree, subcommands, aliases, hidden and deprecated commands, suggestions for an unknown command, how commands are numbered, where options may go |
| [Options and positionals](options-and-positionals.md) | Value kinds (including `duration` and `path`), value names, validators, actions (set, append, count, set_true, set_false), defaults and how help shows them, negation, choices and the nearest-candidate suggestion, deprecated options and their text, the environment fallback (`environment_`), required options, constraint groups, variadic positionals, completion metadata |
| [Deriving from a struct](deriving-from-a-struct.md) | `cmd_from`, the `describe` seam, naming rules, what cannot be derived |
| [Parsing and results](parsing-and-results.md) | `parse` and how it reads a line (`--help` and `-h` included), reading options and positionals, converting values, building the typed result with `result_from`, dispatching on the matched command |
| [Help and errors](help-and-errors.md) | Rendering help, usage and parse errors into caller-owned buffers; measuring first; "did you mean" suggestions for unknown commands and options; coloured help |
| [Running a program](running-a-program.md) | `import etcli.run;`: handlers, `dispatch` and `run`, writers, exit codes, `--version`, completion requests, colour, deprecation warnings, the environment fallback, failed writes, testing a whole run |
| [Generating outputs](generating-outputs.md) | `import etcli.generate;`: completion scripts for bash, zsh and fish, man pages, the schema and packaging artifacts, as constants or into your buffer; the documentation table; dynamic completion with `providers` and `complete`; what differs from etcli-zig |
| [Capacities](capacities.md) | The fixed bounds of a tree, raising them, and what happens when a declaration exceeds them |
| [Testing a CLI](testing-a-cli.md) | Checking a tree and whole parses at compile time; running a program in ctest |

Every code snippet is copied from a file under [examples/](../../examples/)
or [tests/](../../tests/), which the test suite builds; each guide names its
source. The examples run under ctest with fixed arguments (label
`examples`).

Where etcli does not do something yet, the guide says so and links
[parity.md](../parity.md), which lists every gap against etcli-zig and the
order they close in.
