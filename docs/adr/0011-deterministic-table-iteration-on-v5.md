# ADR 0011 — Deterministic table iteration on `lua-5.5-v5`

**Status** · Accepted (owner decision, 2026-11-30)

## Context

[ADR-0007](0007-lua-v5-standard-library-and-json.md) opens `pairs` and
`next` on `lua-5.5-v5`. It says their order is deterministic because the
state uses a fixed hash seed, and that only an upgrade of Lua changes it.

That holds for string, number and boolean keys. It doesn't hold for
reference keys:

- **Lua hashes a table, function, thread or userdata key by its address**
  (`hashpointer` in `ltable.c`). That includes `json.null`, which is a light
  userdata.
- **Addresses come from `malloc`** in a multithreaded host, so they differ
  between evaluations of one run and between processes.
- **Every key in such a table is affected.** Where a key lands decides
  which entries collide, and Lua moves colliding entries. So the order of
  the table's string keys can change too, not just the reference keys.

A script that iterates such a table and acts on the order, for example by
scheduling an activity for the first key it sees, can make a different
decision when replayed. Replay then reports the run as `nondeterministic`.
Earlier surfaces couldn't iterate at all, so the problem is new with v5.

Lua's own order for data keys is deterministic, but it depends on the
table's insertion history and on Lua's internals, so readers can't predict
it from the code. ADR-0007 already accepted that an upgrade of Lua changes
it.

## Decision

On `lua-5.5-v5`, `pairs` and `next` visit keys in a **defined sorted
order**, and refuse reference keys. ADR-0007's surface keeps the same
names; this changes what `pairs` and `next` do.

### The order

1. **Numbers**, by numeric value. Integer and float keys are compared
   exactly, without converting one to the other.
2. **Strings**, by their bytes. The locale's collation is never used.
3. **Booleans**: `false` before `true`.

A key of any other type (table, function, thread, userdata, light
userdata) raises a catchable error from `pairs` or `next`: such a key has
no order that is the same on every evaluation. The error doesn't depend on
where the key would have landed, because `pairs` and `next` look at every
key before they return one.

### `pairs(t)`

- **`__pairs` keeps working.** If `t` has a `__pairs` metamethod, `pairs`
  calls it, as stock Lua does. The script then decides the order.
- **Otherwise `pairs` takes a snapshot.** It collects `t`'s keys, sorts
  them, and returns an iterator over that snapshot. The iterator reads each
  value with a raw get when it reaches its key, and skips a key whose value
  has since become `nil`, so clearing fields during a loop is safe, as Lua
  allows. A key added during the loop isn't visited.
- **Cost:** one instruction per key collected, charged by `pairs`.

### `next(t, k)`

- `next(t)` returns the smallest key and its value.
- `next(t, k)` returns the smallest key greater than `k`, or `nil` if there
  is none. `k` needn't still be in the table.
- **Cost:** each call scans every key, at one instruction per key, so a
  loop written with `next` costs O(n²) and the budget sees all of it.
  `pairs` is the cheap way to iterate. `next(t) == nil` stays the
  idiomatic emptiness test.

### What stays

- `ipairs`, `#`, `rawget`, `rawset`, `table.*` and `json.encode`, which
  already sorts object keys, don't change.
- `lua-5.5` to `lua-5.5-v4` don't change; they have no `pairs` or `next`.
- v5 hasn't been released, so nothing committed against it sees the stock
  order.

## Consequences

- **Iteration is the same on every evaluation and every platform,** and it
  survives an upgrade of Lua. It also corrects ADR-0007's consequence about
  `pairs`: the order is no longer Lua's internal order.
- **A table keyed by tables or functions can't be iterated.** It can still
  be indexed. A script that needs both keeps a parallel array of its keys.
- **`pairs` costs a sort per loop,** O(n log n) in C, charged at one
  instruction per key. Tables are bounded by the memory limit.
- **`next`-based loops are quadratic,** and the budget charges them as
  such.
- **ADR-0007's other remaining nondeterminism is unchanged:** fractional
  `^`. Two more found while implementing it, NaN's text and native sizes in
  `string.pack`, are recorded in the implementation's PR.

## References

- [ADR-0007](0007-lua-v5-standard-library-and-json.md), which opens `pairs` and `next`
- Lua 5.5 `ltable.c`: `hashpointer`, `mainpositionTV`
- The implementation: `src/lua/sandbox.cpp`
