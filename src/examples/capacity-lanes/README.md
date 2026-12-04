# capacity-lanes

Many runs sharing activity types that may run only so many attempts at
once, like media-vault's lanes (gallery enumeration 2, thumbnails 2,
analysis 1). This is shape S14 in
[docs/use-cases.md](../../../docs/use-cases.md).

```sh
make build
build/debug/bin/capacity-lanes
# encode     limit 2  peak 2  done 12  last finished at 5486 ms
# thumbnail  limit 6  peak 6  done 12  last finished at 192 ms
# 24 runs completed in 5503 ms
```

Each run is one job, [job.lua](job.lua), calling one activity. Nothing in
the script limits anything.

## The limits

There are three, and every run shares them:

| Limit | Set by | Behaves like |
|---|---|---|
| Per activity type | `activity_descriptor::max_concurrent_attempts_` | a lane, but see below |
| Per process | `runtime_options::scheduling_.limits_.activities_` (default 4) | a queue: the scheduler claims only when a slot is free |
| Per run | `run_budget::activity_concurrency_` | matters once a run can wait on several activities (ADR-0015) |

The tests in [lanes.t.cpp](lanes.t.cpp) show each:

- each lane fills up to its limit and no further, across sixteen runs;
- a fast lane runs while a slow lane is full: thumbnails finish while the
  first one-second encode is still working;
- the process limit is shared: with four slots and two taken by encodes,
  thumbnails get two, not their six.

## A lane isn't a queue

The engine claims the oldest pending activity and checks its type's limit
only after the claim. An attempt claimed while its lane is full is refused
with `resource_exhausted` and retried a second later, even if the lane frees
up within milliseconds. Eight 50 ms thumbnails in a lane of four take over a
second, not 100 ms; a test pins that. Lanes still hold their limit,
but under load they add up to a second of latency per bounce. And every
bounce uses one of the run's admitted attempts (16 by default): 24 one-second
jobs in a lane of one complete only 15 runs. Claiming only what has a free
slot is [ADR-0017](../../../docs/adr/0017-claim-only-what-a-lane-can-take.md).
