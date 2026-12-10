# paced-steps

Shape S10 (durable timers) in [use cases](../../../docs/use-cases.md), with
the sleeps of [ADR-0021](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0021-durable-timers.md): a
startup job runs its steps one gap apart, as media-vault spaces its startup
maintenance, then publishes at a fixed time after it began.

```sh
build/debug/bin/paced-steps              # steps about 1 s apart; publishes 3 s after the start
build/debug/bin/paced-steps 200 0        # steps 200 ms apart; publishes at once
```

| File | What it is |
|---|---|
| [startup.lua](startup.lua) | The workflow, on `lua-5.5-v8` |
| [steps.cppm](steps.cppm) / [steps.cpp](steps.cpp) | `example.step@1`, which records when each step ran |
| [main.cpp](main.cpp) | Runs three steps and prints when each ran |
| [steps.t.cpp](steps.t.cpp) | Steps a gap apart; publication on time; replay from the recorded times |

## What to notice

- **A sleep holds nothing.** Between steps the run is `waiting_timer`: no
  worker, no lease, no activity slot and no attempt. A scheduler pass fires
  the timer when it is due, and a process that was down fires it when it
  next runs.
- **A zero sleep is a clock.** `workflow.sleep("start", 0)` returns the time
  its timer fired, in epoch milliseconds. The script can compute with it,
  here a publication time, and replay returns the same value, so the
  decision never changes.
- **An absolute time can already be past.** `sleep_until` with a time that
  has gone by fires at the next pass, so `publish_after_ms = 0` publishes
  at once.
- **Times are part of the command.** Replay compares each sleep's key,
  kind and requested time, so a script that changes a gap diverges from the
  runs it already recorded.
- **Long sleeps meet the run deadline.** A run's deadline (30 minutes by
  default) is checked when it claims an activity, so a run that sleeps past
  it fails at its next step. Raise the deadline in the run's budget to
  sleep for hours.
