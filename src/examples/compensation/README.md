# compensation

Shape S8 (compensation) in [use cases](../../../docs/use-cases.md): a
booking holds an item, takes payment, and gives the hold back when payment
is declined. It's the shape of media-vault's `GalleryIngestion`, which
records a refresh failure before it rethrows.

```sh
build/debug/bin/compensation ok         # run: {"hold":"hold-room-12","status":"booked"}      holds left: hold-room-12
build/debug/bin/compensation declined   # run: {"reason":"card declined","status":"declined"} holds left:
build/debug/bin/compensation broken     # run: {"code":"payment_unavailable",...}               holds left: hold-room-12
```

| File | What it is |
|---|---|
| [book.lua](book.lua) | The workflow, on `lua-5.5-v5` |
| [book_v7.lua](book_v7.lua) | The same workflow on `lua-5.5-v7`, which compensates a failed payment too |
| [booking.cppm](booking.cppm) / [booking.cpp](booking.cpp) | An in-memory inventory and `example.hold@1`, `example.charge@1`, `example.release@1` |
| [main.cpp](main.cpp) | Books one item with the card you name |
| [booking.t.cpp](booking.t.cpp) | Booked, declined and released, and the failure case on both versions |

## What to notice

- **An expected failure is a result.** A declined card isn't an error in
  the payment activity; it returns `{"ok": false, "reason": ...}` and the
  script branches on it and runs the compensating `release`.
- **An activity failure stops the workflow.** When `example.charge@1`
  itself fails (`broken`), the run fails with the activity's error, and the
  `release` never runs: on `lua-5.5-v5` a script can't catch an activity
  failure, not even with `pcall`. The hold stays, and the test says so.
- **On `lua-5.5-v7` a failure is a value.** [book_v7.lua](book_v7.lua) charges
  with `workflow.try_activity`, which returns `nil` and the error when the
  charge fails. The script releases the hold and ends the run with
  `workflow.fail` and its own reason, which names the cause
  ([ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0020-call-options-and-failures-as-values.md)).
  The engine's limits, such as an exhausted budget, still end the run.
- **Effect classes say what a repeat would do.** Holding and releasing are
  `idempotent`; charging is `at_most_once`, so the engine won't repeat a
  charge it can't account for after a crash.
