# vendor/

Third-party source trees, committed so the project configures and builds
offline once the host toolchain is installed. CPM uses this directory as
`CPM_SOURCE_CACHE` and reads pinned declarations from
[cmake/dependencies.cmake](../cmake/dependencies.cmake).

The [dependency guide](../docs/dependencies.md) covers adding and updating
packages and lists what each one is used for.

| Directory | Package | Source archive |
|---|---|---|
| `botan/d9ea/` | Botan 3.12.0 | `https://github.com/randombit/botan/archive/3.12.0.tar.gz` |
| `glaze/30c4/` | Glaze 9.1.0 | `https://codeload.github.com/stephenberry/glaze/tar.gz/refs/tags/v9.1.0` |
| `lua/0b10/` | Lua 5.5.0 | `https://www.lua.org/ftp/lua-5.5.0.tar.gz` |
| `re2/6a04/` | RE2 2025-11-05 | `https://github.com/google/re2/releases/download/2025-11-05/re2-2025-11-05.tar.gz` |
| `absl/7ef2/` | Abseil 20260817.0 | `https://github.com/abseil/abseil-cpp/releases/download/20260817.0/abseil-cpp-20260817.0.tar.gz` |
| `quill/254b/` | Quill 13.1.0 | `https://codeload.github.com/odygrd/quill/tar.gz/refs/tags/v13.1.0` |
| `cli11/643a/` | CLI11 2.7.2 | `https://codeload.github.com/CLIUtils/CLI11/tar.gz/refs/tags/v2.7.2` |
| `etcli/533c/` | etcli-cpp 0.1.0 (commit `3c15153`) | `https://github.com/locusipse/etcli-cpp/archive/3c15153d15be8b13665e4ee2f1d5f6caa826d251.tar.gz` |
| `catch2/2535/` | Catch2 3.16.1 | `https://codeload.github.com/catchorg/Catch2/tar.gz/refs/tags/v3.16.1` |
| `sqlite/b9c7/` | SQLite 3.53.3 (amalgamation) | `https://sqlite.org/2026/sqlite-amalgamation-3530300.zip` |
| `uuidv7/395d/` | uuidv7-h 0.1.6 | `https://github.com/LiosK/uuidv7-h/archive/refs/tags/v0.1.6.tar.gz` |

The SHA256 for each archive is pinned in `cmake/dependencies.cmake`. The
`<hash>.hash` files are CPM's own bookkeeping. The `*.lock` files are
CPM's run-time state and are ignored by git.

## Never modify vendored sources

Every tree here must be byte-for-byte identical to its pinned upstream archive.
Don't patch, reformat, prune or "fix" anything in these trees. Adapt a package
from the outside instead:

- Set its build options in the `CPMAddPackage()` `OPTIONS`.
- Wrap its API in a first-party module (see [architecture](https://github.com/locusipse/products/blob/main/centurion/architecture/engine-architecture.md)).
- Keep first-party warning and module policy off its targets (`SYSTEM YES`).
- Report upstream bugs upstream, and take the fix by updating to the release
  that contains it.

Check a tree with:

```sh
scripts/verify-vendor.sh <archive-url> <sha256> vendor/<name>/<hash>
```

The script downloads the archive and checks its SHA256. Then it diffs every
file, confirms git tracks all of them, and compares the committed bytes (and
symlinks) with the archive's. Upstream `.gitignore` files can hide files from `git add`, and
upstream `.gitattributes` files (Glaze's `* text=auto eol=lf`) make git
rewrite line endings on add. Stage such a file with its exact bytes:

```sh
git update-index --cacheinfo 100644,$(git hash-object -w --no-filters <file>),<file>
```

Never stage a symlink that way: `hash-object` reads through the link and
commits the target's contents. Stage a symlink from its link text, which is
what the script checks for each of the archive's symlinks:

```sh
git update-index --cacheinfo 120000,$(printf '%s' "$(readlink <link>)" | git hash-object -w --stdin),<link>
```

## Recorded modifications

If a patch ever becomes unavoidable, record it here *before* committing it. Name
the files changed, the reason, the upstream issue or PR, and the release that
will let it be dropped. A vendored tree that differs from its archive without
an entry here is a defect.

None.
