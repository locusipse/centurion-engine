# Use cases: workflow shapes, hosting, and what the engine still needs

What the engine's consumers ask of it, classified into workflow **shapes**
and **hosting topologies**. Each shape and topology is marked supported,
partial or missing, and gets an example under [src/examples/](../src/examples/README.md).
This page decides which ADR to write next. It is a plan, not a contract:
each gap still needs its own ADR before it lands (see [CLAUDE.md](../CLAUDE.md)).

Surveyed on 2026-12-03 against engine master `d6565ae`; updated on
2026-12-05 against `a2639bc`.

## The consumers

| Consumer | Language | What it runs today | What moving to the engine means |
|---|---|---|---|
| [impulsor](https://github.com/locumipsum/impulsor) | C++ | Lua scenarios on the engine: live chats with coding agents, long waits, an at-most-once `send` | Already a consumer |
| Centurion | C++ | Harness substrate: agent loops as Lua workflows, with model calls and tools as native activities. Today it still runs the original engine in its own tree | Consumes the engine; agent loops press on replay cost, run length, progress, fork, rate limits and attachments ([candidates](#candidates-from-agent-loops)) |
| media-vault | Swift (macOS app + CLIs) | Its own durable workflow engine over GRDB/SQLite: `LibraryScan`, `SourceScan`, `GalleryIngestion`, `ThumbnailWarmup`, `FaceScan`, `MetadataImport`, `MetadataExport`, `HistoryRetention`, with leases, checkpoints, dedup keys, capacity lanes, and several equal executor processes per workspace | Replace that engine with Lua workflows whose activities call its existing capability clients (scanning, ingestion, thumbnail rendering, face analysis, metadata transfer). It has no AI in it, so it tests the engine boundary |

Centurion's direction is in its [direction notes](https://github.com/locumipsum/centurion/blob/main/docs/direction.md); rows
below that name Centurion's older pipeline (`tech-spec.md`, `roadmap.md` at
`b98cb4aa`) predate it.
media-vault's come from `src/MediaVaultWorkflows/` and its
`docs/tech_spec.md` "Durable Workflows".

## Workflow shapes

Status: **yes**, works today on `lua-5.5-v5`; **partial**, works with a
pattern or a limit (stated); **no**, needs an engine change.

| # | Shape | Who needs it | Status | Notes |
|---|---|---|---|---|
| S1 | **Single step**: one activity, then complete | Centurion `agent.run`; media-vault `MetadataImport`, `MetadataExport` | yes | [hello-activity](../src/examples/hello-activity/README.md) |
| S2 | **Sequential pipeline**: each step's result feeds the next | Centurion `interactive.chat.turn`; media-vault `SourceScan`, `GalleryIngestion` | yes | |
| S3 | **Branching** on a step's result | media-vault `SourceScan` (reachable? authoritative? any galleries?); Centurion reviewer verdict routing | yes | Plain Lua over decoded results. [branch-and-loop](../src/examples/branch-and-loop/README.md) |
| S4 | **Bounded loop**: repeat until a condition or a cap | Centurion request-changes loop (capped); media-vault `HistoryRetention` (delete pages until none left) | yes | Within the run's attempt budget. [branch-and-loop](../src/examples/branch-and-loop/README.md) |
| S5 | **Long per-item loop** over thousands of items, resumable from where it stopped | media-vault `FaceScan`, `ThumbnailWarmup`; planned `ai_transcription` (hours to days) | partial | One activity per item doesn't scale: a run tree admits at most 1,048,576 attempts (16 by default), and every evaluation replays the whole history, so cost grows with the square of the items. Pattern: one long activity per phase, or per chunk, that checkpoints through `evidence_publisher::publish_checkpoint` and resumes from its last checkpoint. Proven by [chunked-checkpoint](../src/examples/chunked-checkpoint/README.md): with an `idempotent` (or `pure`) effect, a process killed mid-phase leaves the attempt to expire, recovery returns the activity to pending, and the next attempt resumes after the last checkpoint. A `reconcilable` or `at_most_once` phase would park instead (see S16). Missing for unbounded work: history rollover (`continue_as_new`) |
| S6 | **Fan-out / fan-in** to child workflows: wait for all, bounded concurrency, `fail_fast` or `collect_all` | media-vault `LibraryScan` (one child per source), `SourceScan` (one per gallery, thousands); Centurion coder waves | yes | `workflow.children` and `workflow.child` on `lua-5.5-v6` ([ADR-0015](adr/0015-child-workflows-and-fan-out.md)): a group of owned child runs, bounded concurrency, `collect_all` failures as values, `fail_fast` cancelling the rest. At most 10,000 children a group and a child ceiling of 64 a tree (not yet configurable). [fan-out](../src/examples/fan-out/README.md). Fan-out in agent loops (parallel tool calls, subagents) maps to child runs; the open item is the fixed tree child ceiling of 64 (see the gaps) |
| S7 | **Start and forget**: a workflow starts another and doesn't wait | media-vault `GalleryIngestion` → `ThumbnailWarmup`; source added → first scan → `FaceScan` | yes | `workflow.start` on `lua-5.5-v6` starts a detached root, recorded in the parent's history ([fan-out](../src/examples/fan-out/README.md)). Before v6, the pattern is a consumer activity that calls `start_bundle_run` with a request key derived from the run and step ([start-and-forget](../src/examples/start-and-forget/README.md)) |
| S8 | **Compensation**: clean up when a step fails | media-vault `GalleryIngestion` (`recordRefreshFailure`, then rethrow); Centurion abort keeps evidence | yes | `workflow.try_activity` returns a failed step as `nil, error`, and `workflow.fail` ends the run with a structured reason, on `lua-5.5-v7` ([ADR-0020](adr/0020-call-options-and-failures-as-values.md)). Before v7, the pattern is an activity that reports an expected failure as a result. [compensation](../src/examples/compensation/README.md) |
| S9 | **Human in the loop**: ask, wait, continue with the answer | Centurion open-question escalation | yes | `workflow.interact` (question, approval, choice, expiry) is built. Answering is through `interaction_repository`, from any connection to the database, or `centurion-workflow interaction list` and `interaction answer` ([CLI](cli.md)); [human-approval](../src/examples/human-approval/README.md) answers from a second runtime while the host's scheduler runs, and only the run's owner can list or answer its questions. The daemon answers over its socket too (`interaction.answer`, [protocol](protocol.md)) |
| S10 | **Durable timer**: sleep, or wait until a time | Centurion `timer.sleep`; media-vault startup steps 1 s apart, debounced publication | yes | `workflow.sleep` and `workflow.sleep_until` on `lua-5.5-v8` ([ADR-0021](adr/0021-durable-timers.md)): the run waits as `waiting_timer` with no worker or lease, and each sleep returns its recorded fire time. A sleep past the run deadline fails the run at its next activity. [paced-steps](../src/examples/paced-steps/README.md) |
| S11 | **Schedules and triggers**: cron, interval, once; missed-run, overlap and coalescing policy | Centurion phase 10; media-vault startup maintenance and refresh coalescing (no cron today) | no | Host-side. A consumer can schedule starts itself with request keys; a shared daemon should own it |
| S12 | **Signals**: an outside event delivered to a running run | Centurion webhooks and Planar triggers; media-vault "rerun once more" for the face scan | yes | `workflow.receive` on `lua-5.5-v9` ([ADR-0022](adr/0022-signals.md)): signals queue in a per-run inbox outside history, in one order per run; a receive takes the oldest of its name, with an optional timeout, and the run waits as `waiting_signal` with no worker or lease. Sends go through `runtime::signal` or `run signal`, authorized by the run's owners and idempotent by key. [debounced-rescan](../src/examples/debounced-rescan/README.md) |
| S13 | **Dedup and one-at-a-time per resource**: a second request joins the active run; at most one run per source, gallery or workspace | media-vault dedup keys and concurrency keys on every workflow | partial | `request_key` makes a start idempotent for one principal and key, but there is no "join the active run for this resource" and no cross-run mutual exclusion |
| S14 | **Capacity lanes**: at most N concurrent attempts of a kind | media-vault lanes (gallery enumeration 2, thumbnails 2, analysis 1, metadata 1); Centurion supervisor limits | yes | `activity_descriptor::max_concurrent_attempts_` per contract, `run_budget::activity_concurrency_` per run, and `scheduler::daemon_policy` limits (4 activities at once by default, shared by every type); see [capacity-lanes](../src/examples/capacity-lanes/README.md). Every limit queues: a claim waits for a free slot of its type ([ADR-0017](adr/0017-claim-only-what-a-lane-can-take.md)), so a job behind a full lane waits pending instead of being refused and retried. Missing: priorities and a slot reserved for foreground work |
| S15 | **Retries with backoff**, by error class | media-vault (transient only, `min(60, 2^n)` s with jitter); Centurion activity retry policy | yes | Options on `workflow.activity` on `lua-5.5-v7`: `max_attempts`, exponential backoff with a cap and jitter, `non_retryable` codes, and timeouts per attempt and per step ([ADR-0020](adr/0020-call-options-and-failures-as-values.md)). The handler marks a failure retryable; the call decides how often and how fast. [retry-backoff](../src/examples/retry-backoff/README.md) |
| S16 | **Effects that must not repeat**: at most once, or reconciled from evidence | impulsor `send`; Centurion effect classes | yes | Effect classes, intent and outcome evidence, reconciliation; see [at-most-once](../src/examples/at-most-once/README.md). A crash after terminal evidence is accepted without repeating the effect; a crash before the intent is retried when the handler declares that it publishes its intent first ([ADR-0019](adr/0019-intent-gates-dispatch.md)); any other crash parks the activity in `reconciliation_required`, and the run waits. Missing: settling an ambiguous effect from outside evidence (gap G9) |
| S17 | **Long-running activity** with heartbeats | impulsor waits up to an hour; media-vault leases (30 s lease, 10 s heartbeat) | yes | Leases and heartbeats; see [long-activity](../src/examples/long-activity/README.md). The heartbeat interval must be shorter than the lease, or the runtime won't open, so a lease is lost only when its process stops. A run's deadline is capped at 24 h, which multi-day work (`ai_transcription`) exceeds |
| S18 | **Run control**: pause, resume, cancel, restart; change priority | Both | partial | Pause, resume and cancel are durable, from any process that opens the database as the run's owner; see [run-control](../src/examples/run-control/README.md): a pause lets the step in flight finish, a cancel interrupts it. A control carries the run's last event sequence, so against a moving run it can be refused as a conflict and must be retried; `centurion-workflow run pause|resume|cancel` retries on its own unless given a `--key`. Missing: priority, and media-vault's restart-from-beginning (a new run serves) |
| S19 | **Progress and change notifications** to callers | media-vault (progress at most every 0.25 s, change notices, `attach` streams); Centurion `WatchRun` | partial | History is readable and ordered by sequence, so a caller can follow it by polling. Missing: activity progress reports, and a push subscription for an embedding or remote caller |
| S20 | **Large data by reference** | Both: paths, IDs and artifacts, never blobs | yes | Inputs, results and evidence are bounded per run (1 MiB each by default, up to 1 GiB) |
| S21 | **Versioning**: running runs keep their code while new runs use new code | Both | yes | Frozen source and engine version per run; bundles versioned by name |

## Hosting topologies

| # | Topology | Who | Status | Notes |
|---|---|---|---|---|
| H1 | **Embedded, run to completion** (`run_until_settled`) | impulsor, the CLI's `--wait` | yes | [hello-activity](../src/examples/hello-activity/README.md) |
| H2 | **Embedded, long-lived** (`start()` until `stop()`) | an app process | partial | While the scheduler's thread runs, no other thread may use the runtime: a `start_bundle_run` from another thread collides with the scheduler's transaction (`cannot start a transaction within a transaction`) and stops the scheduler, which the runtime logs at `error`. Start runs before `start()`, through another connection, or with `runtime::post`, which runs the start on the scheduler's thread between passes (ADR-0014); followers subscribe to the run notifier. And a run-to-completion wait (`run_until_settled` on a stopped runtime) stops the scheduler when its run settles, interrupting other runs' in-flight activities; their leases are released, so the next scheduler retries them at once. An evaluation the stop interrupts is handed back too: its run is suspended, and resumed if `auto_resume` is set ([ADR-0016](adr/0016-stop-returns-interrupted-evaluations.md)), so a later wait or `start()` re-evaluates it. See [start-and-forget](../src/examples/start-and-forget/README.md) |
| H3 | **Shared daemon, several callers** | Centurion's `centuriond` (being rebuilt on the engine's daemon, Centurion [ADR-0058](https://github.com/locumipsum/centurion/blob/main/docs/adr/0058-centurion-consumes-centurion-engine.md)); proposed for media-vault | partial | See below |
| H4 | **Several equal executors over one database** | media-vault today (app, `mediavault run`, `mediavault worker`) | no | Run evaluation has one owner, in-process. Under the engine, media-vault would move to H3: one engine process per workspace, with the app and CLIs as callers |
| H5 | **A caller in another language** | media-vault (Swift) | supported | The daemon serves callers and remote activity workers over its socket. [swift-caller](../src/examples/swift-caller/README.md) is a Swift caller and worker with no engine code linked; [remote-worker](../src/examples/remote-worker/README.md) is the C++ worker. media-vault itself hasn't adopted it. See below |

### The shared daemon (H3)

Tried on 2026-12-03: one `centurion-workflow serve` process, and three other
processes each starting five script runs against the same database without
`--wait`. The daemon noticed the other processes' writes through its 1 s
fallback scan and completed every run it was given, with no transport at
all: the database is the queue. Two findings:

- **Concurrent starts of the same script raced** (bug, fixed). Two of the
  fifteen `script run` calls failed with `insert workflow definition: UNIQUE
  constraint failed: workflow_definitions.name, workflow_definitions.version`:
  installing the generated definition checked and then inserted, and two
  processes both checked first. A script start now finds or adds its
  definition inside the run's write transaction, and the same trial
  completes all fifteen.
- **Callers weren't isolated by principal**: each principal's `run list
  --all` showed every caller's runs. Since 2026-12-05, `run list` shows
  only the runs the principal owns
  ([ADR-0014](adr/0014-shared-engine-daemon.md#principals-and-isolation)).

[shared-daemon](../src/examples/shared-daemon/README.md) turns the trial
into tests: a consumer's daemon serves its own activity, and callers start,
inspect and cancel runs with the stock `centurion-workflow` binary as
`alice` and `bob`. A run's owner can cancel it from another process and
anyone else is refused, and runs started while the daemon is down run when
it comes back.

So a shared database already gives H3 for callers that can open it. What a
real daemon still needs, in Centurion's terms, is what
[ADR-0014](adr/0014-shared-engine-daemon.md) builds. As of 2026-12-05 the
daemon lock, the socket, principals, following (push) and the mutations
(starts, control, answers) are built, `centurion-workflow` starts runs
through a daemon when one serves the file (client mode), and the
shared-daemon example starts and follows runs over the socket. Remote
activity workers (phase 3) are served by `serve --remote-contracts`
([protocol](protocol.md#remote-workers)), and `centurion.engine.client`
has a worker API, shown by the
[remote-worker](../src/examples/remote-worker/README.md) example, and
[swift-caller](../src/examples/swift-caller/README.md) does both roles in
Swift. The needs were:

- a **transport** for callers that shouldn't open the database (other
  languages, other users, other machines): start, get, list, follow
  history, answer interactions, pause/resume/cancel;
- **principals** from the transport (a socket's peer, a certificate), with
  runs visible only to their owner;
- **push** instead of 1 s polling, for followers and for writes from other
  processes;
- **idempotent mutations** on `(principal, request_key)`, which run starts
  already have.

Centurion's daemon is the reference: `RunService` (start, get, list,
`WatchRun` with a cursor, pause, resume, cancel), `InteractionService`, a
durable request ledger, and per-transport principals.

### A Swift caller (H5)

The engine is C++26 named modules with `import std`, which Swift's C++
interop can't import. Three ways in:

1. **Through the daemon (H3).** The app and the CLIs talk to one engine
   process per workspace over a Unix socket. It fits media-vault's model of
   several processes per workspace, keeps the engine's single owner, and
   needs no Swift-to-C++ binding. Activities that need Swift code (Core ML,
   AVFoundation, GRDB) run in a Swift **activity worker** that claims work
   from the daemon, so the daemon needs a remote-activity protocol too.
2. **A C ABI** (`centurion_engine_c`) over the runtime, wrapped in a Swift
   package. In-process, but the activity handlers cross the boundary as C
   callbacks, and the app would own the engine, which reintroduces H4's
   problem for the CLIs.
3. **Activities in C++, workflows in Lua, Swift only as a caller.** Not an
   option for media-vault, whose effects live in Swift.

Recommendation: option 1, with remote activity workers. It is the same
daemon Centurion needs, so both consumers drive one design. As of 2026-12-05
option 1 is built: [swift-caller](../src/examples/swift-caller/README.md) is a
Swift caller and a Swift activity worker over the socket.

## Gaps, in the order the consumers need them

| Gap | Shapes | Consumers | Change |
|---|---|---|---|
| Configurable child ceiling | S6 | media-vault | `child_ceiling` in the run budget and its profile, with ADR-0012's provenance; the default of 64 is fixed until then. Child workflows themselves (G3) are built: [ADR-0015](adr/0015-child-workflows-and-fan-out.md) |
| Daemon transport, principals and push | H3, H5, S19 | both | A transport module and a `serve` that speaks it; [ADR-0014](adr/0014-shared-engine-daemon.md) (accepted) |
| Remote activity workers | H5 | media-vault | Claim, heartbeat and complete over the transport; [ADR-0014](adr/0014-shared-engine-daemon.md), [ADR-0028](adr/0028-remote-workers-through-proxy-handlers.md) (accepted). Built (2026-12-05): the daemon side, and the C++ worker API in `centurion.engine.client` |
| Dedup and per-resource exclusion | S13 | media-vault | A start that joins the active run for its dedup key, and an exclusive key that holds a run in `pending` until the run holding it ends; [ADR-0023](adr/0023-deduplicated-starts-and-exclusive-keys.md) (accepted, not built) |
| History rollover (`continue_as_new`) and a longer run deadline | S5, S17 | media-vault, Centurion | ADR |
| Schedules and triggers | S11 | Centurion, media-vault | In the daemon; ADR |
| Activity progress and priorities | S14, S18, S19 | media-vault | ADR |
| Answering interactions over the transport | S9 | Centurion | Built: `interaction.list` and `interaction.answer` ([protocol](protocol.md)) |
| Settling ambiguous effects from outside evidence (G9) | S16 | impulsor | ADR (already recorded in the [extraction plan](extraction-plan.md)) |

## Candidates from agent loops

What Centurion's agent loops will press on ([direction](https://github.com/locumipsum/centurion/blob/main/docs/direction.md)).
These are candidates, not decisions: each needs an ADR, and each must pass
the boundary test, so an application with no AI in it could use it.

| Candidate | Today | Shapes |
|---|---|---|
| Lua modules shared between workflows | Built (2026-12-06): `require` of bundle and host modules on `lua-5.5-v10`, frozen with the definition, [ADR-0029](adr/0029-lua-modules-frozen-with-the-run.md); see [Lua modules](cli.md#lua-modules). Centurion's Lua activities ([ADR-0031](adr/0031-lua-activities-over-capabilities.md)) and `_eval.lua` evals need it | S1–S19 (shared helpers) |
| Activities written in Lua | Every activity is a native handler, so a new step means C++ and a rebuild, and the engine sees nothing inside an activity. Built (2026-12-06): capabilities the host implements, with grants on the run ([ADR-0030](adr/0030-capabilities-and-grants-on-the-run.md); [capabilities and grants](cli.md#capabilities-and-grants)). Built (2026-12-06): the effect log of every capability call ([ADR-0032](adr/0032-the-effect-log.md); [the effect log](cli.md#the-effect-log)). Built (2026-12-06): Lua activities over them, retried call by call ([ADR-0031](adr/0031-lua-activities-over-capabilities.md); [Lua activities](cli.md#lua-activities); the [lua-activity example](../src/examples/lua-activity/README.md)). Built (2026-12-06): a child run names the grants it keeps on `lua-5.5-v11` ([ADR-0030 §2](adr/0030-capabilities-and-grants-on-the-run.md)). Not built: a remote worker serving Lua activities. Centurion's Claude and Codex calls need them | S1–S19 (steps over file, hash and process capabilities) |
| Cheaper evaluation of long runs | Every evaluation replays the whole history in a fresh Lua state, within 4 MiB and about 1M instructions (fixed defaults in `src/lua/lua.cppm`, not set through `runtime_options`). Options: history rollover, a snapshot, or a configurable evaluation budget | S4, S5 |
| Runs longer than 24 hours | The run deadline is capped at 24 hours | S17 |
| Live activity progress | `evidence_publisher::publish_checkpoint` records progress durably and callers can poll it; there is no push. [ADR-0014](adr/0014-shared-engine-daemon.md) defers progress on the follow stream to a later ADR | S19 |
| Fork a run from history | A new run that replays another run's history up to sequence N, then diverges. Replay fails closed on divergence today | S21 |
| A generic keyed rate limiter | Capacity lanes limit concurrency, not rate ([ADR-0017](adr/0017-claim-only-what-a-lane-can-take.md)) | S14 |
| A content-addressed blob store for attachments (proposed) | Large data travels by reference only | S20 |

## Addendum: examples for every use case

Each shape and topology gets an example under `src/examples/`, built and
tested with everything else. An example lands with the feature it shows, so
"no" rows wait for their gap.

| Example | Shows | Needs |
|---|---|---|
| [hello-activity](../src/examples/hello-activity/README.md) | S1, S2, H1 | built |
| [branch-and-loop](../src/examples/branch-and-loop/README.md) | S3, S4: decide on results, loop until done with a cap | built |
| [chunked-checkpoint](../src/examples/chunked-checkpoint/README.md) | S5: one activity per phase that checkpoints and resumes after a crash (a killed process in the test) | built |
| [at-most-once](../src/examples/at-most-once/README.md) | S16: an `at_most_once` effect with intent and outcome evidence, and what recovery does after a crash at each point | built |
| [human-approval](../src/examples/human-approval/README.md) | S9: `workflow.interact`, answered by a second caller | built |
| [run-control](../src/examples/run-control/README.md) | S18: pause, resume and cancel from another caller | built |
| [long-activity](../src/examples/long-activity/README.md) | S17: a heartbeating activity that outlives its lease length | built |
| [capacity-lanes](../src/examples/capacity-lanes/README.md) | S14: per-contract and process-wide concurrency limits | built |
| [shared-daemon](../src/examples/shared-daemon/README.md) | H3: one daemon process, several caller processes over one database, each with its own principal; later, the same callers over the transport | built (database); later, the transport |
| [start-and-forget](../src/examples/start-and-forget/README.md) | S7: a child run started from an activity with a stable request key | built (pattern); `workflow.start` in [fan-out](../src/examples/fan-out/README.md) |
| [compensation](../src/examples/compensation/README.md) | S8: cleanup after a failed step, on v5 by a result and on v7 with `try_activity` | built |
| [retry-backoff](../src/examples/retry-backoff/README.md) | S15: retries with backoff, a non-retryable code and a deadline | built |
| [fan-out](../src/examples/fan-out/README.md) | S6, S7: a parent waiting on owned children with a concurrency bound, then a detached start | built |
| [paced-steps](../src/examples/paced-steps/README.md) | S10: steps a durable sleep apart, and publication at a time computed from the recorded start | built |
| [debounced-rescan](../src/examples/debounced-rescan/README.md) | S12: bursts of signals debounced by a quiet window into one scan each | built |
| `scheduled` | S11 | schedules |
| [remote-worker](../src/examples/remote-worker/README.md) | H5's shape in C++: a worker process serving a contract over the daemon's socket with only the client, resuming a lost attempt from its checkpoints | built |
| [swift-caller](../src/examples/swift-caller/README.md) | H5: a Swift package calling the daemon, with a Swift activity worker | built (tested where Swift is installed) |
| `media-scan` | media-vault's `LibraryScan` → `SourceScan` → `GalleryIngestion` → `ThumbnailWarmup` chain, with fake capabilities | G3, dedup |
| `review-loop` | A generate-then-review pipeline with fake activities: waves, gates, verdict routing, an open question | buildable: G3 and failures as values are built |
