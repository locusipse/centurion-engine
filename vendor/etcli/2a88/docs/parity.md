# Parity with etcli-zig

etcli-cpp is to become the argument library of every first-party locusipse
C++ CLI, as [etcli-zig](https://github.com/locusipse/etcli-zig) is for every
Zig CLI. This document lists what etcli-zig does that etcli-cpp does not,
what etcli-cpp does that etcli-zig does not, and the order the gaps close in.
The reference is etcli-zig's specification (cited as `SPEC-…`; kept with
the owning product's documents, outside this repository) at commit `d9f6f37`, compared with etcli-cpp at
`5ef0f9f` on 2026-12-09. The generator comparison (step 5) is against etcli-zig's
generated files at commit `7944eca`, the commit `tests/golden/` records.

Parity means the same capabilities, not the same API. etcli-cpp keeps its
three invariants: modules only, no allocation at runtime, and one
introspection seam. Every gap below is closed inside
them. Where etcli-zig generates at comptime, etcli-cpp generates in
`consteval`/`constexpr` code into caller-owned storage.

## Where etcli-cpp stands

Status: **have**, **partial** (declared but not acted on, or a subset), or
**gap**.

### Declaration

| Capability | etcli-zig | etcli-cpp |
|---|---|---|
| Command tree with nested subcommands | `Cmd` | have (`cmd`, `command_tree`) |
| Command summary and long description | `desc`, `long_desc` | have (`summary_`, `description_`) |
| Command aliases | have | have |
| Hidden and deprecated commands | have | have (`visibility_`, `deprecation_`; help marks or leaves them out) |
| Long and short flags, flag aliases | have | have |
| Hidden and deprecated flags | have | have (`visibility`; help marks `(deprecated)`) |
| Value kinds: bool, string, int, float, choice | have | have (`boolean`, `text`, `signed_integer`, `floating`, `choice`); also `unsigned_integer` |
| `duration` kind (`10m`, `500ms`) | have | have (`value_kind::duration`, `convert_duration`; the same syntax, into `std::chrono::nanoseconds`; a default is checked at compile time) |
| `path` kind (string that completes files) | have | have (`value_kind::path`, `convert_path`; help shows `<path>`; an argument with no declared completion carries `file_completion()`, which the completion scripts and the schema read) |
| List flags (repeatable) | `.list` | have (`append`) |
| Count flags (`-vvv`) | `.count` | have (`count`) |
| `--no-<name>` negation | have | have (`negatable_`) |
| Required flags | have | have, enforced |
| Flag groups: mutually exclusive, at least one, exactly one | have | have, enforced |
| Flag defaults | have | have (`default_value_` applied and shown in help; a negatable `set_true` flag may default to `true`) |
| Positional defaults | have | have (`default_value_` on an optional, single-valued positional) |
| Positional value conversion | have | have (`apply_positional`, `result_from`) |
| Custom value validators | `validator` | have (`validator_`, a pointer to a constant function of the text; the parse runs it on each value, after the choice check and before conversion; a rejection is `rejected_value`; a default it rejects is a compile error) |
| `value_name` placeholder in help and man pages | have | have (`value_name_`; help, the man pages and the schema show it; see the note below) |
| Environment fallback (`Flag.env`) | have, runner only | have (`environment_`; `run` and `with_environment`; `parse` and `dispatch` never read it) |
| Man-page-only content (`Cmd.doc`: examples, exit statuses, see also) | have, in the command | have, in a table beside the tree (`docs<tree>(document<"copy">({...}))`, bounds of its own, checked against the tree at compile time); a different shape on purpose, see below |
| Static and file/directory value completion | have | have (`choice_completion`, `static_completion`, `file_completion` and `directory_completion` are read by the three scripts and the schema) |
| Dynamic value completion | `Completion.dynamic` | have (`dynamic_completion("name")` reserves the name; `providers<tree>(provide<"name">(fn))` gives it a function, checked against the tree) |
| Compile-time validation of the tree, with compile-fail tests | have | have (56 fixtures; the handler, documentation and provider tables are checked against the tree at compile time) |

A deliberate difference in help: etcli-zig's help ignores `value_name` and
only its man pages and schema show it; etcli-cpp's help already
writes a placeholder for every value (`<text>`, `<int>`), so `value_name_`
replaces it there (`--output <FILE>`). A tool of ours that declares a value name
therefore shows it in help in C++ and does not in Zig. Neither is a reason to
change the other's help.

### Parsing

| Capability | etcli-zig | etcli-cpp |
|---|---|---|
| `--name value`, `--name=value`, `-nvalue`, bool bundles, `--` | have | have |
| Flags inherited by subcommands | have | have |
| Command words and options anywhere before `--`, including after positionals | have | have (`tool -v copy a.txt --force`; an option's value is not read as a command word) |
| A bool flag takes `--x`, `--x=true`, `--x=false` and, when negatable, `--no-x`; `--x true` leaves `true` as a positional | have | have (a boolean option with no action is `set_true`) |
| `--help` and `-h` before `--` end the parse with a help outcome | have | have (`help_requested()`; the caller renders; `--help` and `h` are reserved names) |
| Choice membership checked during the parse, with a nearest-match suggestion | have (edit distance 2) | have (`unknown_choice`; the suggestion is the candidate's index) |
| A validator runs on each value as it is read, and a rejection fails the parse with its message | have (`InvalidValue`) | have (`rejected_value`, `error: invalid value '<token>': <message>`; under `run`, code 2) |
| Nearest-match suggestion for an unknown command or option | have | have (`suggestion()`, edit distance 2; hidden names never) |
| `parse` requires a valid tree | comptime | have (compile error; fixture `parse_invalid_tree`) |
| Typed result for the matched command | `ArgsType` | have (`result_from`; a repeated field is a span over caller storage) |
| No allocation in the parser | have | have, with an allocation guard |
| Structured parse errors | error set plus detail | have (`parse_error`, categories) |

### Running a program

| Capability | etcli-zig | etcli-cpp |
|---|---|---|
| Handlers attached to commands, and dispatch | `run`, `dispatch` | have (`etcli.run`: `handlers<tree>(on<"copy">(copy))`, `dispatch`; a handler takes its typed invocation, so there is no cast) |
| A runner owning help, `--version`, `--about`, exit codes 0/2/1 | `cli.run` | have (`etcli::run`; the caller passes writers, `stdout_is_terminal_` and an environment lookup, and gets the code back) |
| Deprecation warnings when a deprecated option is used | runner | have (`warning: '--name' is deprecated`, canonical name, in declaration order, before the handler) |
| Deprecation warning for a deprecated command | runner | have (`warning: 'name' is deprecated[; use X][; message]`, before the option warnings) |
| Deprecation warning for a deprecated flag that came from the environment fallback | runner | have (warns as if typed) |
| Coloured help with `NO_COLOR` and TTY detection | runner | have (`render_options{.color_ = true}`; `color_mode`, `stdout_is_terminal_`, the lookup) |
| What the runner does when a write fails | `cli.run` returns the error | have (`exit_codes::write_error_`, default 1; nothing more is written and no later handler runs; `dispatch_result::write_failed()`) |

### Generated outputs

| Capability | etcli-zig | etcli-cpp |
|---|---|---|
| Help and usage | have | have, rendered into caller storage |
| Parse-error messages | have | have |
| bash, zsh and fish completion scripts | have | have (`etcli.generate`: `completion_script<shell>(tree, sink)` and the constant `completion_script<shell, tree>()`; byte for byte etcli-zig's for the same tree) |
| `__complete` builtin for dynamic completion | have | have (`complete` and `run`, which answers `__complete` first through `run_options::providers_`) |
| Man pages | have | have (`man_page`, `man_pages`, `man_page_name`; byte for byte etcli-zig's but for the ENVIRONMENT sentence and a constraint group's description) |
| Command schema JSON | have | have (`schema_json`, flat and with `commandTree`; byte for byte etcli-zig's but for the differences below) |
| Packaging artifacts (name, category, destination hint) | `cli.artifacts` | have (`man_page_artifact`, `man_page_artifacts`, `completion_artifact`, `schema_artifact`; constants only, since an artifact holds views) |

### Differences in what is generated

Where a tree can be declared in both libraries, the generators write what
etcli-zig writes, and `tests/generate_golden.t.cpp` checks it against etcli-zig's
own output (the snapshot files at commit `7944eca`, and the files that
commit writes for a second tree with hidden and deprecated entries, nesting,
environment variables and every documentation field). These are the
differences, each there because the two declarations cannot say the same thing:

- **Documentation lives in a table** beside the tree, keyed by command path,
  not in the command as `Cmd.doc`; the table is checked against the tree at compile time. A man page's text for the
  same content is the same.
- **A boolean flag has no default.** etcli-zig's `default false` on a flag is
  the absence of a default in `set_true`, so a man page has no `, default: false`
  and the schema's `default` is `null`.
- **A constraint group has no description.** etcli-zig's `FLAG GROUPS` entry and
  schema `description` carry the group's text; etcli-cpp's group is a kind, a
  name and members, so the line is absent and the schema's `description` is
  `""`. An unnamed group is labelled `constraint`.
- **The schema's `completion`** reports what the tree declares: a
  `choice` option shows its candidates as `values`, and a `path` option or
  positional shows `files`, where etcli-zig says `none`.
- **The ENVIRONMENT section** names etcli-cpp's entry points: `run` or
  `with_environment` where etcli-zig says `cli.run`.
- **`uint`.** `unsigned_integer` is a kind etcli-zig lacks; the schema and a man
  page name it `uint` and show the placeholder `N`. A boolean option that takes a
  value (`set`, not `set_true`) shows `BOOL`.
- **A variadic positional** is written `name...` in a man page's synopsis.
- **A provider's candidate with a character a shell would expand** (anything but
  letters, digits and `- _ . / @ % + , =`) is skipped by `complete`, and the
  rest are written. A `choice` or static candidate with such a character is
  rejected when the tree is declared, as in etcli-zig.
- **A hidden or excluded command's whole subtree** is left out of every output,
  and so is a constraint group with a member that is left out.
- **`[OPTIONS]`** in a synopsis is written when the page lists any option, not
  when the command declares one.

### What etcli-cpp has that etcli-zig does not

Keep these; none is a reason to diverge from etcli-zig's behaviour.

- A tree derived from a plain struct (`cmd_from<Spec>()`), through the one
  seam that C++ reflection (P2996) replaces.
- Whole parses checked with `static_assert`.
- A fuzz lane over the parser and the renderer.
- Capacity profiles: overflow is a compile error, never truncation.
- Foreign renderers: every declaration field is exported, so a consumer can
  render its own help format (`tests/foreign_renderer.t.cpp`).
- Variadic positionals (`maximum_count_`), which etcli-zig lists as
  unsupported.
- `value_name_` in help (etcli-zig's help ignores it) and a typed
  `std::chrono::nanoseconds` result for a duration (etcli-zig's is a `u64`).

### Not in scope

etcli-zig's own "Not supported" list applies here
too: no prefix or case-insensitive matching, no config files, no other
shells, no line wrapping, no writing files (the artifacts carry a name, the data and
a destination hint; a program writes them itself). Zig-specific decisions
(one module under two names, the pinned Zig compiler) have no C++ meaning.

## Order of work

Each step is one pull request or a short series of them, with the spec, the
tests and the compile-fail fixtures in the same change. Steps 1 and 2 come
first because nothing can consume the library without them; after that the
order follows what the first consumer needs.

1. **Toolchain** (done 2026-12-09). The pin moved from LLVM 22.1.8 and
   CMake 4.4 to LLVM 23 and CMake 4.5, which the C++ programs that will
   consume etcli-cpp already require. Reflection is still unavailable on
   LLVM 23.1.7 ([toolchain-parity.md](toolchain-parity.md)).
2. **Close the inert vocabulary** (done 2026-12-14; roadmap M2.5, in two pull
   requests, [#7](https://github.com/locusipse/etcli-cpp/pull/7) and [#8](https://github.com/locusipse/etcli-cpp/pull/8)). *First pull request:* defaults applied and
   shown in help, positionals converted and given defaults, and
   `result_from` filling in `command_result`, so a consumer reads its own
   struct instead of `state.option_present(0, 0)`. *Second pull request:* the
   parse behaves as etcli-zig's does: command words and options anywhere
   before `--`, a boolean option is a flag, `parse` requires `valid(tree)`,
   `--help` and `-h` end the parse with a help outcome (and are reserved
   names), a choice outside its candidates fails during the parse with a
   suggestion, `--no-<name>` is reserved only where it is accepted and shown
   in help, and the usage line shows `[OPTIONS]` for inherited options. A
   derived option still has no description because `field_info` carries none
   (recorded, not fixed).
3. **Run a program** (done 2026-12-14; roadmap M2.6, [#9](https://github.com/locusipse/etcli-cpp/pull/9)): a second
   module, `etcli.run`, with handlers declared by path beside the tree,
   `dispatch`, and a runner with etcli-zig's policy (help and `--version` to
   stdout with 0, usage errors to stderr with 2, handler errors with 1),
   deprecation warnings for deprecated options and coloured help. The runner
   reaches the process only through the caller's writers, terminal flag and
   environment lookup, so the core keeps its guarantees. Two parts needed what
   step 4a adds, and it landed both: the warning for a deprecated command and the
   warning for a deprecated flag set by the environment fallback.
4. **Declaration parity** (done 2026-12-15), in two pull requests.
   *4a, commands and environment* (done 2026-12-15, [#10](https://github.com/locusipse/etcli-cpp/pull/10)): hidden and
   deprecated commands with deprecation text on commands and options,
   nearest-match suggestions for unknown commands and options, the
   environment fallback in the runner (with the deprecation warning for a
   flag it sets), the warning for a deprecated command, what the runner does
   when a writer fails (`write_error_`), and an unconvertible value reported
   as `invalid_value`.
   *4b, values and validators* (done 2026-12-15, [#11](https://github.com/locusipse/etcli-cpp/pull/11)):
   `value_name_`, shown in help in place of the kind's placeholder (a
   difference from etcli-zig's help, above); custom validators, constant
   functions of a value's text that the parse runs on each value, with the new
   parse error `rejected_value`; the `duration` kind into
   `std::chrono::nanoseconds`; and the `path` kind, completing file names unless
   declared otherwise.
5. **Generators** (done 2026-12-15, [#12](https://github.com/locusipse/etcli-cpp/pull/12)): a third module,
   `etcli.generate` (target `etcli::generate`), with completion scripts for
   bash, zsh and fish with static value completion; man pages, with the `doc`
   content only they read (examples, exit statuses, see also) in a table beside
   the tree; schema JSON; and packaging artifacts. Each writes into a sink you
   own or is a constant sized at compile time. In `etcli.run`, the providers
   table, `complete` and the `__complete` builtin `run` answers. Their output
   matches etcli-zig's for the same tree except for the differences listed
   under "Differences in what is generated", and the golden files of both are
   compared in `tests/generate_golden.t.cpp`.
6. **First consumers:** the first-party C++ command-line programs, which
   today parse their arguments through a thin wrapper over CLI11. Each moves
   in its own change and pins an etcli-cpp release.
7. **Release** (done 2026-12-15): v0.1.0, the first version tag, and a release
   archive with a SHA-256 that consumers vendor the way they vendor every
   other dependency ([release.md](release.md)).

The roadmap's M3 (Planar integration) is superseded: Planar's CLI is Zig and
moves to etcli-zig. Its findings still apply to every consumer: real strings need
a larger capacity profile, and a consumer with a fixed help format renders
from the tree.
