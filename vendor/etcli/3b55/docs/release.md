# Releases and API policy

etcli-cpp is a source library: consumers build its module interface units
with their own compiler, from source or from an installed package. A release
is a git tag and the source archive GitHub serves for it.

## Versioning

Semantic versioning, from the first release (`v0.1.0`).

- **Before 1.0:** the API is still settling. Additive changes ship in patch
  releases (`0.1.x`). A breaking change bumps the minor version (`0.2.0`) and
  says what breaks in [CHANGELOG.md](../CHANGELOG.md).
- **From 1.0:** a bug fix or documentation change bumps the patch version; an
  additive change bumps the minor version; a breaking change bumps the major
  version.

The version lives in two places, which change together: `project(etcli
VERSION ...)` in `CMakeLists.txt` and `etcli::version()` in
`src/etcli-version.cppm`.

## What is public API

- Everything `import etcli;`, `import etcli.run;` and `import etcli.generate;` export: types, their data
  members, functions, concepts and constants. Names in `etcli::detail` are not
  public.
- The exact text of rendered help, usage and parse errors, and of the generated
  completion scripts, man pages and schema. Consumers and their tests compare it
  byte for byte, and the golden files compare it with etcli-zig's.
- `parse_error_category` values and what each one means.
- The compile-time validation rules: a declaration that compiles today keeps
  compiling.
- The default capacity profile (`default_capacities`).
- The installed CMake package: `find_package(etcli)` and the targets
  `etcli::etcli`, `etcli::run` and `etcli::generate`.
- What `run` writes and returns: the exit codes, the `error:` and `warning:`
  lines, the `--version` and `--about` built-ins, and the escape sequences of
  coloured help.

## What counts as breaking

- Removing or renaming an exported entity, or changing a member's type.
- Changing rendered text. Fixing text that contradicts the declaration (help
  omitting something the parser enforces, for example) is a fix, but it is
  still called out in the changelog, because consumers' golden files change.
- Rejecting argv that was documented as accepted, or accepting argv that was
  documented as rejected.
- Rejecting a declaration that used to compile. Before 1.0, a new rule that
  rejects an invalid, ambiguous or internally inconsistent declaration may
  ship in a patch release if the changelog says so.
- Lowering a default capacity.
- Raising the minimum LLVM or CMake version.

Additive: new exported entities, new fields with defaults that keep existing
declarations meaning the same thing, new value kinds or actions, higher
capacities, and argv syntax that used to be an error.

## Release checklist

The owner tags releases; a tag needs their go-ahead.

1. Set the version in `CMakeLists.txt` and `src/etcli-version.cppm`.
2. Move the `## [Unreleased]` entries in `CHANGELOG.md` under
   `## [x.y.z] - <date>`.
3. From a clean checkout, run every gate: `make toolchain-check`, the `debug`,
   `asan` and `release` presets with `ctest`, and `make lint`.
4. Confirm `LICENSE` is present and the README's License section matches.
5. Tag `vX.Y.Z` on `main` and push the tag.
6. Record the SHA-256 of the archive GitHub serves for the tag, so consumers
   can pin it:

   ```sh
   curl -fsSL https://github.com/locusipse/etcli-cpp/archive/refs/tags/vX.Y.Z.tar.gz | shasum -a 256
   ```

7. Publish a GitHub release for the tag, with the changelog section and the
   SHA-256.

## Consuming a release

Pin the tag and the archive's SHA-256, for example with CPM:

```cmake
CPMAddPackage(
  NAME etcli
  URL https://github.com/locusipse/etcli-cpp/archive/refs/tags/vX.Y.Z.tar.gz
  URL_HASH SHA256=<sha256>)
target_link_libraries(app PRIVATE etcli::etcli)
```
