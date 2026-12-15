# etcli-cpp

`etcli`, a C++26 library for command-line programs: modules only,
allocation-free, with command trees validated at compile time, argv parsing,
typed results, help rendering, and the completion scripts, man pages and schema generated from a tree. It is being brought to parity with
[etcli-zig](https://github.com/locusipse/etcli-zig) so that every
first-party locusipse C++ CLI parses its arguments with it
([docs/parity.md](docs/parity.md)). The repository moved to the locusipse
organization on 2026-12-09 and was renamed etcli-cpp; the module and the CMake package keep the name `etcli`.
The repository is public under the MIT licence.

Follow [project-standards](https://github.com/locusipse/project-standards).
For locusipse members, the workspace guide also applies. This guide adds only
what is specific to this repository.

## Context routing table

| If the work is about… | Read first |
|---|---|
| What the library is, building it, consuming it | [README.md](README.md) |
| A first CLI in a few minutes | [docs/quickstart.md](docs/quickstart.md) |
| Using a feature in depth | [docs/guides/README.md](docs/guides/README.md) |
| Runnable programs; the guides quote them, and `ctest` builds and runs them | [examples/](examples/) |
| Versioning, what is public API, what counts as breaking, the release checklist | [docs/release.md](docs/release.md) |
| What changed, release by release | [CHANGELOG.md](CHANGELOG.md) |
| The CI workflow (manual trigger only; never automatic) | [.github/workflows/ci.yml](.github/workflows/ci.yml) |
| What is missing against etcli-zig, and the order it lands in | [docs/parity.md](docs/parity.md) |
| What has been built, milestone by milestone, and what is still missing | [docs/roadmap.md](docs/roadmap.md) |
| The compiler and CMake pin, how it was verified, the reflection probes, warning carve-outs | [docs/toolchain-parity.md](docs/toolchain-parity.md) |
| The core library: the `etcli` module and its partitions; `etcli-introspect.cppm` is the seam, `etcli-derive.cppm` the bridge | [src/](src/), entry point [etcli.cppm](src/etcli.cppm) |
| The second module, `etcli.run`: handlers, `dispatch`, `run`, the writers and the providers of dynamic completion; it imports `etcli` and reaches the process only through its caller | [src/run/](src/run/), entry point [etcli-run.cppm](src/run/etcli-run.cppm), [the guide](docs/guides/running-a-program.md) |
| The third module, `etcli.generate`: completion scripts, man pages, the schema and packaging artifacts; it imports `etcli` only and writes no file | [src/generate/](src/generate/), entry point [etcli-generate.cppm](src/generate/etcli-generate.cppm), [the guide](docs/guides/generating-outputs.md), [examples/pack.cpp](examples/pack.cpp) |
| Unit suites, the allocation guard, compile-fail fixtures, the installed-package consumer, the fuzz target, and etcli-zig's generated files the generators are compared with (`tests/golden/`) | [tests/](tests/), [tests/golden/README.md](tests/golden/README.md) |
| Target factories, configure-time invariants, install rules | [cmake/](cmake/) |
| C++ style, layout and tests | [C++ standards](https://github.com/locusipse/project-standards/tree/main/cpp) |
| Branches, commits and pull requests | [Git rules](https://github.com/locusipse/project-standards/blob/main/general/git.md) |
| Contributing, security, conduct | [CONTRIBUTING.md](CONTRIBUTING.md), [SECURITY.md](SECURITY.md), [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) |

Register every new top-level directory or document in this table.

## Rules

- **Public repository.** Nothing private goes here: no links to or content
  from private locusipse repositories, product plans or internal names
  beyond what is already public.
- **Docs follow the code.** A behaviour change updates the specification, a
  structural change the architecture, and a new decision gets an ADR, all
  three kept with the owning product's documents, outside this repository (the workspace guide routes to
  them); a user-visible change gets a `CHANGELOG.md` entry.
  Guide snippets are copied from `examples/` or `tests/`, which `ctest`
  builds, so change the source and the snippet together.
- **Compatibility is named.** A change to the exported API, rendered text,
  parse errors, validation rules or default capacities says so in the
  changelog and follows [docs/release.md](docs/release.md).
- **Consumers pin a tag.** Releases are tags (`vX.Y.Z`); tagging needs the
  owner's go-ahead.

## Workflow

Follow [git.md](https://github.com/locusipse/project-standards/blob/main/general/git.md):
branch by intent, never commit to `main`, open draft pull requests, and the
owner merges. Sign off every commit (`git commit -s`).

Before reporting work done, run the gates in [Build and test](#build-and-test):
the `debug` and `asan` presets with `ctest`, and `make lint`. Ask the owner
before a `release` build on the shared Mac.

## Hard rules

- **Modules only.** No `.h`/`.hpp` anywhere. No textual `#include <...>` in a
  library unit — `import std;` only. Test TUs may include Catch2 headers, in
  include-then-import order. `cmake/invariants.cmake` fails configure on
  violations; do not weaken it to land a change.
- **No dynamic allocation** in parsing, conversion, results, errors,
  rendering, or dispatch. Capacity exhaustion is a structured error or a
  compile error, never silent truncation, never a heap fallback. New runtime
  paths arrive with allocation-guard coverage in the same change. Rendering is
  where this is easiest to abandon by accident — anything that returns text
  writes into a caller's `span<char>` via `text_sink` and reports truncation,
  never returns an owning string.
- **A new compile-time rule arrives with a compile-fail fixture.** If you add
  a `static_assert` or validator that rejects a malformed declaration, add a
  case under `tests/compile_fail/` and register it in `tests/CMakeLists.txt`
  with the marker text your diagnostic emits. A rule with no fixture can be
  deleted later and nothing will notice — which is precisely how compile-time
  guarantees rot.
- **Anything that touches argv or writes into a caller's buffer belongs in the
  fuzz walk.** `tests/fuzz/token_fuzzer.cpp` parses a hostile token stream and
  then renders from the result, into both a generous and a deliberately tiny
  buffer, so the truncation path runs on every input. A new surface that reads
  untrusted input or does bounds arithmetic over caller storage should be
  touched there in the same change. `run` and `dispatch` are in it, into a
  writer that fits and one that refuses; so are every generator (into a large
  and a tiny sink) and `complete` (with hostile words).
- **Declaration vocabulary that nothing enforces is a bug, not a TODO.** A
  field a caller can set that the parser reads and ignores is a silent wrong
  answer: the declaration says one thing and the runtime does another, with no
  diagnostic. `option_node::required_` and every `constraint_node` were exactly
  that until the postcondition checks in `:parse_state` landed, and
  `option_node::default_value_`, positional value conversion and
  `command_result` until `result_from` and `apply_positional` did (docs/roadmap.md
  M2.5). Do not add a new declaration field without the code that acts on it.

- **Help layout is asserted exactly.** `render.t.cpp` compares whole pages
  under `static_assert`. Changing spacing, section order, or wording is
  supposed to fail the build and be re-approved by editing an expectation —
  help text is a user interface, and a test that only checked "contains
  --verbose" would let it rot while staying green.
- **Introspection only through `etcli:introspect`.** No parser, validator,
  renderer, or result type may inspect a spec type directly — they consume
  `field_info`. Nothing outside the seam names `describe`. Constrain on the
  `described` concept, never on the existence of a specialization. The seam
  is `consteval` and stays that way.
- **Everything spec-shaped is `consteval`; everything argv-shaped is
  `constexpr`.** Keep the parse path constant-evaluable so tests can
  `static_assert` whole parses — the suite's `static_assert`s are only
  possible because nothing in that path escapes constant evaluation. Losing
  that is a real regression even when the runtime behavior is unchanged.
- **One library target per module.** The partitions of the core `etcli` module
  all belong to the `etcli` target (`cmake/module.cmake`); splitting them
  across targets produces duplicate BMI ownership that Ninja reports as a
  dependency cycle. `etcli.run` and `etcli.generate` are separate named
  modules, not partitions: the partitions of each belong to its own target,
  `etcli_run` (`etcli::run`, `etcli_run_library()`) and `etcli_generate`
  (`etcli::generate`, `etcli_generate_library()`), and each links `etcli::etcli`
  and nothing of the other. The core never imports either, and neither imports
  the other. `etcli.run` reaches the process only through what its caller
  passes: writers, whether stdout is a terminal and an environment lookup. It
  calls no `isatty` or `getenv`, owns no stream (the one exception is
  `stdio_writer`'s `std::fwrite` and `std::fflush`) and never exits.
  `etcli.generate` writes into a caller's sink and into nothing else: it writes
  no file, reads nothing of the process and allocates nothing; its constant
  forms are `generated<N>` values made at compile time.
- **Generated outputs match etcli-zig's.** `tests/golden/` holds etcli-zig's
  own files for two trees (`tests/generate_golden.t.cpp` compares them byte for
  byte), and every difference is a listed substitution there and in
  [docs/parity.md](docs/parity.md). Change a generator and the golden test, the
  whole-output `static_assert`s in `tests/generate.t.cpp` and the parity list
  together; never edit a golden file to match the code.
- **A candidate a shell reads must be shell-safe.** The scripts embed static
  candidates in a word list the shell expands, and `complete` writes what a
  script's shell reads, so both allow only letters, digits and `- _ . / @ % + , =`
  (`coherent_completion`, `candidate_writer`). Do not widen that set.
- **Pinned tools.** Use `/opt/homebrew/opt/llvm/bin/clang-format` and
  `clang-tidy`, not whatever `PATH` finds. These are versioned dialects.

## Build and test

```sh
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
make asan       # ASan + UBSan — the failure mode that replaces heap bugs here
make release
make lint       # clang-format + clang-tidy + doxygen; needs a BUILT debug tree
make format     # rewrite in place

ctest --preset debug -L compile-fail   # just the must-not-compile lane
ctest --preset debug -L fuzz           # deterministic seed-corpus replay
ctest --preset debug -R consumer_check # just the installed-package gate
cmake --build --preset debug --target fuzz-smoke   # 30s exploratory fuzz run
```

`compile_fail.*` and `consumer_check` drive the build system, so they hold a
shared `RESOURCE_LOCK` and never run concurrently with each other — `ctest -j`
is safe. `tests/compile_fail/` is excluded from `make lint`: those fixtures
are supposed to be ill-formed.

`make lint` requires a
built debug tree, not merely a configured one: clang-tidy needs a compilation
database with materialized module BMIs.

Doxygen runs with `WARN_AS_ERROR=YES` over `src/`, so every exported entity
needs a doc comment — including `@param`/`@return`. A new export without docs
fails the gate.

## Conventions

- Identifier naming is enforced by clang-tidy: `lower_case` everywhere, `_`
  suffix on public non-static members, `_` prefix on private members, and
  `CamelCase` template parameters as the deliberate exception — the visual
  signal separating a template parameter from a concrete type. Static data
  members are plain `lower_case` with no suffix (this catches people out;
  `describe<T>::fields`, not `fields_`).
- Partition files are `etcli-<partition>.cppm` for partition
  `etcli:<partition>`. Only `etcli.cppm` re-exports; a consumer writes
  `import etcli;` and never names a partition. The same holds for `etcli.run`:
  `src/run/etcli-run-<partition>.cppm` is the partition `etcli.run:<partition>`,
  and only `etcli-run.cppm` re-exports; the same for `etcli.generate` in
  `src/generate/etcli-generate-<partition>.cppm`.
- Comments explain why, not what. The existing files are the reference for
  density: a decision that took thought gets a paragraph, a mechanical line
  gets nothing.
- Warning carve-outs are scoped to the target that needs them and recorded in
  `docs/toolchain-parity.md` § Warning-set carve-outs. Never global.

## etcli's renderer is a default, not a requirement

A consumer with its own byte-exact help format renders it themselves, from the
declaration tree — every field of `command_node`, `option_node`, and
`positional_node` is exported for exactly that reason.
`tests/foreign_renderer.t.cpp` is the standing proof, reproducing the help
format of planar's former C++ CLI byte-for-byte using only public types.

Keep it that way. If something a foreign renderer needs is only reachable
through `detail`, that is a gap in the exported surface, not a reason for the
consumer to reach in.

## The two front doors

etcli has two ways to declare a CLI, and both are supported:

- The **value API** — `cmd({...})`, `opt({...})`, `pos({...})`. Full
  expressive range: aliases, constraint groups, choice sets, `append`/`count`
  actions, per-command capacity profiles.
- The **derived API** — `cmd_from<Spec>()` over a described struct
  (`etcli:derive`). Concise, and the path reflection eventually makes
  automatic.

They are not parallel implementations. `cmd_from<Spec>()` produces an ordinary
`command_tree`, and `derive.t.cpp` asserts it is `static_assert`-equal to the
hand-written equivalent. Keep it that way: if you add behavior to derivation
that the value API cannot express, you have created a second declaration
system, and the equality assertions will tell you so.

What is deliberately NOT derivable, and should stay that way: `append` and
`count` actions (statements about repetition, not properties of a type),
`choice` value sets (a closed candidate list is authored, not inferred), the
`path` kind (text that says what it names, not a property of the type),
`value_name_` and validators (authored help and checks), and a
command's name, summary, and subcommand structure (facts about the program,
which reflection will not supply either — they are arguments to `cmd_from`).

## Where the code came from

etcli was ported from argpcli, an earlier C++23 library that was never
published. The port
is complete; nothing here should need it.
