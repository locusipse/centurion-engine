# Use cases: workflow shapes, hosting, and what the engine still needs

What the engine's consumers ask of it, classified into workflow **shapes**
and **hosting topologies**. Each shape and topology is marked supported,
partial or missing, and gets an example under [src/examples/](../src/examples/README.md).
This page decides which ADR to write next. It is a plan, not a contract:
each gap still needs its own ADR before it lands (see [CLAUDE.md](../CLAUDE.md)).

Surveyed on 2026-12-03, against engine master `d6565ae`.

## The consumers

| Consumer | Language | What it runs today | What moving to the engine means |
|---|---|---|---|
| [planar-impulsor](https://github.com/rdrsss/planar-impulsor) | C++ | Lua scenarios on the engine: live chats with coding agents, long waits, an at-most-once `send` | Already a consumer |
| Centurion (`centuriond`) | C++ | The original engine, in its own tree: one- and two-activity built-ins (`interactive.chat.turn`, `agent.run`) and host-installed bundles, served to the CLI, TUI and library clients over loopback TCP, Unix-socket gRPC and mutual-TLS gRPC | Replace its in-tree engine with this one; its planned coder/reviewer pipeline, multi-lane waves and triggers need shapes the engine doesn't have yet |
| media-vault | Swift (macOS app + CLIs) | Its own durable workflow engine over GRDB/SQLite: `LibraryScan`, `SourceScan`, `GalleryIngestion`, `ThumbnailWarmup`, `FaceScan`, `MetadataImport`, `MetadataExport`, `HistoryRetention`, with leases, checkpoints, dedup keys, capacity lanes, and several equal executor processes per workspace | Replace that engine with Lua workflows whose activities call its existing capability clients (scanning, ingestion, thumbnail rendering, face analysis, metadata transfer) |

Centurion's planned workflows come from its `tech-spec.md`, `roadmap.md`
(phases 6, 7 and 10) and `docs/workflow-engine.md` at `b98cb4aa`.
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
| S5 | **Long per-item loop** over thousands of items, resumable from where it stopped | media-vault `FaceScan`, `ThumbnailWarmup`; planned `ai_transcription` (hours to days) | partial | One activity per item doesn't scale: a run admits at most 65,536 attempts, and every evaluation replays the whole history, so cost grows with the square of the items. Pattern: one long activity per phase, or per chunk, that checkpoints through `evidence_publisher::publish_checkpoint` and resumes from its last checkpoint. Proven by [chunked-checkpoint](../src/examples/chunked-checkpoint/README.md): with an `idempotent` (or `pure`) effect, a process killed mid-phase leaves the attempt to expire, recovery returns the activity to pending, and the next attempt resumes after the last checkpoint. A `reconcilable` or `at_most_once` phase would park instead (see S16). Missing for unbounded work: history rollover (`continue_as_new`) |
| S6 | **Fan-out / fan-in** to child workflows: wait for all, bounded concurrency, `fail_fast` or `collect_all` | media-vault `LibraryScan` (one child per source), `SourceScan` (one per gallery, thousands); Centurion coder waves | no | Gap G3. Today a run has one outstanding command. Children need lineage, cancellation that propagates, and a parent that can settle succeeded while recording failed children |
| S7 | **Start and forget**: a workflow starts another and doesn't wait | media-vault `GalleryIngestion` → `ThumbnailWarmup`; source added → first scan → `FaceScan` | partial | Pattern: a consumer activity that calls `start_bundle_run` with a request key derived from the run and step, so a retry finds the same run. A host function would be simpler and visible in history. [start-and-forget](../src/examples/start-and-forget/README.md) |
| S8 | **Compensation**: clean up when a step fails | media-vault `GalleryIngestion` (`recordRefreshFailure`, then rethrow); Centurion abort keeps evidence | partial | An activity failure stops the evaluation; `pcall` can't catch it. Pattern: the activity reports an expected failure as a successful result (`{"ok":false,...}`) and the script branches. Missing: failures as values the script can inspect. [compensation](../src/examples/compensation/README.md) |
| S9 | **Human in the loop**: ask, wait, continue with the answer | Centurion open-question escalation | partial | `workflow.interact` (question, approval, choice, expiry) is built. Answering is through `interaction_repository`, from any connection to the database; [human-approval](../src/examples/human-approval/README.md) answers from a second runtime while the host's scheduler runs, and only the run's owner can list or answer its questions. `centurion-workflow` has no command for it, and Centurion's own transports can't answer for a bundle run |
| S10 | **Durable timer**: sleep, or wait until a time | Centurion `timer.sleep`; media-vault startup steps 1 s apart, debounced publication | no | Today only activity retries are timed. Pattern: compute a deadline in Lua and pass it to an activity that waits (planar-impulsor does this), which holds a lease the whole time |
| S11 | **Schedules and triggers**: cron, interval, once; missed-run, overlap and coalescing policy | Centurion phase 10; media-vault startup maintenance and refresh coalescing (no cron today) | no | Host-side. A consumer can schedule starts itself with request keys; a shared daemon should own it |
| S12 | **Signals**: an outside event delivered to a running run | Centurion webhooks and Planar triggers; media-vault "rerun once more" for the face scan | no | Needs ordered signals with stable IDs in history |
| S13 | **Dedup and one-at-a-time per resource**: a second request joins the active run; at most one run per source, gallery or workspace | media-vault dedup keys and concurrency keys on every workflow | partial | `request_key` makes a start idempotent for one principal and key, but there is no "join the active run for this resource" and no cross-run mutual exclusion |
| S14 | **Capacity lanes**: at most N concurrent attempts of a kind | media-vault lanes (gallery enumeration 2, thumbnails 2, analysis 1, metadata 1); Centurion supervisor limits | yes | `activity_descriptor::max_concurrent_attempts_` per contract, `run_budget::activity_concurrency_` per run, and `scheduler::daemon_policy` limits (4 activities at once by default, shared by every type); see [capacity-lanes](../src/examples/capacity-lanes/README.md). The process limit is a queue, but a per-contract limit is not: an attempt claimed while its type is full is refused with `resource_exhausted` and retried a second later, though a slot may free sooner, and every bounce uses one of the run's admitted attempts (16 by default), so a long wait fails the job (gap below). Missing: priorities and a slot reserved for foreground work |
| S15 | **Retries with backoff**, by error class | media-vault (transient only, `min(60, 2^n)` s with jitter); Centurion activity retry policy | partial | The activity layer has retry timers (`retry_after_`), but every `workflow.activity` call is frozen at one attempt and no timeout. Missing: a retry policy and timeout per call from Lua |
| S16 | **Effects that must not repeat**: at most once, or reconciled from evidence | planar-impulsor `send`; Centurion effect classes | yes | Effect classes, intent and outcome evidence, reconciliation; see [at-most-once](../src/examples/at-most-once/README.md). A crash after terminal evidence is accepted without repeating the effect; any other crash parks the activity in `reconciliation_required`, and the run waits. That includes a crash *before* the intent: the worker marks every attempt `dispatched` before its handler runs, so recovery parks it, although `extension::reconcile` finds no intent and decides `retry` (gap below). Missing: settling an ambiguous effect from outside evidence (gap G9) |
| S17 | **Long-running activity** with heartbeats | planar-impulsor waits up to an hour; media-vault leases (30 s lease, 10 s heartbeat) | yes | Leases and heartbeats; see [long-activity](../src/examples/long-activity/README.md). The heartbeat interval must be shorter than the lease, or the runtime won't open, so a lease is lost only when its process stops. A run's deadline is capped at 24 h, which multi-day work (`ai_transcription`) exceeds |
| S18 | **Run control**: pause, resume, cancel, restart; change priority | Both | partial | Pause, resume and cancel are durable, from any process that opens the database as the run's owner; see [run-control](../src/examples/run-control/README.md): a pause lets the step in flight finish, a cancel interrupts it. A control carries the run's last event sequence, so against a moving run it can be refused as a conflict and must be retried; `centurion-workflow run pause|resume|cancel` retries on its own unless given a `--key`. Missing: priority, and media-vault's restart-from-beginning (a new run serves) |
| S19 | **Progress and change notifications** to callers | media-vault (progress at most every 0.25 s, change notices, `attach` streams); Centurion `WatchRun` | partial | History is readable and ordered by sequence, so a caller can follow it by polling. Missing: activity progress reports, and a push subscription for an embedding or remote caller |
| S20 | **Large data by reference** | Both: paths, IDs and artifacts, never blobs | yes | Inputs, results and evidence are bounded per run (1 MiB each by default, up to 1 GiB) |
| S21 | **Versioning**: running runs keep their code while new runs use new code | Both | yes | Frozen source and engine version per run; bundles versioned by name |

## Hosting topologies

| # | Topology | Who | Status | Notes |
|---|---|---|---|---|
| H1 | **Embedded, run to completion** (`run_until_settled`) | planar-impulsor, the CLI's `--wait` | yes | [hello-activity](../src/examples/hello-activity/README.md) |
| H2 | **Embedded, long-lived** (`start()` until `stop()`) | an app process | partial | While the scheduler's thread runs, no other thread may use the runtime: a `start_bundle_run` from another thread collides with the scheduler's transaction (`cannot start a transaction within a transaction`) and stops the scheduler, which the runtime logs at `error`. Start runs before `start()`, or through another connection. A thread-safe start and follow API is part of ADR-0014. And a run-to-completion wait (`run_until_settled` on a stopped runtime) stops the scheduler when its run settles, interrupting other runs' in-flight activities; their leases are released, so the next scheduler retries them at once. An evaluation the stop interrupts is handed back too: its run is suspended, and resumed if `auto_resume` is set ([ADR-0016](adr/0016-stop-returns-interrupted-evaluations.md)), so a later wait or `start()` re-evaluates it. See [start-and-forget](../src/examples/start-and-forget/README.md) |
| H3 | **Shared daemon, several callers** | Centurion's `centuriond`; proposed for media-vault | partial | See below |
| H4 | **Several equal executors over one database** | media-vault today (app, `mediavault run`, `mediavault worker`) | no | Run evaluation has one owner, in-process. Under the engine, media-vault would move to H3: one engine process per workspace, with the app and CLIs as callers |
| H5 | **A caller in another language** | media-vault (Swift) | no | See below |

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
- **Callers aren't isolated by principal**: each principal's `run list
  --all` showed every caller's runs.

[shared-daemon](../src/examples/shared-daemon/README.md) turns the trial
into tests: a consumer's daemon serves its own activity, and callers start,
inspect and cancel runs with the stock `centurion-workflow` binary as
`alice` and `bob`. A run's owner can cancel it from another process and
anyone else is refused, and runs started while the daemon is down run when
it comes back.

So a shared database already gives H3 for callers that can open it. What a
real daemon still needs, in Centurion's terms:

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
daemon Centurion needs, so both consumers drive one design.

## Gaps, in the order the consumers need them

| Gap | Shapes | Consumers | Change |
|---|---|---|---|
| Per-call retry policy and timeout from Lua | S15 | both | New engine version; ADR |
| Activity failures as values | S8 | both | New engine version: `workflow.try_activity` or an option, returning `nil, error`; ADR |
| Child workflows, fan-out and fan-in (G3) | S6, S7 | both | Lineage, a parent waiting on several commands, propagation of cancellation; [ADR-0015](adr/0015-child-workflows-and-fan-out.md) (accepted) |
| Daemon transport, principals and push | H3, H5, S19 | both | A transport module and a `serve` that speaks it; [ADR-0014](adr/0014-shared-engine-daemon.md) (accepted) |
| Remote activity workers | H5 | media-vault | Claim, heartbeat and complete over the transport; [ADR-0014](adr/0014-shared-engine-daemon.md) (accepted) |
| Durable timers | S10 | both | `workflow.sleep` / `workflow.until` on a new engine version; ADR |
| Dedup and per-resource exclusion | S13 | media-vault | A start that joins the active run for a key, and named locks across runs; ADR |
| History rollover (`continue_as_new`) and a longer run deadline | S5, S17 | media-vault, Centurion | ADR |
| Signals | S12 | Centurion, media-vault | ADR |
| Schedules and triggers | S11 | Centurion, media-vault | In the daemon; ADR |
| Activity progress and priorities | S14, S18, S19 | media-vault | ADR |
| Answering interactions from the CLI and transports | S9 | Centurion | CLI command; part of the transport ADR, [ADR-0014](adr/0014-shared-engine-daemon.md) (accepted) |
| Lanes that queue: claim an attempt only when its type has a free slot, rather than claiming, refusing and retrying a second later | S14 | media-vault | Claim-side admission per contract; [ADR-0017](adr/0017-claim-only-what-a-lane-can-take.md) (accepted) |
| Settling ambiguous effects from outside evidence (G9) | S16 | planar-impulsor | ADR (already recorded in the [extraction plan](extraction-plan.md)) |
| Evaluation leases: free a run whose evaluator crashed, and keep `recover()` (as `--wait` commands call it) from taking a run a live process is evaluating (that process now drops its evaluation and keeps running; it used to end its scheduler) | H2, H3 | all | Lease columns on `workflow_runs`, renewal, per-pass recovery of expired evaluations; [ADR-0018](adr/0018-evaluation-leases.md) (accepted) |
| Retrying a non-repeatable activity whose evidence proves nothing started | S16 | planar-impulsor, media-vault | Recovery acts on `reconcile`'s `retry` (no admitted intent) as well as on proven outcomes, or the worker records `dispatched` only once the intent commits; ADR (durability model) |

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
| [start-and-forget](../src/examples/start-and-forget/README.md) | S7: a child run started from an activity with a stable request key | built (pattern); later, the host function |
| [compensation](../src/examples/compensation/README.md) | S8: cleanup after a failed step | built (pattern); later, failures as values |
| `retry-backoff` | S15 | per-call retry policy |
| `fan-out` | S6: a parent waiting on children with a concurrency bound | G3 |
| `timer` | S10 | durable timers |
| `signal` | S12 | signals |
| `scheduled` | S11 | schedules |
| `swift-caller` | H5: a Swift package calling the daemon, with a Swift activity worker | daemon transport and remote workers |
| `media-scan` | media-vault's `LibraryScan` → `SourceScan` → `GalleryIngestion` → `ThumbnailWarmup` chain, with fake capabilities | G3, dedup |
| `coder-review` | Centurion's coder/reviewer pipeline with fake agents: waves, gates, verdict routing, an open question | G3, failures as values |
