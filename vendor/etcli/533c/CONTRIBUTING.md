# Contributing

## Before anything else

Read, in this order:

1. The three decisions everything else follows from (ADR 0001 to 0003,
   kept with the owning product's documents, outside this repository):
   modules only, allocation-free, one introspection seam. These are invariants,
   not preferences, and each is enforced by something in the build rather than
   by review.
2. [`docs/toolchain-parity.md`](docs/toolchain-parity.md) — the pinned
   toolchain and the measured reasons for it.
3. [`docs/roadmap.md`](docs/roadmap.md) — what exists. Do not infer a capability
   from the README's description of the library's purpose.
4. [`CLAUDE.md`](CLAUDE.md) — the working rules, in the form a contributor
   (human or agent) needs them.

## Setting up

macOS on Apple Silicon, with Homebrew:

```sh
brew install cmake ninja llvm doxygen
./scripts/toolchain-probe.sh     # confirms the pin; also watches for reflection
```

The presets own the compiler, standard-library, module-manifest, and linker
configuration. `ETCLI_LLVM_PREFIX` overrides the LLVM prefix for the probe if
yours is not `/opt/homebrew/opt/llvm`.

## The loop

```sh
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
make lint        # needs a BUILT debug tree — clang-tidy wants materialized BMIs
make format      # rewrite in place
make asan        # the failure mode that replaces heap bugs in a library like this
```

Everything must be green on `debug`, `asan`, and `release`, and `make lint`
must pass, before a change is done.

Run them yourself. `.github/workflows/ci.yml` runs the same set, but only when
started by hand: CI never runs automatically on pushes or pull requests, so
nothing catches a skipped gate for you.

## What a change is expected to bring with it

The gates in this repository exist because each of them caught something. Adding
to them is part of the work, not overhead on top of it:

- **A new compile-time rule** arrives with a fixture in `tests/compile_fail/`
  and its marker registered in `tests/CMakeLists.txt`. A rule with no fixture
  can be deleted later and nothing will notice.
- **A new runtime path** arrives with allocation-guard coverage in the same
  change (`tests/allocation_guard.cpp`).
- **Anything that reads untrusted input or does bounds arithmetic over caller
  storage** gets touched in `tests/fuzz/token_fuzzer.cpp`.
- **A new export** gets a doc comment with `@param`/`@return`. Doxygen runs with
  `WARN_AS_ERROR`, so this is enforced.
- **A change to help layout** updates the exact expected pages in
  `tests/render.t.cpp`. That failing is the feature: help text is a user
  interface, and it should not drift without somebody re-approving it.

## Style

Comments explain *why*, not *what*. The existing files are the reference for
density: a decision that took thought gets a paragraph; a mechanical line gets
nothing. If you worked something out — a constraint, a rejected alternative, a
toolchain quirk — write it down where the next reader will hit it. A surprising
amount of this repository's value is in those notes.

Identifier naming is enforced by clang-tidy. Static data members are plain
`lower_case` with no suffix (`describe<T>::fields`, not `fields_`); this catches
people out.

## Commits

Explain the reasoning, not just the diff. If you rejected an approach, say
which and why — that is the part nobody can reconstruct later.
