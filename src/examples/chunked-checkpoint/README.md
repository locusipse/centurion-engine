# chunked-checkpoint

Long work over many items, done by one activity that records a checkpoint
after each chunk. If the process dies, the next process recovers the run and
a new attempt picks up after the last checkpoint instead of starting over.
This is shape S5 in [docs/use-cases.md](../../../docs/use-cases.md), the one
a media library's face scans and thumbnail warm-ups need.

```sh
make build
EXAMPLE_CRASH_AT=after-chunk-2 build/debug/bin/chunked-checkpoint cc.db work.log   # exits 75
build/debug/bin/chunked-checkpoint cc.db work.log    # {"chunks":5,"resumed_after":2}
cat work.log
# chunk 1 attempt 1
# chunk 2 attempt 1
# chunk 3 attempt 2
# chunk 4 attempt 2
# chunk 5 attempt 2
```

## Why one activity, not one per item

A script that loops over items calling an activity for each would record
every item in the run's history. Every evaluation replays that history, so
the cost grows with the square of the items, and a run admits at most 65,536
activity attempts. Instead, [main.lua](bundles/process/main.lua) calls one
activity, and the loop lives in C++.

## How it resumes

[chunks.cpp](chunks.cpp), in the order the activity does it:

1. Open a database connection of its own. While the scheduler runs, its
   repositories belong to its thread, and the activity runs on another.
2. `extension::load_evidence` reads every record earlier attempts of this
   activity published, and the activity takes the highest checkpointed chunk.
3. `publish_intent` declares the work this attempt is about to do. The engine
   accepts checkpoints only after an intent, and only while the attempt still
   holds its lease, so an attempt that lost its lease can't publish over the
   one that replaced it.
4. After each chunk, `publish_checkpoint` records `{"done": n}`.

The activity is `idempotent`, because redoing a chunk is harmless. That's
what lets recovery return it to pending once the dead attempt's lease
expires (1 s here). An `at_most_once` or `reconcilable` activity would be
parked instead; see [at-most-once](../at-most-once/README.md).

The run is started with a fixed request key, so the second process finds the
run the first one started rather than starting another.

## The crash

`support::crash_point("after-chunk-2")` ends the process with `_Exit` when
`EXAMPLE_CRASH_AT` names it: nothing unwinds, nothing is flushed, and only
what was committed survives, as with `kill -9`. The test,
[chunks.t.cpp](chunks.t.cpp), runs the binary as two processes this way.
