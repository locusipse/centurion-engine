# long-activity

An activity that works for longer than its lease. The engine renews the
attempt's lease every heartbeat interval while the handler runs, so one
attempt keeps its claim however long it takes. This is shape S17 in
[docs/use-cases.md](../../../docs/use-cases.md): planar-impulsor waits up to
an hour for an agent's turn, and media-vault holds 30 s leases with 10 s
heartbeats.

```sh
make build
build/debug/bin/long-activity 3000    # {"attempt":1}  attempts: 1  (a 1 s lease, renewed every 250 ms)
```

## What to notice

- The handler in [work.cpp](work.cpp) is a coroutine. It waits with
  `co_await async::sleep_for(..., context.cancellation_)`, which gives the
  executor thread back while it waits and wakes early when the run is
  cancelled. Long work in a real consumer would do the same: await I/O, or
  run blocking work elsewhere and await it.
- Heartbeats are the engine's, not the handler's: `lease_duration_` and
  `heartbeat_interval_` in `runtime_options` are all it takes.
- The heartbeat interval must be shorter than the lease, or
  `runtime::open` refuses the options. So a lease is lost only when the
  process holding it stops; what happens then is shown by
  [chunked-checkpoint](../chunked-checkpoint/README.md) and
  [at-most-once](../at-most-once/README.md).
- A run's deadline is at most 24 hours, however the leases are renewed.
