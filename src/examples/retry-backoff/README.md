# retry-backoff

Shape S15 (retries with backoff) in [use cases](../../../docs/use-cases.md),
with the call options of
[ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0020-call-options-and-failures-as-values.md):
a sync job fetches a source from a flaky service, retrying it with
exponential backoff, then mirrors it within a deadline. This is the policy
media-vault uses for transient failures.

```sh
build/debug/bin/retry-backoff photos 2        # fetch attempts: 3   result: {"attempts":3,"bytes":600,"mirrored":true}
build/debug/bin/retry-backoff missing 0       # fetch attempts: 1   error: {"cause":"not_found","code":"fetch_failed"}
build/debug/bin/retry-backoff photos 9        # fetch attempts: 4   error: {"cause":"unavailable","code":"fetch_failed"}
build/debug/bin/retry-backoff photos 0 slow   # result: {...,"mirror_error":"activity_timed_out","mirrored":false}
```

| File | What it is |
|---|---|
| [sync.lua](sync.lua) | The workflow, on `lua-5.5-v7` |
| [mirror.cppm](mirror.cppm) / [mirror.cpp](mirror.cpp) | `example.fetch@1`, whose first attempts fail, and `example.mirror@1`, which can be slow |
| [main.cpp](main.cpp) | Syncs one source |
| [mirror.t.cpp](mirror.t.cpp) | Retried until it answers; not retried; out of attempts; cut off by its timeout |

## What to notice

- **The handler classifies, the call decides.** `example.fetch@1` marks
  every failure `"retryable": true`. The call's `retry` options say how
  often to try (`max_attempts = 4`) and how fast: 50 ms, then 100 ms, then
  200 ms, capped at `max_ms`, each drawn with jitter. A handler that marks
  nothing retryable is never retried, whatever the call asks.
- **Some failures aren't worth retrying.** `non_retryable = { "not_found" }`
  stops at the first attempt for a missing source, even though the handler
  called it retryable.
- **Running out is a value.** After four failed attempts,
  `workflow.try_activity` returns `nil` and the last error, and the script
  fails the run with its own reason through `workflow.fail`.
- **A deadline covers the whole step.** `timeout_ms = 1000` on the mirror
  fails it for good once a second has passed, retries included. The handler
  is told to stop through its cancellation token, and anything it returns
  later is discarded. `attempt_timeout_ms` would limit each attempt instead
  and leave the retries to the policy.
- **Options are part of the command.** They're frozen with the call in
  `retry_policy_json`, and replay compares them, so changing them in a
  script is a change to what the run means. A call without options keeps
  the old rule, where only the handler's `retry_after_` asks for a retry.
