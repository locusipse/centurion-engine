# ADR 0032 — The effect log: every capability call, recorded beside the history

**Status** · Proposed (2026-12-06). Needs the owner's approval. Records the
calls of [ADR-0030](0030-capabilities-and-grants-on-the-run.md)'s
capabilities, and serves [ADR-0031](0031-lua-activities-over-capabilities.md)'s
retry rules.

## Context

The workflow history is the engine's source of truth for replay. Every event
in it is read on every evaluation, so it has to stay small, and nothing in it
may ever be pruned. An activity's entry in it is its input and result, so
what happened inside the activity is invisible.

Two things need more:

- **Seeing what an activity did.** A Lua activity (ADR-0031) may read files,
  run processes and assemble data before it returns. Without a record of each
  capability call, that work vanishes. For a consumer like Centurion it is the
  context that went into a model call; for media-vault, the files an ingest
  step read and the tool runs it made.
- **Retrying call by call.** ADR-0031 memoizes finished calls and stops on an
  unclear once call. Both need a durable record, written as each call starts
  and finishes.

The existing `activity_effect_records` (ADR-0019) is close, but serves
another purpose. Its rows are recovery evidence that a native handler
publishes when it chooses. Changed content is refused, and the rows count
against the run's byte budget. Its retention is the run's.

## Decision

### 1. A second stream, beside the history

A new table, `capability_calls`, holds one row per capability call, written
by the engine around every `capability.call`. No activity author has to log
anything.

| Column | Meaning |
|---|---|
| `run_id`, `activity_id`, `attempt_id` | Where the call was made |
| `position` | Its index in the attempt's call order, from 0 |
| `capability`, `capability_version`, `implementation` | What answered: the name, its contract version, and the host's label for the implementation (so a substitute never passes for the real one) |
| `rule` | `run_again`, `fresh` or `once`, as resolved for the call |
| `input_digest` | SHA-256 of the canonical input, which memoization matches on |
| `input_json`, `output_json` | The recorded forms (§3), or null when capture is off |
| `state` | `started`, `finished`, `failed` or `memoized` |
| `reuses` | For `memoized`, the row whose value was returned |
| `started_at`, `finished_at` | Timing, from the engine's clock |
| `failure_json` | For `failed`, the failure value |

- **A row is written `started` before the capability is called,** and moved
  to `finished` or `failed` after. A `started` row with no end is what
  ADR-0031 treats as unfinished; for a once call, it is the intent.
- **Replay never reads it.** It is not part of the workflow history, and
  nothing in an evaluation depends on it.
- **Every attempt is kept,** memoized calls included, so a run's cost
  includes its retries.

### 2. Reading it

- `centurion-workflow run effects <run> [--activity ID] [--json]` lists a
  run's calls in order, with their timing and recorded payloads.
- The protocol gains `run.effects`, under the same read authorization as
  `run.history`.
- **One timeline is the consumer's to draw.** Each row names its activity,
  whose scheduling event is in the history, so a viewer can weave the two
  streams together. The engine doesn't build that view.

### 3. What is recorded is what the capability returned for the record

- **Redaction happens at the capability boundary.** A capability returns the
  value for Lua and a separate form for the record (ADR-0030 §1). The engine
  writes only the record form, so a secret the capability redacted never
  reaches disk.
- **Capture is a per-run setting:** `full` (the default), or `metadata`,
  which keeps everything except `input_json` and `output_json`. A sensitive
  run turns payload capture down at its start.

### 4. It ages on its own terms

- **Retention is a per-run setting,** set at start: `keep` (the default), or
  a period after which payloads are dropped and the rows kept. A
  `centurion-workflow run effects prune` command applies it. A run archived as
  a benchmark keeps everything.
- **Pruning never endangers replay,** because replay doesn't read the log.
- **Pruning waits for the activity.** A call's payload is pruned only once its
  activity can no longer be retried (completed, failed or cancelled), because
  memoization reads it.
- **Without stored payloads, results stay in memory** (decided by the owner
  on 2026-12-06). With capture at `metadata`, the worker keeps finished
  calls' results in memory while the run is alive, so an ordinary retry still
  memoizes, and nothing sensitive is written to disk.
- **After a crash the memory is gone,** but the log still says which calls
  finished. On the next attempt, a finished call whose rule is run-again runs
  again. A finished once call with no stored result parks or fails, by the
  run's default or the call's override (ADR-0031 §3, rule 4). It is never run
  a second time blindly.

### 5. Size

The effect log has its own per-run byte ceiling, set in the run's budget
(ADR-0012), separate from the history's. A call whose record would exceed it
is recorded with capture `metadata`, and the row says so. The call itself
isn't refused.

### Not decided here

Storing large payloads by hash in an attachment store, with the row keeping
only the hash, is proposed by Centurion and not settled. The attachment store
itself is a proposed engine feature. This ADR stores payloads inline, and
leaves the column shape open to a hash reference later.

## Consequences

- For any run, every capability call's input, output and timing can be read,
  without growing the history replay depends on.
- Consumers get a record of what activities did, and a basis for metrics:
  calls, timings and failures per capability.
- A schema change: `capability_calls` and the run's capture and retention
  settings, with a reversible migration pair, docs/schema.md and the
  data-model diagrams.
- Disk use grows with payloads. Retention, capture and the size ceiling are
  the levers, and their defaults keep everything.

## Alternatives rejected

- **Record capability calls in the workflow history.** Replay reads every
  event on every evaluation, so the history would grow with every file read,
  and it could never be pruned.
- **Reuse `activity_effect_records`.** Its rows are recovery evidence with
  refuse-on-change semantics, counted against the run's byte budget and kept
  as long as the run. The effect log needs its own ageing, capture and
  ceiling.
- **Let activities log what they choose.** An author who forgets would leave
  a hole in the record, and memoization would have nothing to read.

## References

- [ADR-0012](0012-consumer-run-budgets.md) (budgets),
  [ADR-0019](0019-intent-gates-dispatch.md) (effect evidence),
  [ADR-0030](0030-capabilities-and-grants-on-the-run.md),
  [ADR-0031](0031-lua-activities-over-capabilities.md).
- `src/store/` (tables and migrations), `src/activity/` (the worker), the
  [protocol](../protocol.md) and [CLI](../cli.md).
- Centurion's direction:
  [The effect log](https://github.com/locumipsum/centurion/blob/main/docs/direction.md#the-effect-log).
