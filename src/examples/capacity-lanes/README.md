# capacity-lanes

Many runs sharing activity types that may run only so many attempts at
once, like media-vault's lanes (gallery enumeration 2, thumbnails 2,
analysis 1). This is shape S14 in
[docs/use-cases.md](../../../docs/use-cases.md).

```sh
make build
build/debug/bin/capacity-lanes
# encode     limit 2  peak 2  done 12  last finished at 2456 ms
# thumbnail  limit 6  peak 6  done 12  last finished at 174 ms
# 24 runs completed in 2470 ms
```

Each run is one job, [job.lua](job.lua), calling one activity. Nothing in
the script limits anything.

## The limits

There are three, and every run shares them:

| Limit | Set by | Behaves like |
|---|---|---|
| Per activity type | `activity_descriptor::max_concurrent_attempts_` | a queue per type: a claim waits for a free slot of its type |
| Per process | `runtime_options::scheduling_.limits_.activities_` (default 4) | a queue: the scheduler claims only when a slot is free |
| Per run | `run_budget::activity_concurrency_` | matters once a run can wait on several activities (ADR-0015) |

The tests in [lanes.t.cpp](lanes.t.cpp) show each:

- each lane fills up to its limit and no further, across sixteen runs;
- a fast lane runs while a slow lane is full: thumbnails finish while the
  first one-second encode is still working;
- the process limit is shared: with four slots and two taken by encodes,
  thumbnails get two, not their six.

## A lane is a queue

A claim skips a type while this process already runs as many attempts of it
as its limit allows ([ADR-0017](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0017-claim-only-what-a-lane-can-take.md)).
The skipped activities stay pending, oldest first, and are claimed as slots
free up; other types are claimed meanwhile. Two tests pin it:

- eight 50 ms thumbnails in a lane of four finish in two rounds, well under
  a second;
- twenty 100 ms jobs in a lane of one all complete, each on its first
  attempt.

Before ADR-0017 the limit was checked only after the claim. An attempt over
it was refused and retried a second later, and every refusal used one of
the run's admitted attempts (16 by default), so long queues failed jobs.
The encode lane above took 5.5 s, not 2.5 s.
