# ADR 0001 — Conventions, naming and public dependencies

**Status** · Accepted

## Context

centurion-engine is extracted from Centurion (`rdrsss/centurion` at
`b98cb4aa`); see the [extraction plan](../extraction-plan.md). Centurion
follows its own conventions: C++23, `src/lib/` and `src/cmd/`, a separate
`tests/` tree, and the private `etc` library for errors, JSON, logging and
argument parsing. The owner's newer projects (Tessera) follow the shared
`rdrsss/conventions-cpp` doctrine instead: C++26, `src/libs/` and
`src/cmds/`, tests beside the code, target helpers with a configure-time
architecture check, and Makefile gates for formatting and documentation.

Four questions had to be settled before any code moved, because each one
decides how every later phase lays out code:

1. which conventions the engine follows;
2. what its modules are called (`centurion.engine.*`, or keep `centurion.*`
   and rename inside Centurion);
3. what its CLI binary is called;
4. what to do about `etc`, which is private (Centurion ADR-0028) and so
   blocks a public release.

## Decision

1. **The engine follows `conventions-cpp`**, imported into
   [docs/conventions/](https://github.com/locusipse/project-standards/tree/main/cpp) at `a5e4c1d` (moved to project-standards'
   `cpp/` on 2026-12-06), the same
   import Tessera uses. C++26, named modules with `import std`, the layout and
   target helpers described in [architecture](../architecture.md), colocated
   `*.t.cpp` tests, and the `make test-all` gate. Engine-specific rules carry
   over from Centurion: ADRs for durability, replay, schema, Lua host and
   concurrency contracts; reversible migrations with documented schema; the
   coroutine rules; and versioned Lua host surfaces.
2. **Modules are `centurion.engine.<name>`**, namespaces
   `centurion::engine::<name>`, targets `centurion_engine_<name>` with alias
   `centurion_engine::<name>`. Centurion keeps `centurion.*` for what stays
   there, so the two never collide while Centurion consumes the engine (P5).
3. **The CLI binary is `centurion-workflow`**; `centurion-engine` names the
   library and the repository. (Revised by the owner on 2026-11-29, before
   this ADR was accepted: the binary was first named `centurion-engine`.)
4. **`etc` is replaced with public libraries**, not vendored and not copied
   in. `etc.error` becomes a first-party module; `etc.json`, `etc.log` and
   `etc.argpcli` become first-party modules over public packages, chosen
   and vendored in the phase that first needs them
   ([dependencies](../dependencies.md#planned-packages)).

## Consequences

- **Centurion must move to C++26 before it consumes the engine.** Clang
  refuses to import a module built for a different language standard, and
  `import std` is built per standard. P5's Centurion ADR has to include this.
- Consumers inherit the toolchain: CMake 4.5+, LLVM clang 23+ with its libc++,
  Ninja ([toolchain](../toolchain.md)).
- Moving code is not a plain copy. Each module is renamed, its tests move
  from `tests/<module>/` to `*.t.cpp` beside it, and every `etc` import is
  rewritten against the replacement module. Behaviour must not change in
  the move; the moved tests are the evidence.
- Removing `etc` lifts the only blocker the plan found for a public release
  (P7), at the cost of choosing and vendoring JSON, logging and argument
  parsing packages during P1 to P4.
- herdr-prompter, the first consumer, adopts the same conventions.

## References

- [Extraction plan](../extraction-plan.md), sections 1, 2 and 8.
- [Architecture](../architecture.md) for the layers and module map.
- Centurion ADR-0028 (vendoring the private `etc`), ADR-0024 (Botan
  amalgamation).
