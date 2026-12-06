# Toolchain

Validated configuration. Re-check the affected presets when upgrading CMake or
LLVM, and record the new versions here.

| Component | Version | Validated |
|---|---|---|
| CMake | 4.5.1 | 2026-11-29, macOS arm64 |
| LLVM / clang / libc++ | 23.1.6 (Homebrew) | 2026-11-29, macOS arm64 |
| Ninja | 1.13.2 | 2026-11-29 |
| Doxygen | 1.18.0 | 2026-11-29 |

Linux is a target platform, built with Homebrew's LLVM. There is no hosted
CI: the local gates (`make test-all`, `make test PRESET=asan`) are the check.

## Requirements

- **CMake 4.5 or newer.** 4.5 made `import std` stable, so no experimental
  gate is needed ([cmake/import-std-gate.cmake](../cmake/import-std-gate.cmake)
  rejects older releases).
- **LLVM clang 23+ with its own libc++.** [cmake/llvm-toolchain.cmake](../cmake/llvm-toolchain.cmake)
  selects one LLVM installation for the compiler, libc++, its module metadata,
  `clang-format` and `clang-tidy`: `-DCENTURION_ENGINE_LLVM_ROOT`, then
  `$LLVM_ROOT`, then `brew --prefix llvm`, then the `clang++` on `PATH`.
  The platform libc++ on macOS ships no `std` module, so the build links and
  runs against the selected one.
- **Ninja**, because module scanning needs it.
- **Doxygen** for `make doc-lint`.
- **Swift 6, optional.** Where `swift` is installed (Xcode or a Swift
  toolchain), `make test` also builds and tests the
  [swift-caller](../src/examples/swift-caller/README.md) example. Without it,
  that test isn't registered.

```sh
brew install llvm cmake ninja doxygen
```

## Building

```sh
make test-all                 # debug: build, unit tests, discovery, fmt-check, doc-lint
make test PRESET=asan         # ASan + UBSan
make test PRESET=tsan         # TSan
make build PRESET=release
make help
```

Or directly:

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug -L unit
```

| Preset | Build type | Notes |
|---|---|---|
| `debug` | Debug | first-party warnings are errors |
| `asan` | Debug | `debug` plus AddressSanitizer and UndefinedBehaviorSanitizer |
| `tsan` | Debug | `debug` plus ThreadSanitizer |
| `release` | RelWithDebInfo | |

Sanitizers apply to first-party targets and their tests only
(`CENTURION_ENGINE_SANITIZER`, see [cmake/targets.cmake](../cmake/targets.cmake)). The `asan` test
preset also sets `ASAN_OPTIONS=detect_leaks=1`: leak detection is on by
default on Linux but not on macOS, and leaks found only in Linux CI are
slower to fix.

`make test` runs the unit cases and then `scripts/check-test-discovery.sh`,
which fails if CTest registered a different number of cases than the Catch2
binaries contain. Every preset exports `build/<preset>/compile_commands.json`;
[.clangd](../.clangd) reads `build/debug`, so keep a debug build configured
for editor tooling. Run `make configure` after changing presets, and use a
fresh build directory after switching compilers.

## Consumers

A consumer that builds the engine from source as a subproject brings its own
toolchain. It must also be C++26 with `import std` from a clang/libc++ pair,
because clang refuses to import modules built for a different language
standard. The engine's tests, lint targets and toolchain checks are skipped
when it is not the top-level project. Its packages still come from its own
`vendor/`, whatever `CPM_SOURCE_CACHE` the consumer sets; a package both
projects pin (Glaze) is added once, by whichever declares it first, so pin
the same version. Set `CENTURION_ENGINE_SANITIZER` to match the consumer's
sanitizer build: the engine's libraries and Lua's `ldo.c` are instrumented
by it, and ThreadSanitizer needs every library instrumented.
