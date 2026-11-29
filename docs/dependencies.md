# Third-party dependencies

Vendored C and C++ packages go through [CPM.cmake](https://github.com/cpm-cmake/CPM.cmake).
They are declared in [cmake/dependencies.cmake](../cmake/dependencies.cmake)
and committed under [vendor/](../vendor/README.md), so a fresh clone configures
and builds without network access once the [toolchain](toolchain.md) is
installed. The policy is in the
[conventions: package management](conventions/cmake.md#package-management-with-cpm).

## Current packages

| Package | Version | Used by | Archive SHA256 |
|---|---|---|---|
| CPM.cmake | 0.43.2 | build | `49a3bef91ceb65bb66d57255e12d1ffd22abc2f6408fa9fe4534c544a2f232aa` (the `cmake/CPM.cmake` file) |
| [Botan](https://botan.randombit.net) | 3.12.0 | `centurion.engine.crypto` (minimised amalgamation generated at configure time; needs python3) | `cf152f47723876a7b8544925fc37183089933b95b9b30f41e79ab2f263ab7995` |
| [uuidv7-h](https://github.com/LiosK/uuidv7-h) | 0.1.6 | `centurion.engine.crypto` | `c4daf5690b1959f2f6eb14c5514a979f455a9bf90fb849033ba44cbf8c2973d9` |
| Catch2 | 3.16.1 | tests only (`BUILD_TESTING`, top-level builds) | `d16bd1b8b2364918bd472cb216394acb93bde6784890df0d91bccfb3f28d777d` |

Botan is used only through `centurion.engine.crypto`, which generates a
minimised amalgamation (SHA-2, hex, base64, the system RNG, and hardware
SHA-2 on arm64 and x86_64) into the build tree with upstream's
`configure.py`, as Centurion ADR-0024 describes. Nothing is generated into
`vendor/`.

**No libuv.** Centurion's `async` used libuv only inside `io_executor`, as a
loop with a wake-up handle and one timer, and only Centurion's HTTP client
and gRPC listeners use that executor. The engine's `async` keeps the
`std`-thread executors and the coroutine primitives and leaves
`io_executor` (and libuv) in Centurion.

## Planned packages

Each extraction phase vendors only the packages its modules use
([extraction plan, section 6](extraction-plan.md#6-phases)). Versions are
chosen when the package is added; Glaze, Quill and CLI11 start from the
versions Tessera pins.

| Package | Phase | Replaces in Centurion | Used by |
|---|---|---|---|
| SQLite | P2 | — | `centurion.engine.store` |
| Lua 5.5.0 | P3 | — | `centurion.engine.lua` |
| Glaze | before P2 | `etc.json` (simdjson) | `centurion.engine.json` |
| Quill | before P2 | `etc.log` (spdlog) | `centurion.engine.log` |
| CLI11 | P4 | `etc.argpcli` | the CLI library |
| RE2 (and its abseil dependency) | P6 | — | the Lua `regex` host functions (gap G8) |

`etc.error` becomes a first-party error module with no third-party package.
Why `etc` is replaced rather than vendored is recorded in
[ADR-0001](adr/0001-conventions-naming-and-public-dependencies.md).

## Adding or updating a package

1. Add or edit one `CPMAddPackage()` block in `cmake/dependencies.cmake`, with
   a release archive `URL`, `URL_HASH SHA256=…`, `SYSTEM YES` and options that
   turn off upstream tests, examples and install rules.
2. Configure from a fresh build directory so CPM extracts it into `vendor/`.
3. Link it, `PRIVATE` where possible, to the first-party module that wraps it.
4. `git add -f vendor/<name>/<hash> vendor/<name>/<hash>.hash` and run
   `scripts/verify-vendor.sh` on the tree.
5. Update the tables here and in `vendor/README.md` in the same change.

For an update, `git rm` the old tree and its `.hash` file too. Never edit a
vendored tree.
