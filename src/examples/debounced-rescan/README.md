# debounced-rescan

Shape S12 (signals) in [use cases](../../../docs/use-cases.md), with the
receives of [ADR-0022](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0022-signals.md): a long-lived run
takes `photos.added` signals as they arrive, waits until they stop for a
quiet window, then runs one scan over the whole burst, as media-vault
reruns its face scan once more when new photos land.

```sh
build/debug/bin/debounced-rescan         # a 300 ms quiet window
build/debug/bin/debounced-rescan 50      # a 50 ms quiet window
```

| File | What it is |
|---|---|
| [rescan.lua](rescan.lua) | The workflow, on `lua-5.5-v9` |
| [rescan.cppm](rescan.cppm) / [rescan.cpp](rescan.cpp) | `example.scan@1`, which records each scan's photos, and `send_photos`, which sends one signal per photo |
| [main.cpp](main.cpp) | Starts the run, sends two bursts, and prints the scans |
| [rescan.t.cpp](rescan.t.cpp) | One scan per burst; a retried send scanned once; replay from the recorded receives |

## What to notice

- **Waiting holds nothing.** With no photo to take, the run is
  `waiting_signal`: no worker, no lease. `run_until_settled` reports it
  blocked, since only a send can move it.
- **A debounce is a receive with a timeout in a loop.** After a burst's
  first photo, each receive waits at most `quiet_ms`; the one that returns
  `nil` ends the burst.
- **Sends never touch history.** A signal lands in the run's inbox, in
  order, whatever the run is doing. A send to a run waiting on that name is
  taken in the send's own transaction (`delivered`); the rest queue for
  the receives that follow.
- **Sends are idempotent.** Each photo is sent under the key `photo-<n>`, so
  a webhook that retries one replays the first send instead of adding it
  again.
- **Replay reads what was received.** Each receive records its payload or
  its timeout in history, so replay reproduces the bursts exactly, however
  the signals were timed.
