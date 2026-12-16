# branch-and-loop

Shapes S3 (branching) and S4 (bounded loop) in [use cases](../../../docs/use-cases.md):
a draft-and-review loop that branches on each verdict and stops when the
reviewer approves or a round cap is reached. It's the shape of Centurion's
request-changes loop and of a retention job that deletes page after page.

```sh
build/debug/bin/branch-and-loop        # approves at round 2, cap 3
# {"rounds":2,"status":"approved","text":"release notes, draft 2 (tighten round 1)"}
build/debug/bin/branch-and-loop 9 2    # never approves, cap 2
# {"notes":"tighten round 2","rounds":2,"status":"gave_up"}
```

| File | What it is |
|---|---|
| [review.lua](review.lua) | The workflow |
| [review.cppm](review.cppm) / [review.cpp](review.cpp) | `example.draft@1` and `example.review@1` |
| [main.cpp](main.cpp) | Runs the workflow once over an in-memory database |
| [review.t.cpp](review.t.cpp) | Approval, the cap, and a consistent replay |

## What to notice

- **Control flow is plain Lua.** The script decodes each result and decides
  with `if` and `repeat ... until`. Nothing about branching needs the host.
- **Keys come from the loop.** `"draft-" .. round` is unique within the run
  and the same on every replay, which is all a key must be. A key taken from
  something that changes between evaluations (a counter outside the loop, a
  time) would make the replay diverge.
- **The cap matters.** Every activity is one attempt of the run's budget
  (16 by default, see `runtime::run_budget`). An uncapped loop fails with
  `resource_exhausted` when the budget runs out rather than looping forever.
  For long loops over thousands of items, see `chunked-checkpoint` in the
  [use cases](../../../docs/use-cases.md#addendum-examples-for-every-use-case).
- **Replay checks the decisions.** The test replays a three-round run and
  gets `consistent` with six recorded commands. Editing the script so it
  decides differently on the same results would report `diverged`.
