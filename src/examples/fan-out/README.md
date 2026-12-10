# fan-out

Shapes S6 (fan-out and fan-in) and S7 (start and forget) in
[use cases](../../../docs/use-cases.md), with the host functions of
[ADR-0015](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0015-child-workflows-and-fan-out.md): a `scan`
run ingests a source's galleries as owned child runs, a few at a time, waits
until they have all settled, adds up what they found, and then starts a
detached `warmup` run it doesn't wait for. This is media-vault's
`SourceScan` → `GalleryIngestion` → `ThumbnailWarmup` chain, with no
activities.

```sh
build/debug/bin/fan-out fan-out.db
# scan: {"failed":"broken-roll","images":18,"skipped":0,"succeeded":3,"warmup_run":"01a2…"}
# warmup: {"thumbnails":18}
```

| File | What it is |
|---|---|
| [bundles/scan](bundles/scan/main.lua) | The parent: `workflow.children`, `workflow.child_result` and `workflow.start`, on `lua-5.5-v6` |
| [bundles/gallery](bundles/gallery/main.lua), [bundles/warmup](bundles/warmup/main.lua) | The child and the detached run, on `lua-5.5-v5` |
| [scan.cppm](scan.cppm) / [scan.cpp](scan.cpp) | Installs the bundles and starts a scan |
| [main.cpp](main.cpp) | Scans four galleries, one of them broken, two at a time |
| [scan.t.cpp](scan.t.cpp) | `collect_all` reports the broken gallery as a value; `fail_fast` stops at it and skips the rest |

## What to notice

- **A group is one durable command.** The scan's evaluation stops at
  `workflow.children` and the run waits in `waiting_children`. The
  scheduler, not Lua, starts the children, at most `concurrency` at once,
  and evaluates the parent again only once the group has resolved. Its
  history records the group, not each child.
- **Failures are values under `collect_all`.** The broken gallery fails its
  own run, and the scan sees it in `outcome.failures`. It completes with
  what the other galleries found. Under `fail_fast` the group resolves at the
  first failure: the engine cancels the children still running and skips
  the ones not started.
- **Results are read on demand.** The outcome holds counts and failures, not
  results. `workflow.child_result` reads one item's result, so a scan of
  thousands of galleries never holds them all at once.
- **Children are owned; a detached run isn't.** Each gallery run has the
  scan as its parent and root, shares its owners and budget, and is
  cancelled with it. The warm-up is a new root that only records which run
  started it, so cancelling the scan never reaches it.
- **Names resolve once.** `gallery` names the published bundle. It is
  resolved when the group is first recorded and frozen there, and the
  principal that owns the scan must be authorized for it. A replay never
  resolves it again.
