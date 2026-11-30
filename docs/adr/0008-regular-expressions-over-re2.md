# ADR 0008 — Regular expressions in the sandbox, over RE2

**Status** · Proposed

## Context

[Gap G8](../extraction-plan.md#5-gaps-found-for-the-first-consumer-herdr-prompter)
covers rules that read an agent's reply text. herdr-prompter's T-071 rule
B4, `\bsign(ing)?[\s-]*off\b`, needs alternation, word boundaries and
classes such as `\s` and `\p{L}`. Lua patterns have none of these, so the
scenarios now spell each alternative as a separate frontier pattern. That
is the stopgap described in herdr-prompter's `docs/scenario-api.md`.

The owner has already chosen host functions over **RE2**. This ADR settles
how. The constraints are the sandbox's:

- **Bounded work.** A match runs inside one C call, where the instruction
  hook can't interrupt it. A backtracking engine (PCRE, `std::regex`, Lua
  patterns) can take exponential or high-polynomial time on a short
  pattern. RE2 runs in time linear in the subject length for every
  pattern, because it has no backreferences or lookaround.
- **The same answer everywhere.** The result of a match is part of a run's
  history. It must not depend on the platform, the locale or the C
  library's Unicode tables. RE2 carries its own Unicode tables and
  doesn't read the locale.
- **The same surface forever.** Whatever `lua-5.5-v5` exposes is frozen
  ([ADR-0007](0007-lua-v5-standard-library-and-json.md)).
- **Dependency policy.** Packages are vendored from a pinned release archive
  and never modified, and our build never calls `find_package`. RE2
  requires Abseil, and RE2's own CMake finds Abseil with
  `find_package(absl REQUIRED)`.

## Decision

Add a `regex` table to `lua-5.5-v5`, the same version ADR-0007 introduces.

### Functions

Every function takes the subject first, like the `string` functions, and
uses 1-based byte positions, as `string.find` does.

| Function | Returns |
|---|---|
| `regex.find(s, pattern [, init])` | `start, stop` and then each capture, or `nil` |
| `regex.match(s, pattern [, init])` | the captures, or the whole match when the pattern has none, or `nil` |
| `regex.gmatch(s, pattern)` | an iterator over successive non-overlapping matches, as `match` returns them |
| `regex.gsub(s, pattern, replacement [, n])` | the new string and the number of replacements; `replacement` is a string with `\0` to `\9`, a table indexed by the whole match, or a function of the captures, as in `string.gsub` |
| `regex.escape(text)` | `text` with every metacharacter quoted, for literal search |

An unmatched optional capture is `false`, so the positions of later
captures stay fixed.

### Semantics

- **The syntax is RE2's.** Flags are written inline (`(?i)`, `(?s)`, `(?m)`,
  `(?U)`), and there is no options argument. There are no backreferences
  and no lookaround. `\b`, `\w` and `\d` are ASCII, as in RE2.
  Unicode-aware classes are written `\p{L}`, `\p{N}`, `\pZ`. Named groups
  `(?P<name>…)` compile, and their captures are returned by position.
- **Subjects and patterns are UTF-8.** A pattern that isn't valid UTF-8, or
  that doesn't compile, raises a catchable error carrying RE2's message.
  Subjects are matched as RE2 matches UTF-8 text.
- **The matching mode is leftmost-first** (Perl's rule, RE2's default), not
  leftmost-longest.

### Limits and metering

- A pattern is at most **4 KiB**.
- Each compiled pattern may use at most **1 MiB** of RE2's memory
  (`RE2::Options::max_mem`). A pattern that needs more fails to compile
  with a catchable error. RE2's memory is outside the Lua allocator, so
  this limit, not the evaluation's memory limit, bounds it.
- Compiled patterns are cached per evaluation, at most **32** of them.
  Compiling the 33rd evicts the oldest, which keeps RE2's memory per
  evaluation under 32 MiB.
- **Metering**, on ADR-0007's rate (one instruction per 16 bytes):
  - a match charges the instruction budget for the bytes of subject it
    scans
  - a compilation charges 16 instructions per byte of pattern
  - `gsub` charges for the bytes it writes as well

  Linear time per byte is what makes this charge an honest bound.

### Building RE2 and Abseil

- RE2 and Abseil are vendored like every other package and pinned by
  release archive and SHA256. The candidates are RE2 `2025-11-05` and
  Abseil LTS `20260817.0`, the newest releases when this was written.
  Abseil is added through its own CMake (`SYSTEM YES`, tests off).
- RE2 is compiled by a first-party target over its vendored sources, as
  `centurion_engine_lua_c` compiles Lua. That target links the Abseil
  targets RE2 needs. RE2's own `CMakeLists.txt` is never run, so its
  `find_package(absl)` never runs either, and nothing is searched for on
  the system.
- Only the implementation unit of `centurion.engine.lua` includes RE2.
  Nothing in a module interface names it.

## Consequences

- Scenarios write reply rules as ordinary regular expressions. herdr-prompter's
  frontier-pattern stopgaps go away, and so does the need for Lua's own
  pattern functions, which ADR-0007 leaves out of v5.
- No pattern can stall the host. Every match is linear, charged to the
  budget, and its memory is bounded.
- **RE2's version becomes part of what v5 means.** Its Unicode tables
  change when Unicode adds characters, and that changes what `\p{L}`
  matches.
  - **Policy:** pin RE2, upgrade it rarely, and record in the upgrade PR
    which Unicode version the tables move to.
  - **Risk:** a run whose history depended on a changed answer is reported
    as `nondeterministic` by replay, not silently given a different result.
  - **Two versions at once:** one binary can't link two RE2 versions, so a
    behaviour change that has to be held back would need a new engine
    version with its own matcher. Until that's needed, the pin is the
    contract.
- `\b` is ASCII-only. A rule that needs a Unicode word boundary spells it
  with classes and non-capturing groups (`(?:^|[^\p{L}\p{N}_])`), with no
  lookbehind. This is RE2's documented limit, and it suits the reply rules
  we know of.
- **Abseil is the largest dependency so far.** It adds a large vendored
  tree, build time for the parts RE2 links, and two licences: BSD-3 for
  RE2 and Apache-2.0 for Abseil. Both allow a public release (P7).
- The first-party RE2 target has to follow RE2's source list when RE2 is
  upgraded. That's the same maintenance the Lua and SQLite targets already
  carry.

## Open questions for the owner

1. **The limits**: 4 KiB per pattern, 1 MiB of RE2 memory per pattern, and
   32 cached patterns per evaluation. These are generous for reply rules.
   Smaller limits would bound memory tighter.
2. **The function set**: `find`, `match`, `gmatch`, `gsub` and `escape`,
   matching `string`'s shape. A `regex.split`, or captures returned as a
   table keyed by group name, can be added on a later version if scenarios
   ask for them.
3. **Building RE2 under our own target**, rather than running its CMake
   with a generated Abseil package config. Recommended, because it keeps
   the "never `find_package`" rule absolute.

## References

- Gap G8: [extraction plan, section 5](../extraction-plan.md#5-gaps-found-for-the-first-consumer-herdr-prompter)
- [ADR-0007](0007-lua-v5-standard-library-and-json.md), the `lua-5.5-v5` surface and the metering rate
- The evaluator: `src/lua/lua.cpp`
- [Dependencies](../dependencies.md) and [vendor/](../../vendor/README.md)
- RE2 syntax: <https://github.com/google/re2/wiki/Syntax>
- herdr-prompter `docs/scenario-api.md`, rule B4 and its stopgap
