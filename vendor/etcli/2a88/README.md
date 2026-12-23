# etcli-cpp

A C++26 modules-only, allocation-free library for declaring a command tree
and parsing arguments against it.

## Status

Status (2026-12-23): v0.1.0 was the first release; v0.2.0 bounds names (`max_name_`)
apart from prose (`max_text_`) in a capacity profile
([docs/guides/capacities.md](docs/guides/capacities.md)); v0.3.0 takes a tree by
reference, so symbol names no longer spell it out
([docs/guides/commands-and-trees.md](docs/guides/commands-and-trees.md)). No consumer uses etcli-cpp yet.
Command trees (written or derived), compile-time validation, argv parsing,
conversions, actions, and help and diagnostic rendering work, with a
compile-fail lane and a libFuzzer lane. Defaults are applied, positionals are
converted, and `result_from` fills in a typed result. The parse reads a line as
etcli-zig does: command words and options stand anywhere before `--`, a
boolean option is a flag, `--help` and `-h` end the parse with a help outcome,
and a choice outside its candidates fails with the nearest candidate as a
suggestion. A second module, `etcli.run`, attaches handlers to commands and runs
a program: it writes help, errors and deprecation warnings through the
writers you give it, colours help for a terminal and returns the exit code (also when
a write fails).
Commands can be hidden or deprecated, an option can fall back to an environment
variable, and an unknown command or option gets a "did you mean" within edit
distance 2. An option can name its value for help (`<FILE>`), carry a validator
that the parse runs on each value, and read a `duration` (`500ms`, `10m`) into
`std::chrono::nanoseconds` or a `path`. A third module, `etcli.generate`, writes
what the tree can say about the program: completion scripts for bash, zsh and
fish, man pages, a JSON schema of the commands and the files a packager installs,
each as a constant made at compile time or into a buffer you own, and `etcli.run`
answers the scripts' dynamic completion requests (`__complete`) through providers
you declare beside the tree. The first consumer (step 6 of the plan) is still
to come.
[docs/parity.md](docs/parity.md) lists every gap against etcli-zig and the
order they close in. The API is pre-1.0 ([release policy](docs/release.md)).
The build and tests are verified on macOS on Apple Silicon only.

## What it is for

etcli's goal is a CLI library driven entirely by reflection: you declare an
ordinary aggregate, and the library derives the command tree, option names,
arities, and bindings from the type. No macros, no registration lists, no
declaration vocabulary duplicating what the struct already says.

Reflection is not available on the pinned toolchain yet (clang 23.1.7 has no
P2996 — [measured, not assumed](docs/toolchain-parity.md#reflection-not-available-on-this-pin)),
so introspection currently enters through one explicit seam that becomes
reflection-backed in a single-file change later. That seam is the load-bearing
design decision in the repository: nothing but `etcli:introspect` inspects a
spec type, so the swap touches one file.

```cpp
import etcli;

struct opts {
  bool             verbose_{};
  std::string_view output_{};
  bool             dry_run_{};
};

// Today: one explicit description. Under reflection: deleted, derived instead.
// Everything below this block is already the final shape.
namespace etcli {
template <> struct describe<opts> {
  static constexpr std::array<field_info, 3> fields{{
      {.name_ = "verbose_", .index_ = 0, .value_ = value_kind_of<bool>()},
      {.name_ = "output_",  .index_ = 1, .value_ = value_kind_of<std::string_view>()},
      {.name_ = "dry_run_", .index_ = 2, .value_ = value_kind_of<bool>()},
  }};
};
} // namespace etcli

// Derive the command tree from the struct. `--verbose`, `--output`,
// `--dry-run`: the trailing `_` is dropped and interior underscores become
// hyphens, because a member is spelled the way C++ requires and an option is
// spelled the way a command line expects.
constexpr auto tree = etcli::cmd_from<opts>("tool", "Does a thing");
static_assert(etcli::valid(tree));

auto state = etcli::parse<tree>(etcli::borrowed_arguments::from_process(argc, argv));

// Help and diagnostics render into storage you own. Measure by rendering into
// nothing, then render for real — same code path, so the two cannot disagree.
etcli::text_sink measure{std::span<char>{}};
auto const       needed = etcli::render_help(tree, 0, measure).required_;

std::array<char, 1024> page{};
etcli::text_sink       help{page};
if (!etcli::render_help(tree, 0, help).truncated_) {
  std::print("{}", help.view());
}
```

The derived tree is not a parallel representation — it is
`static_assert`-equal to the same tree written by hand with the value API
(`cmd({...})` / `opt({...})`), which stays fully supported. That equality is
what lets derivation inherit compile-time validation, typed results, and the
allocation-free parse rather than reimplement any of them.

Note what the seam is: `consteval`, so a runtime call is ill-formed rather
than merely discouraged; the rest of the library constrains on the `described`
concept rather than on "a specialization exists"; and nothing outside the seam
may name `describe` — a rule the build enforces at configure time, not a
convention. Together those are what make the reflection swap a one-file
change.

## Getting started

### Requirements

macOS on Apple Silicon, Homebrew LLVM 23 with libc++, CMake 4.5 or newer, Ninja.
`make toolchain-check` verifies your toolchain matches the pin (and tells you
the day P2996 reflection becomes available, which is what the seam is waiting
for).
The presets own the compiler, standard-library, module-manifest, and linker
configuration — see [docs/toolchain-parity.md](docs/toolchain-parity.md) for
the pin and how it was verified.

Ninja is not a preference: it is the only generator that scans C++ module
dependencies.

### Build, test, lint

```sh
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
make asan        # ASan + UBSan
make release
make lint        # pinned clang-format + clang-tidy + doxygen (needs a built debug tree)

cmake --build --preset debug --target fuzz-smoke   # 30s exploratory fuzz run
make toolchain-check                               # verify the pin, probe for reflection
```

These are the gates, and they run locally. `.github/workflows/ci.yml` runs
the same set only when started by hand; CI never runs automatically.

`make` on its own lists the targets. Each preset builds into its own
`build/<preset>/`; configuring also drops a git-ignored `compile_commands.json`
symlink at the root for clangd.

### Consuming it

Two supported paths, both checked on every test run:

```cmake
# 1. From source
CPMAddPackage(NAME etcli ...)
target_link_libraries(app PRIVATE etcli::etcli)

# 2. From an installed package
find_package(etcli REQUIRED)
target_link_libraries(app PRIVATE etcli::etcli)
```

That is the core: `import etcli;` declares, parses and renders, and writes
nothing. To have handlers called, help and errors written and an exit code
returned, link the second module too and write `import etcli.run;`:

```cmake
target_link_libraries(app PRIVATE etcli::etcli etcli::run)
```

`etcli::run` links `etcli::etcli`, and the package installs all three modules. The runner
writes only through the writers you pass it, learns whether stdout is a
terminal, what `NO_COLOR` holds and what the variables behind the environment
fallback hold from you, and never exits; see
[running a program](docs/guides/running-a-program.md) and
[examples/notes.cpp](examples/notes.cpp). A program that renders its own
output links `etcli::etcli` alone and keeps a library with no I/O.

The third module writes the files a program ships beside its binary, and a
program that never does keeps them out of its build:

```cmake
target_link_libraries(app PRIVATE etcli::etcli etcli::generate)
```

`import etcli.generate;` gives the completion scripts, man pages, schema and
packaging artifacts as `constexpr` functions that write into a sink you own and
as constants (`etcli::completion_script<etcli::shell::bash, tree>()`) that cost
nothing at run time. It imports `etcli` only, writes no file and reads nothing of
the process; see [generating outputs](docs/guides/generating-outputs.md) and
[examples/pack.cpp](examples/pack.cpp).

The installed package ships module interface units, which your build
recompiles. BMIs are not portable across compiler versions or flags and are
never installed. The `consumer_check` test installs into a throwaway prefix,
builds a separate project against it, and fails if the package depends on
the source tree.

## Documentation

| Start here | |
|---|---|
| [Quickstart](docs/quickstart.md) | A first CLI in a few minutes |
| [Guides](docs/guides/README.md) | Each feature in depth, with snippets from the examples |
| [Examples](examples/) | Complete programs; `ctest` builds and runs them |
| [Parity with etcli-zig](docs/parity.md) | What is missing, and the order it lands in |
| [Releases and API policy](docs/release.md) | Versioning and what counts as breaking |
| [Changelog](CHANGELOG.md) | What changed |

## Three commitments

| | |
|---|---|
| **Modules only** | No first-party headers, `import std;` only. Enforced at configure time, not at review time. |
| **Allocation-free** | Parsing, conversion, results, errors, help rendering, `dispatch`, `run`, the generators and `complete` allocate nothing — rendering writes into a caller's `span<char>`, and measuring is just rendering into an empty one. Backed by an instrumented allocator that aborts at the offending call. |
| **One introspection seam** | Exactly one partition consumes a caller's type; everything below it sees declaration values. Enforced at configure time. |

## Layout

| Path | Role |
|---|---|
| `src/` | The core `etcli` module and its partitions (`etcli-<partition>.cppm`); `etcli-introspect.cppm` is the seam, `etcli-derive.cppm` the bridge |
| `src/run/` | The second module, `etcli.run` (`etcli-run-<partition>.cppm`): handlers, `dispatch`, `run`, the writers and the providers of dynamic completion |
| `src/generate/` | The third module, `etcli.generate` (`etcli-generate-<partition>.cppm`): completion scripts, man pages, the schema and packaging artifacts |
| `tests/` | Catch2 suites; `foreign_renderer.t.cpp` proves a consumer can render its own help format from the declaration; `allocation_guard.cpp` backs the allocation-free claim; `golden/` holds etcli-zig's generated files, which the generators are compared with; `compile_fail/` holds fixtures that must not compile; `consumer/` is built against a real install; `fuzz/` is the libFuzzer target and its seed corpus |
| `cmake/module.cmake` | `etcli_library()`, `etcli_run_library()`, `etcli_generate_library()`, `etcli_test()` and `etcli_example()` — the target factories |
| `cmake/invariants.cmake` | Modules-only and introspection-seam enforcement at configure time |
| `cmake/install.cmake` | Install + export rules |
| `examples/` | Complete programs, built and run by `ctest` (label `examples`) |
| `docs/` | Quickstart, guides, parity plan, release policy |
| `docs/toolchain-parity.md` | The pin, how it was verified, and the reflection probes |
| `docs/roadmap.md` | What each milestone built, and what is still missing |

## Related

- [`locusipse/etcli-zig`](https://github.com/locusipse/etcli-zig) — the Zig
  sibling; etcli-cpp is being brought to parity with it
  ([docs/parity.md](docs/parity.md))
- `argpcli` — the C++23 implementation etcli was ported from

## License

MIT — see [LICENSE](LICENSE). Contributions are welcome; start with
[CONTRIBUTING.md](CONTRIBUTING.md). Security reports go to the process in
[SECURITY.md](SECURITY.md), which also states the threat model plainly.
