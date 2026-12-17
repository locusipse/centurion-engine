# Third-party dependencies

Vendored C and C++ packages go through [CPM.cmake](https://github.com/cpm-cmake/CPM.cmake).
They are declared in [cmake/dependencies.cmake](../cmake/dependencies.cmake)
and committed under [vendor/](../vendor/README.md), so a fresh clone configures
and builds without network access once the [toolchain](toolchain.md) is
installed. The policy is in the
[conventions: package management](https://github.com/locusipse/project-standards/blob/main/cpp/docs/cmake.md#package-management-with-cpm).

## Current packages

| Package | Version | Used by | Archive SHA256 |
|---|---|---|---|
| CPM.cmake | 0.43.2 | build | `49a3bef91ceb65bb66d57255e12d1ffd22abc2f6408fa9fe4534c544a2f232aa` (the `cmake/CPM.cmake` file) |
| [Botan](https://botan.randombit.net) | 3.12.0 | `centurion.engine.crypto` (minimised amalgamation generated at configure time; needs python3) | `cf152f47723876a7b8544925fc37183089933b95b9b30f41e79ab2f263ab7995` |
| [uuidv7-h](https://github.com/LiosK/uuidv7-h) | 0.1.6 | `centurion.engine.crypto` | `c4daf5690b1959f2f6eb14c5514a979f455a9bf90fb849033ba44cbf8c2973d9` |
| [SQLite](https://sqlite.org) | 3.53.3 | `centurion.engine.store.sqlite` (amalgamation) | `646421e12aac110282ef8cc68f1a62d4bb15fc7b8f09da0b53e29ee690500431` |
| [Lua](https://www.lua.org) | 5.5.0 | `centurion.engine.lua` (compiled as a static library; `lua-5.5-v5` and later open a standard-library subset) | `57ccc32bbbd005cab75bcc52444052535af691789dba2b9016d5c50640d68b3d` |
| [RE2](https://github.com/google/re2) | 2025-11-05 | `centurion.engine.lua`'s `regex` table on `lua-5.5-v5` and later (sources compiled by a first-party target; RE2's CMake never runs) | `87f6029d2f6de8aa023654240a03ada90e876ce9a4676e258dd01ea4c26ffd67` |
| [Abseil](https://github.com/abseil/abseil-cpp) | 20260817.0 (LTS) | RE2 only (its own CMake; only the targets RE2 links are built) | `f7e05179df39c45434cad433f5783840bb3788ef322976f9138bc6b72b3a107d` |
| [Glaze](https://github.com/stephenberry/glaze) | 9.1.0 | `centurion.engine.json` (header-only, implementation unit only) | `55f8a675397c505f9bee6c160e1c26b0085868f185d04d7a7727531fdbff4bd4` |
| [Quill](https://github.com/odygrd/quill) | 13.1.0 | `centurion.engine.log`'s default sink | `a08b93bafc7e712b28eb47e4a1ed9b60fc01ac7fad3ce269f1f100560a506a85` |
| [etcli-cpp](https://github.com/locusipse/etcli-cpp) | 0.2.0 | `centurion.engine.commands` and every binary built on it: its modules `etcli` and `etcli.run`, as `etcli::etcli` and `etcli::run` (its own CMake; tests off) | `22b04f747f2cb3b8f6e696b021629169751b7c15de70ec131f3c43e91fb1bffb` |
| Catch2 | 3.16.1 | tests only (`BUILD_TESTING`, top-level builds) | `d16bd1b8b2364918bd472cb216394acb93bde6784890df0d91bccfb3f28d777d` |

Botan is used only through `centurion.engine.crypto`, which generates a
minimised amalgamation (SHA-2, hex, base64, the system RNG, and hardware
SHA-2 on arm64 and x86_64) into the build tree with upstream's
`configure.py`. Nothing is generated into
`vendor/`.

**No libuv.** Centurion's `async` used libuv only inside `io_executor`, as a
loop with a wake-up handle and one timer, and only Centurion's HTTP client
and gRPC listeners use that executor. The engine's `async` keeps the
`std`-thread executors and the coroutine primitives and leaves
`io_executor` (and libuv) in Centurion.

**No OpenTelemetry SDK, HTTP client or protobuf.** `centurion.engine.telemetry`
posts OTLP's JSON encoding over HTTP/1.1 with a first-party client on a plain
TCP socket, and encodes it through `centurion.engine.json`; nothing new is
vendored.

`error`, `json` and `log` replaced an earlier internal library, which the
engine no longer uses; see [libraries](libs/README.md).

## Licence notices

`cmake --install <build> --component third-party-licenses --prefix <dir>`
installs the notices of every vendored package linked into
`centurion-workflow` under `<dir>/licenses/<package>/`. Ship them with the
binary. Catch2 is test-only and is not installed.

| Package | Installed | From |
|---|---|---|
| Abseil | `licenses/absl/LICENSE` | `vendor/absl/7ef2/LICENSE` |
| Botan | `licenses/botan/license.txt` | `vendor/botan/d9ea/license.txt` |
| etcli-cpp | `licenses/etcli/LICENSE` | `vendor/etcli/0610/LICENSE` |
| Glaze | `licenses/glaze/LICENSE` | `vendor/glaze/30c4/LICENSE` |
| Quill | `licenses/quill/LICENSE` | `vendor/quill/254b/LICENSE` |
| RE2 | `licenses/re2/LICENSE` | `vendor/re2/6a04/LICENSE` |
| uuidv7-h | `licenses/uuidv7/LICENSE` | `vendor/uuidv7/395d/LICENSE` |
| Lua | `licenses/lua/LICENSE` | the notice at the end of `vendor/lua/0b10/src/lua.h`, copied at configure time |
| SQLite | `licenses/sqlite/NOTICE` | the public-domain dedication at the top of `vendor/sqlite/b9c7/sqlite3.h`, copied at configure time |

Lua and SQLite ship no separate notice file, so the notice is copied out of
the header. Quill bundles {fmt}, whose licence waives the notice for
binaries. [cmake/third-party-licenses.cmake](../cmake/third-party-licenses.cmake)
lists the files; configuring fails if one is missing, so a package update that
moves its notice must update that list.

The component is on by default in a top-level build
(`CENTURION_ENGINE_INSTALL_LICENSES`). A consumer that builds the engine as a
subproject and ships a binary linking it either sets that option, which
installs the same files in the same component, or calls
`centurion_engine_install_third_party_licenses(<component>)`, or installs the
files in the table from its copy of the engine.

## Adding or updating a package

1. Add or edit one `CPMAddPackage()` block in `cmake/dependencies.cmake`, with
   a release archive `URL`, `URL_HASH SHA256=…`, `SYSTEM YES` and options that
   turn off upstream tests, examples and install rules.
2. Configure from a fresh build directory so CPM extracts it into `vendor/`.
3. Link it, `PRIVATE` where possible, to the first-party module that wraps it.
4. `git add -f vendor/<name>/<hash> vendor/<name>/<hash>.hash` and run
   `scripts/verify-vendor.sh` on the tree.
5. Update the tables here and in `vendor/README.md` in the same change. If
   the package is linked into a shipped binary, add its notice to
   `cmake/third-party-licenses.cmake` and the licence table above.

For an update, `git rm` the old tree and its `.hash` file too. Never edit a
vendored tree.
