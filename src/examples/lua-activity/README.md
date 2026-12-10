# lua-activity

A Lua activity over two toy capabilities, as
[ADR-0030 §4](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0030-capabilities-and-grants-on-the-run.md)
asks for, retried call by call as
[ADR-0031](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0031-lua-activities-over-capabilities.md)
decides. A photo app labels a photo with the names of its albums: the step
is Lua, and it touches the world only through a fake clock and a key-value
lookup. Nothing here is about AI: media-vault could write its import steps
this way.

```sh
build/debug/bin/lua-activity               # kv.get fails once; the retry reuses what finished
build/debug/bin/lua-activity p1 42,7 steady
build/debug/bin/lua-activity p1 42,5       # error: not_found
```

The first prints the effect log of both attempts, then the result:

```text
effect log:
  #0 clock.now finished
  #1 kv.get finished
  #2 kv.get failed
  #0 clock.now memoized
  #1 kv.get memoized
  #2 kv.get finished
  #3 clock.now finished
result: {"finished_ms":2000,"label":"Holidays, Beach","photo":"p1","started_ms":1000}
```

| File | What it is |
|---|---|
| [label.lua](label.lua) | `example.label@1`, the Lua activity, on `lua-5.5-activity-v1` |
| [format.lua](format.lua) | A module the activity requires |
| [photos.lua](photos.lua) | The workflow, on `lua-5.5-v7`, which calls the activity with a retry policy |
| [toys.cppm](toys.cppm) / [toys.cpp](toys.cpp) | `clock.now` and `kv.get`, the activity's registration, and the run's grants |
| [main.cpp](main.cpp) | Labels one photo and prints the effect log |
| [toys.t.cpp](toys.t.cpp) | Labelled; retried and reused; not found |

## What to notice

- **The host registers Lua, not C++.** `register_lua_activity` takes the
  activity's source and its modules. Its contract's effect is `idempotent`:
  the engine retries it under the workflow's policy, because each call is
  made safe on its own.
- **The run's grants bound what it reaches.** The run may call `clock.now`,
  and `kv.get` only for keys under `album:`. A call outside the grant fails
  before the capability is reached.
- **A retry starts from the top and reuses what finished.** The second
  `kv.get` fails with `busy`, retryable, and the activity doesn't catch it,
  so the attempt fails and the workflow retries it. The retry reuses the
  first attempt's clock reading and first lookup (recorded `memoized`), runs
  the failed lookup again, and calls the clock afresh where the code says
  `fresh = true`. `started_ms` is the first attempt's time, `finished_ms` the
  second's.
- **Every attempt stays in the log,** with the reused calls pointing at the
  calls they reuse, so what a retry cost is visible.
