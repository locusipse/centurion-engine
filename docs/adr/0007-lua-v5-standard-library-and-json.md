# ADR 0007 — `lua-5.5-v5`: a safe standard library and JSON values

**Status** · Proposed

## Context

The Lua sandbox opens no standard library. On every surface from
`lua-5.5` to `lua-5.5-v4`, a script sees only the `workflow` table. There's
no `pairs`, `type`, `tostring`, `string` or `table`, and JSON crosses the
boundary only as strings. That is enough to call activities and complete,
but not to read an activity's result and branch on it.
[Gap G1](../extraction-plan.md#5-gaps-found-for-the-first-consumer-herdr-prompter)
records why the first consumer can't work this way: herdr-prompter's
scenarios read turn kinds, timestamps and reply text from activity results.
Its prompter library is written with method calls (`A:send(…)`), which need
metatables.

Several things constrain the design:

- **Replay is the contract.** A run's history is checked by evaluating its
  frozen source again, so everything a script can observe must be the same
  on every evaluation, on every machine the engine runs on. Three things
  break that today and must stay out of reach:
  - addresses (`tostring({})` is `table: 0x…`, and `string.format("%p")`)
  - randomness and time (`math.random`, `os`)
  - results that depend on the platform's C library
- **A surface is frozen once a definition is admitted against it.** A
  committed `lua-5.5-v4` definition must keep seeing exactly the v4 surface,
  so new capabilities land on a new engine version (the rule behind
  Centurion ADR-0054's `lua-5.5-v4`).
- **The evaluator suspends a script by raising an error.** A host call that
  reaches a durable boundary (an activity to schedule, an interaction to
  wait on) unwinds the script with `lua_error` and a sentinel value, which
  the top-level `lua_pcall` inspects. The instruction budget and the
  memory limit are enforced the same way. If a script gets `pcall`,
  `xpcall` or coroutines with today's semantics, it can catch a boundary and
  run past it, or catch the budget error and loop forever.
- **The instruction budget counts only VM instructions.** Work done inside a
  C function is free. Every C function the sandbox gains is a way to do
  unbounded work in one instruction unless it is charged.
- **Lua's pattern matcher backtracks.** `string.find`, `match`, `gmatch`
  and `gsub` can take time polynomial in the subject length, with an
  exponent set by the pattern, all inside one C call that the instruction
  hook never interrupts. A short pattern over a reply-sized string can
  stall the host.

## Decision

Add the engine version **`lua-5.5-v5`**: exactly the `lua-5.5-v4` surface,
plus the standard-library subset and the `json` table below. `lua-5.5` to
`lua-5.5-v4` don't change. Every `workflow.*` function behaves on v5
exactly as on v4, and still takes and returns JSON as strings. Scripts
convert with `json.decode` and `json.encode`, so a durable payload is
produced by one canonical encoder.

### What v5 opens

| Library | Opened | Left out, and why |
|---|---|---|
| base | `assert`, `error`, `getmetatable`, `ipairs`, `next`, `pairs`, `rawequal`, `rawget`, `rawlen`, `rawset`, `select`, `tonumber`, `type`, `_VERSION`; and, changed as described below, `pcall`, `xpcall`, `setmetatable`, `tostring` | `print`, `warn` (no output channel); `load`, `loadfile`, `dofile`, `require` (no code from anywhere but the frozen source); `collectgarbage` (exposes and steers the collector) |
| `string` | `byte`, `char`, `len`, `lower`, `upper`, `rep`, `reverse`, `sub`, `pack`, `packsize`, `unpack`; `format` (changed) | `find`, `match`, `gmatch`, `gsub` (the backtracking matcher; searching goes through RE2, [ADR-0008](0008-regular-expressions-over-re2.md)); `dump` |
| `table` | `concat`, `insert`, `move`, `pack`, `remove`, `sort`, `unpack` | — |
| `utf8` | all: `char`, `charpattern`, `codes`, `codepoint`, `len`, `offset` | — |
| `math` | `abs`, `ceil`, `floor`, `fmod`, `max`, `min`, `modf`, `sqrt`, `tointeger`, `type`, `ult`, `huge`, `pi`, `maxinteger`, `mininteger` | `random`, `randomseed` (nondeterministic); `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `exp`, `log` (their last bit can differ between C libraries; `sqrt` is correctly rounded by IEEE 754 and stays) |
| `coroutine`, `os`, `io`, `package`, `debug` | — | coroutines would catch boundaries the way `pcall` does; the rest are I/O, time, environment or introspection |

The string metatable is set as usual, so method syntax (`s:upper()`) works
for the functions that are opened.

### Changed functions

- **`pcall` and `xpcall` never catch the engine's own unwinding.** An
  error carrying a boundary sentinel, the instruction-budget error or a
  memory error is raised again unchanged. The evaluation marks which of
  those it raised, so the check doesn't depend on the error message. Every
  other error is catchable: `error(...)`, a bad argument to a library
  function, or invalid JSON passed to `json.decode`.
- **`tostring`, and `%s` in `string.format`,** render a table, function,
  thread or userdata without a `__tostring` metamethod as its type name
  alone (`"table"`), never with an address. `string.format` refuses `%p`.
- **`setmetatable` refuses** a metatable with `__gc` (finalizers run when
  the collector decides) or `__mode` (weak entries disappear when the
  collector decides). Every other metamethod works.

### Metering

Each opened C function, and each `json` function, charges the instruction
budget for the bytes it reads and writes: one instruction per 16 bytes of
string arguments and string results, at least one per call. That covers
`string.rep`, `table.concat`, `upper`, `json.encode`, `json.decode` and
the rest. Combined with the memory limit, this keeps the budget meaningful:
a loop can't buy megabytes of C work for a handful of VM instructions. The
rate is a constant of the engine version, because a run's success under its
budget is part of its history.

### `json`

- **`json.decode(text)`** returns a Lua value:
  - an object becomes a table with string keys
  - an array becomes a sequence `1..n` marked as an array
  - `null` becomes `json.null`, a unique sentinel, so a key whose value is
    null survives (a `nil` would drop it)
  - an integer becomes a Lua integer, and a number with a fraction or
    exponent becomes a float
  - text that isn't JSON raises a catchable error

  The parser is `centurion.engine.json`: UTF-8 only, depth at most 256,
  last duplicate key wins. An integer outside the signed 64-bit range is an
  error, not a float that silently loses digits.
- **`json.encode(value)`** returns canonical text, the same bytes for the
  same value on every evaluation:
  - no whitespace
  - object keys sorted by their UTF-8 bytes
  - integers as integers, and finite floats in their shortest round-trip
    form, always with a `.` or an exponent so they decode as floats again
  - strings escaped as `centurion.engine.json` writes them
  - `json.null` as `null`

  Which tables become arrays:
  - a table marked as an array (by `json.decode` or `json.array`) is an
    array
  - an unmarked table whose keys are exactly `1..n` with `n ≥ 1` is an
    array
  - any other table with only string keys is an object, and the empty
    table is `{}`

  It raises a catchable error for a mixed or sparse table, a non-string
  key in an object, a float that isn't finite, a string that isn't UTF-8,
  a function or other non-data value, or nesting deeper than 256.
- **`json.array(t)` and `json.object(t)`** mark `t` and return it, so an
  empty table can be encoded as `[]` or `{}` deliberately.

### Registration and the frozen surface

The runtime registers `lua-5.5-v5` always, not only when a consumer
supplies extensions. Without extensions, its contract resolver is empty, so
a v5 script that schedules an activity gets the same unregistered-contract
refusal v4 gives. The engine's own `centurion-workflow` binary can then
check and run v5 scripts that complete, interact and hold. `lua-5.5-v3` and
`lua-5.5-v4` stay as they are.

A test freezes v5's global environment: every global name, and every member
of every opened library table, compared with a committed list. Adding or
removing anything fails the test, and the fix is a new engine version, not
an edit to the list.

## Consequences

- Scenarios can read activity results, branch on them, build tables and
  use method calls. herdr-prompter's prompter library and the T-071
  scenarios target `lua-5.5-v5`.
- Every nondeterminism we know of in the opened subset is closed: addresses,
  collector timing, randomness, platform math. Three things remain:
  - **The `^` operator** calls the C library's `pow` and has been reachable
    since `lua-5.5`. Integer powers with exact results are exact in the C
    libraries we build against, but a fractional power could differ in its
    last bit between platforms. Scenario guidance should be to avoid `^`
    on fractional values.
  - **Table iteration order** with `pairs` is deterministic because the
    state uses a fixed hash seed, but it is Lua's internal order, not
    insertion order. Code that needs an order should sort the keys.
    `json.encode` already does.
  - **Upgrading Lua** changes the iteration order and the instruction
    count. That was already a contract (`lua_version` is frozen per
    definition), and replay reports such a change as `nondeterministic`,
    not as a silently different result.
- Lua's own pattern functions aren't available on v5. Searching and
  replacing go through `regex` ([ADR-0008](0008-regular-expressions-over-re2.md)),
  so herdr-prompter's frontier-pattern stopgaps become ordinary regular
  expressions. A script that only needs literal search uses
  `regex.find(s, regex.escape(literal))`.
- `pcall` makes script errors recoverable, but never the engine's
  boundaries or its limits. A script can't schedule two activities in one
  evaluation (gap G3 stays as it is), and it can't outlive its budget.
- Each opened function is a little more work to maintain: the metering
  wrapper, the `tostring`, `format` and `setmetatable` changes, and the
  frozen-surface test.

## Open questions for the owner

1. **Leave out Lua patterns** (`find`, `match`, `gmatch`, `gsub`) on v5,
   and route all searching through RE2? Recommended. The alternative keeps
   them and accepts a host stall that nothing bounds.
2. **Leave out coroutines** on v5? Recommended. They can be added on a later
   version with the same rethrow rule as `pcall` if a scenario needs them.
3. **`workflow.input()` keeps returning a string** on v5, and scripts call
   `json.decode(workflow.input())`? Recommended, because it keeps v5 a pure
   superset of v4. herdr-prompter's library hides it. The alternative
   returns the decoded value on v5.
4. **The metering rate** of one instruction per 16 bytes, against the
   default budget of 1,000,000 instructions and 4 MiB of memory. That
   admits about 16 MB of string work per evaluation.

## References

- Gap G1: [extraction plan, section 5](../extraction-plan.md#5-gaps-found-for-the-first-consumer-herdr-prompter)
- The evaluator: `src/lua/lua.cpp`, `src/lua/lua.cppm` (`host_api`, `engine_version`)
- Registration: `src/runtime/runtime.cpp` (`runtime::open`)
- JSON: [`centurion.engine.json`](../libs/README.md#centurionenginejson)
- [ADR-0008](0008-regular-expressions-over-re2.md), regular expressions on the same version
- Centurion ADR-0054, which introduced `lua-5.5-v4` as a new frozen version
- herdr-prompter `docs/scenario-api.md`, the scenario API that targets this version
