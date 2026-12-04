# run-control

A run of slow steps, paused, resumed and cancelled by another caller while
the host's scheduler works through it. This is shape S18 in
[docs/use-cases.md](../../../docs/use-cases.md).

```sh
make build
build/debug/bin/run-control rc.db
# paused  (steps done: 3)
# still paused a second later  (steps done: 3)
# resumed  (steps done: 3)
#   step 1 done
#   step 2 done
#   step 3 done
#   step 4 done
#   step 5 cancelled
# cancelled  (steps done: 4)
```

## What to notice

- [steps.lua](steps.lua) knows nothing about control. Pausing and cancelling
  are the engine's, recorded durably on the run, so they hold across
  restarts.
- **Pause** stops the engine admitting new work. The step in flight
  finishes (the binary pauses after two steps, and step 3 still completes),
  then the run sits in `paused` until it's resumed, and continues where it
  stopped.
- **Cancel** fences the run: the step in flight sees its cancellation token
  fire and stops at once (`step 5 cancelled`), and the run ends `cancelled`.
  The handler in [control.cpp](control.cpp) is a coroutine that waits on
  `context.cancellation_`; a handler that ignores it would run to the end,
  and its result would be discarded.
- **Who may control a run**: only its owner, the principal that started it.
  `support::control_run` acts as a principal through a runtime of the
  caller's own, as `centurion-workflow run pause|resume|cancel` does; the
  third test shows another principal refused.
- The controller watches the run's status through its own runtime
  (`wait_for`), not the host's.
- A control request carries the run's last event sequence, so the store can
  tell it was made against the run as it is. While the run moves, the
  scheduler may commit an event first, and the control is refused as a
  conflict; `support::control_run` reads the run again and retries, as any
  caller should (`centurion-workflow run pause|resume|cancel` does too).
- Writing this example found a bug, fixed in the same series: a run paused
  while an activity was scheduled but not yet claimed went back to
  `runnable` on resume and then failed. It now goes back to waiting on that
  activity.
