# start-and-forget

Shape S7 (start and forget) in [use cases](../../../docs/use-cases.md): an
`ingest` run starts a `warmup` run for the same gallery and completes
without waiting for it, as media-vault's `GalleryIngestion` enqueues a
`ThumbnailWarmup`.

```sh
build/debug/bin/start-and-forget sf.db
# ingest: {"gallery":"summer","images":3,"warmup_run":"01a2…"}
# warmup: {"gallery":"summer","warmed":3}
```

| File | What it is |
|---|---|
| [bundles/ingest](bundles/ingest/main.lua), [bundles/warmup](bundles/warmup/main.lua) | The two workflows, as bundles |
| [gallery.cppm](gallery.cppm) / [gallery.cpp](gallery.cpp) | `example.ingest@1`, `example.warm@1`, and `example.start_warmup@1`, which starts the warm-up run |
| [main.cpp](main.cpp) | Runs an ingest and then waits on the warm-up it started |
| [gallery.t.cpp](gallery.t.cpp) | Both runs complete; asking twice starts one warm-up |

## What to notice

- **Starting a run is an activity.** There is no host function to start
  another workflow yet (it's part of [ADR-0015](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md)'s
  proposal), so `example.start_warmup@1` calls `runtime::start_bundle_run`.
  It opens its own runtime over the same database, as another process
  would: an activity must not use its host's runtime while the scheduler
  runs on another thread (ADR-0013).
- **The request key makes it safe to repeat.** The key is
  `<parent run id>/warmup`, so a second start for the same parent returns the
  same run. That's why the activity can declare `idempotent`.
- **Keep one scheduler running for related runs.** `main` starts the ingest
  run, then `start()`s the scheduler and waits on both runs before
  `stop()`. Two things push it that way:
  - `run_until_settled` on a stopped runtime starts the scheduler and stops
    it as soon as *its* run settles. An activity of another run still in
    flight is interrupted and its lease released, so the next scheduler
    retries it at once, but its work so far is lost unless it checkpointed.
  - While the scheduler's thread runs, no other thread may use the runtime
    to start a run. Start runs before `start()`, or from an activity with
    its own connection, as here. A thread-safe start is part of
    [ADR-0014](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md)'s proposal.
