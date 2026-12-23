# Roadmap

> **2026-12-09:** this repository moved to `locusipse/etcli-cpp`. The work
> ahead is ordered in [parity.md](parity.md): parity with etcli-zig, then the
> engine as first consumer. M2.5's inert vocabulary closed in step 2's first
> pull request ([#7](https://github.com/locusipse/etcli-cpp/pull/7)), and the parse behaviour step 2 found closed in
> its second ([#8](https://github.com/locusipse/etcli-cpp/pull/8)). Step 3, running a program, closed in [#9](https://github.com/locusipse/etcli-cpp/pull/9) (M2.6).
> Step 4a, commands and environment, closed in [#10](https://github.com/locusipse/etcli-cpp/pull/10) (M2.7), and step 4b,
> values and validators, in [#11](https://github.com/locusipse/etcli-cpp/pull/11) (M2.8); step 4, declaration parity, is
> done. Step 5, the generators, closed in [#12](https://github.com/locusipse/etcli-cpp/pull/12) (M2.9). M3 below is superseded
> (Planar's CLI is Zig).

Current state: **the declaration, parse, result, run and generate halves are in
place, with parity step 5, the generators.** The
library declares command trees — by hand or derived from a plain struct —
validates them at compile time, parses argv, enforces required options and
constraint groups, converts option and positional values, applies option and
positional actions and declared defaults, builds the typed result of the matched
command (`result_from`), and renders help and diagnostics into caller-owned
storage. The parse reads a line as etcli-zig does: command words and options
anywhere before `--`, a boolean option as a flag, `--help` and `-h` as a help
outcome, and a choice checked during the parse. A second module, `etcli.run`,
attaches handlers to commands, dispatches, and runs a program with etcli-zig's
exit-code policy. Commands can be hidden or deprecated, with deprecation text
that help and the runner's warnings show; an option can fall back to an
environment variable (`with_environment`, used by `run`); an unknown command or
option gets a "did you mean" within edit distance 2; and the runner stops at the
first failed write and returns `write_error_`. An option can name its value for
help (`<FILE>`), carry a validator that the parse runs on each value, and read a
`duration` into `std::chrono::nanoseconds` or a `path`. A third module,
`etcli.generate`, writes completion scripts for bash, zsh and fish, man pages, the
command schema and packaging artifacts, as constants or into caller storage, and
`etcli.run` answers the scripts' `__complete` through providers. Green on debug
and asan, with lint clean. The `release` preset ran on 2026-12-15 and passed
444/444 with no warnings. v0.1.0 is the first release. v0.2.0 gives names and
values their own bound, `max_name_`, apart from the prose bound, `max_text_`,
so a long help text no longer widens every name in a tree. v0.3.0 takes a tree by
reference, so symbol names no longer spell out the whole tree.

Not yet here: reflection itself, and integration into a real consumer
([parity.md](parity.md) step 6). Read M2.5 before
believing a capability exists — the earlier milestones describe what was built,
not everything a consumer needs.

## M0 — Scaffold (complete)

- [x] Pinned-toolchain presets (`debug`, `asan`, `release`), Ninja, `import std;`
- [x] One module target behind `etcli_library()`; test binaries behind `etcli_test()`
- [x] Modules only, enforced at configure time (`cmake/invariants.cmake`)
- [x] Allocation guard for the allocation-free runtime, armed and scoped
- [x] One introspection seam with `static_assert` coverage
- [x] Lint gate: clang-format + clang-tidy + doxygen, all green
- [x] Install/export rules, verified against a throwaway consumer project

## M1 — argpcli port (complete)

Ported from argpcli, an earlier C++23 library that was never published.

- [x] Identity rename `argpcli` -> `etcli` across module, namespace, target
- [x] All 12 partitions: names, declaration, validation, input, parser,
      option grammar, positional grammar, parse errors, parse state,
      conversion, result, actions
- [x] C++23 -> C++26 under a stricter warning set — the 5,908-line library
      compiled clean on the first attempt, no source changes needed
- [x] 15 test suites, 112 unit tests, 450 `static_assert`s
- [x] Full allocation matrix (`tests/allocation_guard.cpp`), including the
      fork-based guard-integrity case
- [x] `consumer_check` as a standing ctest (was M2; brought forward because
      the port made it cheap and it immediately found a real defect — see
      docs/toolchain-parity.md § "Installed module packages are not
      relocatable")

Deliberately not ported:

- `declaration_prototype_tests.cpp` — exercises argpcli's `experiments/`
  prototype modules, a design exploration that the declaration shape
  in `etcli:declaration` replaced. Nothing in the
  shipped library depends on it.
- `module_tests.cpp` — asserted a `version` string constant that etcli
  replaced with a consteval `version()`; `version.t.cpp` covers it and covers
  the shape rather than the literal.

Port-time changes worth knowing about:

- `REQUIRE(expected_value == x)` had to become `REQUIRE((expected_value == x))`
  in 17 places. Under C++26, Catch2's expression decomposer and libc++'s
  `std::expected::operator==` produce a self-referential constraint
  ("satisfaction of constraint ... depends on itself"). The extra parens
  suppress decomposition; the assertion is unchanged.
- ~60 `@ref` targets became code spans. They were ambiguous to doxygen 1.18
  (template parameters, enumerators, and free functions shadowed by
  `declaration_profile` members of the same name).

Still owed from argpcli's own roadmap — these were never implemented there
either, so they are new work, not port work:

- [x] Help text rendering into caller-owned storage (`etcli:render`), including
      option and command aliases, declared constraint groups, and required
      options — all four are enforced by the parser, so help omitting them meant
      the declaration and the documentation disagreeing
- [x] Parse-error diagnostic rendering
- [x] `etcli:introspect` wired to the declaration layer via `etcli:derive`
      (`cmd_from<Spec>()`), with `static_assert(derived == handwritten)` as
      the fidelity proof and the seam rule (only `etcli:introspect` names
      `describe`) enforced at configure time. M4
      is now a swap rather than a rewrite.

## M2 — Gates (complete)

- [x] `compile-fail` lane: 24 fixtures that must NOT compile, each matched
      against a rule-specific marker so a fixture failing for an unrelated
      reason is itself a failure. Both harness guards were negative-tested.
- [x] `consumer-check` lane — landed in M1
- [x] Fuzz lane: a libFuzzer target over the parser AND the renderer, built by
      default on Clang, with a deterministic seed-corpus ctest and a
      `fuzz-smoke` target for exploratory runs. First campaign: 4,000,000
      executions under ASan+UBSan, zero findings.

## M2.5 — Parse postconditions and the inert vocabulary

A review found that three pieces of declaration vocabulary were authored,
validated, and then ignored at parse time. A caller could state something in a
declaration and have the parser silently disagree — the worst failure mode this
library has, because nothing reports it.

Two are fixed:

- [x] **Required options are enforced.** `option_node::required_` was declared,
      derivable from `field_info::required_`, rendered in help, and checked by
      nothing: a required option could be omitted and the parse succeeded.
      `parse` now reports `missing_required_option` over the selected command
      and its ancestors (an inherited option is recognized at a descendant, so
      it is owed there), and help annotates the option `(required)`.
- [x] **Constraint groups are enforced.** `constraint_node` was validated for
      well-formedness at declaration time and never evaluated against a parse,
      so `render.cppm`'s claim that constraints "are enforced by the library"
      was false. `parse` now reports `constraint_violated` for an unsatisfied
      `mutual_exclusion`, `at_least_one`, or `exactly_one` group.

Both are postconditions rather than stage failures: neither is decidable
mid-stream, so both run after the positional stage and rank below every syntax
error. Both stayed `constexpr`, so `required_constraints.t.cpp` asserts whole
parses under `static_assert`.

The same class of declared-but-inert vocabulary, and the layer that would
consume it, closed in [#7](https://github.com/locusipse/etcli-cpp/pull/7) (parity step 2, first pull request):

- [x] **`option_node::default_value_` is applied.** An absent option's result
      holds its default converted by its kind, and help shows
      `(default: <text>)`. A default that does not convert, or sits on a
      `count`, `set_false` or non-negatable `set_true` option, is a compile
      error; a negatable `set_true` option may default to `true`, so `--no-x`
      turns a flag that is on by default off.
- [x] **Positionals are converted.** `apply_positional` is the positional
      counterpart of `apply_option_action`, and a positional may declare a
      default (`positional_node::default_value_`).
- [x] **`command_result` has a producer.** `result_from<Tree, Command>(state,
      storage)` builds it from a parse, in constant evaluation too. A repeated
      field (an `append` option, a variadic positional) is a `std::span` over
      a caller's `result_storage`; a `count` option's field is a
      `std::uint64_t`.

The second pull request made the parse itself behave as etcli-zig's does, which
closed the last of the declared-but-not-acted-on behaviour:

- [x] **Command words and options anywhere before `--`.** `tool -v copy a.txt
      --force` selects `copy`, sets both options and leaves `a.txt` the only
      positional. The path is resolved over the whole line first, then options
      are read against the selected command with the command words stepped
      over. `select_command`, `parse_options` and `parse_positionals` stay
      exported as the staged readers of a line in that order; `parse` shares
      their option and positional readers and does not call them in turn.
- [x] **A boolean option with no action is a flag.** `option_action::automatic`
      is the new default of `option_node::action_`; `effective_action` resolves
      it to `set_true` for a boolean option and `set` for every other kind
      wherever an action is read, so a hand-built node behaves like one made
      by `opt`. `--x`, `--x=true` and `--x=false` set it, and `--no-x` when it is
      negatable; `--x true` leaves `true` a positional.
- [x] **`parse` requires a valid tree.** `valid(tree)` is a `static_assert` in
      `parse`; fixture `parse_invalid_tree`.
- [x] **`--help` and `-h` are the parse's.** A token of their own before `--`
      ends the parse with `help_requested()`, naming the command selected up to
      the token; the names are reserved (`unreserved_names`, fixture
      `declaration_reserved_help`).
- [x] **A choice is checked during the parse**, for options and positionals:
      `unknown_choice`, with the nearest candidate within edit distance 2 as
      `suggestion_index()` and in the rendered error.
- [x] **`--no-<name>` is reserved only where accepted**, shown in help
      (`--color, --no-color`); a boolean `set` option shows `<bool>`; the usage
      line shows `[OPTIONS]` when only inherited options apply.

These had been assigned to a later milestone in comments in `:actions`
and `:result`, and then that milestone was rewritten into planar integration — so they fell
between milestones rather than being dropped deliberately.

The pinned libc++ cannot convert a floating value in a constant expression, so a
floating default is checked at declaration by its spelling, and a result with a
floating field is built at run time.

## M2.6 — Run a program (complete)

Parity step 3, [#9](https://github.com/locusipse/etcli-cpp/pull/9). The core module still never runs a handler, writes
to a stream, reads the environment or exits; a second module does, and reaches
the process only through its caller.

- [x] **`etcli.run`, a second module with its own target `etcli::run`.** It
      imports `etcli`; it is not a partition, so the one-target rule for the
      core's partitions is unchanged. Installed and exported with the core, and
      `consumer_check` imports it from the installed package.
- [x] **Handlers by path, checked at compile time.**
      `handlers<tree>(on<"copy">(copy), ...)`; a handler takes
      `invocation<Tree, Command>` (its own result, an ancestor's, the parse) and
      returns `handler_result`. A path naming no command, a path named twice and
      a handler that does not fit are compile errors, each with a fixture
      (`handlers_unknown_path`, `handlers_duplicate_path`,
      `handlers_wrong_signature`).
- [x] **`dispatch` and `run`.** Exit codes 0, 2 and 1 and etcli-zig's streams;
      `--version` and `--about` (and the words) as the only argument; coloured
      help for `always`, or `automatic` on a terminal without `NO_COLOR`; a
      deprecation warning per deprecated option used, in declaration order,
      before the handler; a handler failure as `error: <name>[: <message>]` or
      through a hook. Writers, the terminal flag and the environment lookup come
      from the caller, so a whole run is checked in a `static_assert`
      (`tests/run.t.cpp`).
- [x] **Coloured help in the core.** `render_options{.color_ = true}` wraps
      headers in bold and names in cyan with the plain page's padding;
      `render_parse_error` accepts any `character_sink`, which is how the runner
      writes an error line of any length whole.
- [x] **No allocation.** The allocation guard covers `run` and `dispatch`; help
      is rendered into a buffer sized at compile time to the largest page of the
      tree. The fuzz walk runs both over hostile tokens into a roomy writer and
      one that refuses.

Left open when this milestone closed, and closed in M2.7: what `run` should do
when a writer returns `false`.

## M2.7 — Commands and environment (complete)

Parity step 4a, [#10](https://github.com/locusipse/etcli-cpp/pull/10).

- [x] **Hidden and deprecated commands.** `command_node::visibility_` and
      `deprecation_`; hidden commands are left out of `Commands:` and of
      ` <command>` in usage when every child is hidden, and stay selectable.
      Options gain `deprecation_` too; help shows
      `(deprecated[; use X][; message])`.
- [x] **The environment fallback.** `option_node::environment_`,
      `with_environment` into caller storage (`environment_storage`), used by
      `run`; `parse` and `dispatch` never read the environment. Storage too
      small is `capacity_exceeded`. Help shows `(env: NAME)`.
- [x] **Suggestions.** `; did you mean '<x>'?` within edit distance 2 for an
      unknown command, long option and short option, through
      `parse_error::suggestion()`; hidden names are never suggested.
- [x] **Validation.** `coherent_visibility` widened, `coherent_environment`
      added, with four compile-fail fixtures.
- [x] **The runner's policy.** `exit_codes::write_error_`; the run stops at the
      first failed write; the warning for a deprecated command, then the
      options'; an unconvertible value is `invalid_value`.
- [x] **Coverage.** `tests/command_lifecycle.t.cpp`, `environment.t.cpp` and
      `run_policy.t.cpp`; the allocation guard covers `with_environment`,
      suggestions and the new run paths; a `static_assert` runs a whole run with
      a constexpr environment lookup; the fuzz walk inserts environment values.

Left open when this milestone closed, and closed in M2.8: step 4b
(`value_name`, validators, the `duration` and `path` kinds).

## M2.8 — Values and validators (complete)

Parity step 4b, [#11](https://github.com/locusipse/etcli-cpp/pull/11).

- [x] **A value name for help.** `option_node::value_name_`; help shows
      `--output <FILE>` in place of the kind's placeholder. Parsing is
      unchanged. `coherent_value_names`, with fixtures
      `declaration_value_name` and `declaration_value_name_action`.
- [x] **Validators.** `etcli::validator`, a pointer to a constant function of a
      value's text, on options and positionals; the parse calls it on each value
      as it reads it, after the choice check and before conversion. A rejection is `parse_error_category::rejected_value` with
      `message()`, and under `run` a usage error. A tree with validators is still
      parsed whole in a `static_assert`. `coherent_validators` and
      a default its validator rejects are compile errors, with fixtures
      `declaration_validator_action` and `declaration_default_validator`.
- [x] **`duration`.** `convert_duration` into `std::chrono::nanoseconds` with
      etcli-zig's syntax; a default is checked at compile time; a struct member
      of that type derives a `duration` option.
- [x] **`path`.** `convert_path`; help shows `<path>`; an argument with no
      declared completion carries `file_completion()`.
- [x] **Coverage.** `tests/validators.t.cpp`; the allocation guard covers the
      parse and `run` with validators; the fuzz walk has a validated option and
      positional, a duration and a path, with ten new seeds; help asserted whole
      in `render.t.cpp`; the derived duration option equals the hand-written one
      in `derive.t.cpp`.

## M2.9 — Generators (complete)

Parity step 5, [#12](https://github.com/locusipse/etcli-cpp/pull/12).

- [x] **A third module.** `etcli.generate`, target `etcli::generate`
      (`etcli_generate_library()`), installed and exported with the others and
      imported by the consumer check. It imports `etcli` only; neither `etcli` nor
      `etcli.run` imports it, so a program that never
      generates keeps its parse path free of the generators.
- [x] **Generators into a sink, and as constants.** Every generator is
      `constexpr` and writes into a `text_sink`, reporting truncation and
      measuring into an empty span; `etcli::generated<N>` holds the same output as
      a constant sized at compile time. `include_hidden_` and
      `include_deprecated_` choose what is listed.
- [x] **Completion scripts.** `completion_script<shell>` for bash, zsh and
      fish: commands, options with short forms, `--help`/`-h`, choice and static
      candidates, files and directories, values after an option,
      `--name=<prefix>` and, in bash and zsh, `-x<prefix>`. A `choice` or
      static candidate a shell would expand fails `valid` at declaration, as in
      etcli-zig; `complete` skips such a provider candidate.
- [x] **Man pages.** `man_page`, `man_pages`, `man_page_count`,
      `man_page_command` and `man_page_name`; the documentation only they read is a
      table beside the tree (`docs<tree>(document<"copy">({...}))`) with
      compile-time checks and eight fixtures.
- [x] **The schema.** `schema_json`, flat and with `commandTree`, with every C0
      control character escaped.
- [x] **Artifacts.** `man_page_artifact`, `man_page_artifacts`,
      `completion_artifact`, `schema_artifact`, with file names and destination
      hints; the data is the generators' output.
- [x] **Dynamic completion.** `providers<tree>(provide<"name">(fn))` checked
      against the tree's declared names (fixtures for an unknown, a duplicate and
      an ill-fitting provider), `complete`, `run_options::providers_`, and `run`
      answers `__complete` first.
- [x] **Parity with etcli-zig.** `tests/golden/` holds etcli-zig's snapshot files
      and the files the same commit writes for a second tree; the generators'
      output equals them but for the differences in
      [parity.md](parity.md#differences-in-what-is-generated).
- [x] **Coverage.** `tests/generate.t.cpp`, `tests/generate_golden.t.cpp` and
      `tests/complete.t.cpp`; whole outputs asserted in `static_assert`; the
      allocation guard covers the generators and `complete`; the fuzz walk renders
      every generator into a large and a tiny sink and drives `__complete` with
      hostile words, with eight new seeds; fourteen compile-fail fixtures; the
      example `examples/pack.cpp`.
- The `release` preset ran on 2026-12-15 and passed 444/444 with no warnings.

## M3 — Planar integration (superseded)

Superseded on 2026-12-09: Planar's CLI is Zig, so the first C++ consumers are
other first-party programs ([parity.md](parity.md), step 6). Kept for its
findings.

**The original form of this milestone was wrong.** It said "replace
`src/lib/cli/` with etcli", written at scaffold time before planar's
constraints were checked. They were checked before touching planar, and two
things make a wholesale replacement the wrong move:

1. **planar's help text is under a byte-for-byte parity contract.** Its
   `src/lib/cli/help.t.cpp` shells the Zig reference binaries and diffs
   `--help` stdout exactly, and the Zig tree stays the parity oracle through
   planar's own migration. planar's format — `USAGE:` / `FLAGS:` /
   `POSITIONAL ARGUMENTS:` in caps, `(string)` type names, `default=`
   annotations, an em-dash before descriptions — is nothing like etcli's.
   Adopting etcli's renderer there would break a live gate.
2. **planar's `lib/cli` is more than argument parsing.** Alongside
   `cmd`/`parser`/`flag`/`help` it carries `schema` (a deterministic JSON
   catalog with its own lint-parity tool), `completion`, `output` (Glaze-backed
   text/JSON emission), `exit` (typed-error to exit-code mapping), and
   `version`. Only the first group is etcli's business.

The workable shape, and the one to plan against: planar takes etcli's
**declaration, validation, parsing, and typed results**, and keeps its own
**help, schema, completion, output, and exit** layers, rendering them from
etcli's declaration tree.

`tests/foreign_renderer.t.cpp` proves that is possible rather than assuming it:
it reproduces `planar task done --help` byte-for-byte from an etcli tree using
only exported declaration types. Writing it surfaced two integration facts a
consumer needs on day one:

- planar's real prose exceeds the default `max_text_` of 32 (a 60-character
  summary, a 51-character flag description; names are bounded apart, by
  `max_name_`), so it needs an advanced-tier
  `capacities` profile. This fails at compile time rather than truncating.
- etcli refuses a declared `default_value_` on a `set_true`/`set_false`/`count`
  option, because the action already determines the default (a negatable
  `set_true` option may default to `true`). planar's help
  nonetheless prints `default=false` for those flags, so the consumer derives
  that annotation from the action. etcli's rule is correct and stays.

### Blocked on a decision

- [ ] **How is etcli vendored?** planar's vendoring rule requires a pinned
      release archive (`URL` + `URL_HASH SHA256`), never a git checkout or a
      path dependency, and its build is supposed to work offline from a
      committed `vendor/` tree. When this item was written etcli was a private
      repository, so CPM could not fetch a release archive without
      credentials, and the options were to make etcli public, to vendor the
      source tree by hand as a documented exception, or to defer integration.
      The repository is public now (MIT), and [release.md](release.md) says
      consumers pin a release archive and its SHA-256 (M5, below). v0.1.0
      is the first release, so there is an archive to pin.

### Then

- [ ] Port planar's command declarations to etcli's vocabulary, advanced-tier
      profile
- [ ] Rewrite `planar.cli.help` / `schema` / `completion` to render from the
      etcli tree, keeping every existing parity assertion green
- [ ] Retire planar's `cmd`/`flag`/`parser` partitions

## M4 — Reflection

Blocked on toolchain, not on design — and now genuinely a swap: `describe` is
the only thing that changes, because `cmd_from<Spec>()` and everything below
it already consume descriptions through the accessors. Re-run the two probes
in `docs/toolchain-parity.md` § "Reflection: not available on this pin" at
every toolchain bump; when they pass:

- [ ] Give `describe` a default definition over `std::meta::members_of`,
      taking each field's name from `identifier_of` and its value category
      from `value_kind_of<[:type_of(member):]>()` — the same function
      hand-written descriptions already call, so today's descriptions agree
      with tomorrow's derivation rather than merely resembling it
- [ ] Add annotations for the two things a type cannot express: `field_role`
      (option vs positional) and requiredness
- [ ] Delete consumers' hand-written specializations — `derive.t.cpp`'s
      `derived == handwritten` assertions then run against reflected
      descriptions and catch any disagreement as a compile error
- [ ] Replace spec-derived capacity constants with exact derived bounds, and
      remove the capacity-exhaustion error paths that become unreachable

## M5 — Public readiness

Going public means committing to an API and to a story for people who are not
on this exact pinned toolchain.

- [x] LICENSE (MIT), CONTRIBUTING, SECURITY (with an explicit threat model),
      CODE_OF_CONDUCT
- [x] CI covering the pinned toolchain, on manual trigger only. Automatic CI
      on pushes and pull requests is ruled out: it floods the feedback loop
      with notifications. The gates run locally.
- [x] `scripts/toolchain-probe.sh` / `make toolchain-check`: fails when the
      LLVM major drifts off the pin, and announces when P2996 reflection
      becomes available. Automates the two standing "remember to re-check"
      notes in docs/toolchain-parity.md.
- [x] **API frozen enough to version.** The judgment call, and an operator
      decision rather than an engineering task. The surface has not changed
      shape since the port, but `field_info` gained members when the derivation
      bridge landed, which is exactly the kind of change a tag makes expensive.
      Decided for v0.1.0 (2026-12-15), the first release; the API stays pre-1.0
      and a breaking change bumps the minor version ([release.md](release.md)).
- [x] README aimed at someone who has never seen this stack, plus a spec,
      an architecture document, a quickstart, guides and examples
      (2026-12-09)
- [x] Release and API policy: [release.md](release.md)

Going public also settles M3's vendoring question: consumers pin a release
archive and its SHA-256 ([release.md](release.md)).
