# C++ toolchain pin

## Status

etcli-cpp builds with the same LLVM and CMake as the other locusipse C++
projects that will consume it. Every finding below was verified on macOS on
Apple Silicon; the move from LLVM 22.1.8 and CMake 4.4.2 to the versions below
was verified on 2026-12-09.

## Pinned versions (macOS, Homebrew, Apple Silicon)

| Component | Pinned version | Notes |
|---|---|---|
| LLVM/clang | **23** (verified on 23.1.7; Homebrew formula `llvm`, keg-only, `/opt/homebrew/opt/llvm`) | `scripts/toolchain-probe.sh` fails when the major drifts. |
| CMake | **4.5** or newer (verified on 4.5.1) | 4.5 made `import std;` stable; earlier releases needed a per-release experimental gate and are rejected. |
| Ninja | **1.13.2** | Required for C++ module dependency scanning; no other generator supports it. |
| Doxygen | 1.18.0, tracked as-installed | The `doxygen Doxyfile.lint` gate is live via `make lint`. See the SIGBUS note below. |

## Reflection: not available on this pin

The introspection seam's design rests on this, so it is recorded as a measurement rather than a
recollection. Against `/opt/homebrew/opt/llvm/bin/clang++` 23.1.7:

```
$ clang++ -std=c++26 -stdlib=libc++ -fsyntax-only refl.cpp
refl.cpp:2:33: error: type name requires a specifier or qualifier
    2 | int main(){ constexpr auto r = ^^S; (void)r; }
      |                                 ^

$ echo '#include <meta>' | clang++ -std=c++26 -stdlib=libc++ -x c++ -fsyntax-only -
<stdin>:1:10: fatal error: 'meta' file not found
```

There is no `-freflection` / `-freflection-latest` / `-fexperimental-reflection`
flag on this build; libc++ 23 ships no `<meta>`. P2996 is in C++26 and GCC's
feature branch has merged to trunk, but upstream Clang does not carry it and
the complete implementation is still Bloomberg's `clang-p2996` fork.

**These probes are automated.** `scripts/toolchain-probe.sh` (also
`make toolchain-check`, run locally before a change is done, and a step of the
manually triggered CI workflow) runs both, and
announces loudly when they start passing — that day is when the seam's swap
becomes a one-file change worth making. Reflection *becoming available* is
deliberately not a build failure: failing on good news trains people to ignore
the check.

The same script fails when the LLVM major drifts off the pin, with instructions
to re-run the probes and update this document and the script's
`PINNED_LLVM_MAJOR` in the same change.

## Derived import-std flag set (macOS, verified)

Homebrew LLVM is keg-only, so none of this is discoverable from a bare
`clang++` on `PATH`. `CMakePresets.json`'s `base` preset carries it:

```
CMAKE_CXX_COMPILER               = /opt/homebrew/opt/llvm/bin/clang++
CMAKE_CXX_FLAGS                  = -stdlib=libc++ -nostdinc++ -isystem /opt/homebrew/opt/llvm/include/c++/v1
CMAKE_EXE_LINKER_FLAGS           = -stdlib=libc++ -L/opt/homebrew/opt/llvm/lib/c++ -Wl,-rpath,/opt/homebrew/opt/llvm/lib/c++
CMAKE_CXX_STDLIB_MODULES_JSON    = /opt/homebrew/opt/llvm/lib/c++/libc++.modules.json
```

No `import std` gate is set: `CMakeLists.txt` requires CMake 4.5 and fails
configure when the compiler cannot provide `import std`.

`CXX_MODULE_STD` is set per target, never globally — forcing it onto vendored
CPM targets breaks their own configure.

## Warning-set carve-outs

Deliberate, narrow, and recorded so they are not mistaken for oversights:

| Carve-out | Scope | Why |
|---|---|---|
| `-Wno-c2y-extensions` | test binaries only (`cmake/module.cmake`, `etcli_test()`) | Catch2's `TEST_CASE` expands `__COUNTER__`, which clang 22 diagnoses as a C2y extension under `-Wpedantic`. Under warnings-as-errors that makes every `TEST_CASE` a build error. The library itself keeps the full strict set. |

## Installed module packages are relocatable (CMake 4.5)

On CMake 4.4.2 the module property files that `install(EXPORT ...
CXX_MODULES_DIRECTORY)` generates recorded absolute **source-tree** paths, so
an installed package broke when the checkout moved. CMake 4.5.1 records them
under the install prefix. The package exports three targets, `etcli::etcli`,
`etcli::run` and `etcli::generate`, and so has one property file for each. For the core:

```
$ grep -o '"etcli:version=[^"]*"' <prefix>/lib/cmake/etcli/modules/target-etcli-Debug.cmake
"etcli:version=${_IMPORT_PREFIX}/lib/etcli/modules/etcli-version.cppm"
```

`consumer_check` installs into a throwaway prefix on every test run, fails
unless there is exactly one module property file for each of the three targets,
and fails if any of them points at the source tree again. Both consumption
paths, from source and from an installed package, are supported.

## Doxygen: `export` must be macro-expanded away

`Doxyfile.lint` sets `PREDEFINED = export=`, which is inert unless
`MACRO_EXPANSION = YES`.
With expansion off, doxygen does not recognize an exported template's
declaration and reports

```
warning: parameters of member etcli::valid_names are not documented
warning: return type of member etcli::valid_names is not documented
```

for functions that are, in fact, fully documented — 135 phantom warnings
across this tree, versus 0 with `MACRO_EXPANSION = YES` +
`EXPAND_ONLY_PREDEF = YES`, which etcli sets.

Related: `.clang-format` sets `BreakTemplateDeclarations: Yes` for the same
reason — doxygen 1.18 also fails to associate a doc block with a function
whose template header shares its line, which etcli's 130-column limit would
otherwise produce.

## clang-tidy 22.1.8 segfaulted on some nested member access

Encountered while adding `etcli:render`: `clang-tidy` crashed deterministically
(exit 139, three runs out of three) on any TU that instantiated
`render_parse_error`, while `clang++` compiled the same TU cleanly under
`-Werror`. Narrowed by bisection to the function itself rather than to the
test, to instantiation rather than to constant evaluation, and to that one
function rather than to the partition.

The trigger was not isolated to a precise language construct; what fixed it was
hoisting a three-level nested member access (`tree.nodes_.at(...)` guarded by
two `if`s, reaching `positionals_.at(...).name_.view()`) out into a named
`detail::missing_positional_name()` helper. That is a better shape anyway — the
nesting had a meaning worth naming — so it stands on its own merits rather than
as a workaround, but the reason it was written that way is recorded here.

If `make lint` ever dies with a signal inside clang-tidy rather than reporting
a finding, suspect this class of thing before suspecting your code: a
clang-tidy crash is not a lint failure, and the two look nothing alike in the
output.

## Doxygen SIGBUS

Doxygen 1.18.0 has a nondeterministic upstream defect that kills the process
with SIGBUS on a clean tree, unrelated to load or content; a 25-50% crash rate
has been measured. `scripts/cpp-lint-doxygen.sh` retries up to 3 attempts, but ONLY on a signal death (exit >= 128); a genuine
lint failure under `WARN_AS_ERROR=YES` exits 1 and fails immediately with no
retry, so the gate stays honest under the flake.

## Platform coverage

Only macOS/Apple Silicon is verified. A Linux lane (apt.llvm.org,
`/usr/lib/llvm-<N>/bin/clang++`) follows if and when etcli needs one; do not
trust an unverified row here, add it after running the probes above under the
target image.
