# Extraction plan: centurion-engine

**History.** The extraction is complete. What the engine does now is in the
[spec](https://github.com/locusipse/products/blob/main/centurion/specs/engine-spec.md), and how it is built is in the
[architecture](https://github.com/locusipse/products/blob/main/centurion/architecture/engine-architecture.md). This page is kept as the record of what
moved from Centurion and why; its anchors are linked from accepted ADRs.

Status: P0 to P6 done. P5 (Centurion consumes the engine) was re-scoped by
Centurion
[ADR-0058](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0058-centurion-consumes-centurion-engine.md)
and done on 2026-12-05 (centurion pull request #28). Survey baseline: `rdrsss/centurion` at `b98cb4aa`
(November 2026). Every module size, dependency and migration fact below was
read from that checkout. Where this plan goes beyond the code, it says so.

## 1. Decisions already made

- **Scope:** the core engine module(s) and a CLI with workflow and script
  commands. Nothing else moves.
- **Language and conventions:** C++26 following the shared
  `conventions-cpp` doctrine (as Tessera does): named modules and
  `import std`, CPM-vendored release archives committed under `vendor/`,
  colocated `*.t.cpp` tests, target helpers with an architecture check, and
  the Doxygen policy. Engine-specific rules (ADRs for architectural
  contracts, migrations, coroutine rules, versioned Lua host surfaces) carry
  over from Centurion. See [ADR-0001](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0001-conventions-naming-and-public-dependencies.md)
  and [architecture](https://github.com/locusipse/products/blob/main/centurion/architecture/engine-architecture.md).
- **Names:** modules `centurion.engine.*`, CLI binary `centurion-workflow`
  (ADR-0001).
- **The CLI runs the engine in-process** against one SQLite file. There is no
  daemon, no gRPC and no TUI in the engine.
- **Consumers extend it:** they link the core and CLI libraries, register
  their own activities (through the existing `centurion.extension` registry)
  and their own CLI commands, ship their own Lua bundles, and build their own
  binary. impulsor is the first consumer.
- **Centurion becomes a consumer** of the engine, so nothing lives in two places.
- **Licence:** MIT with DCO sign-off, matching the decision made for Centurion.

## 2. What Centurion has today (verified)

### Library modules (`src/lib/`)

| Module | Lines | Imports (Centurion modules, `etc`) | Engine? |
|---|---:|---|---|
| `async` | 1,868 | none (links libuv) | **core** |
| `notify` | 678 | none | **core** |
| `crypto` | 181 | none (links Botan, uuidv7) | **core** |
| `identity` | 34 | none | **core** |
| `store` | 25,213 | crypto, identity, `etc.error` (links SQLite) | **core, split** (see 3.2) |
| `workflow` | 1,186 | async, notify, store, `etc.error/json/log` | **core** |
| `lua` | 855 | async, crypto, extension, store, workflow, `etc.json` (links Lua 5.5.0) | **core** |
| `activity` | 866 | async, crypto, store, `etc.error` | **core** |
| `extension` | 1,745 | activity, async, crypto, store, `etc.error/json` | **core** |
| `host` | 3,000 | config, crypto, extension, store, `etc.json` | later (on-demand shared host; tied to the daemon's socket) |
| `runtime` | 5,518 | everything, including model, http and daemon.model | **no**: replaced by a minimal composition (3.4) |
| `config`, `client`, `daemon_model`, `daemon_service`, `http`, `model`, `protocol` | ~26,000 | — | **no**: stay in Centurion |
| `src/cmd/cli` (FTXUI console over gRPC) | — | — | **no**: the engine gets a new CLI |

The core set's dependencies close over themselves: async, notify, crypto,
identity, store, workflow, lua, activity and extension import nothing outside
that set except `etc`.

### Engine semantics (from `docs/workflow-engine.md`)

- **Replay model:** every evaluation is a **fresh Lua state** that loads the
  frozen source, replays committed history and stops at the first of:
  complete, fail, wait, or **one new durable command**. No coroutine spans a
  durable wait. SQLite is the whole continuation.
- **Nondeterminism detection** happens in Lua (`run_activity`) and again at
  the worker (`command_order_` against recorded events). A mismatch moves the
  run to `nondeterministic`.
- **Sandbox:** no standard libraries at all (not even `string`, `table` or
  `math`), a 4 MiB memory cap, about 1M instructions, and text-only chunks.
- **Host surface:** `workflow.complete`, `workflow.input`,
  `workflow.activity(key, type, input_json)`, `workflow.interact`, and
  `workflow.hold`/`workflow.release` (`lua-5.5-v4`). Inputs and results are
  **JSON strings**. Every new capability lands on a new engine version, and
  each one needs an ADR.
- **Effects** leave only as activities, run by a separate activity
  supervisor with leases, effect classes, evidence records (`intent` before
  effect, `ambiguous_start` on a crash in the window) and reconciliation
  (ADR-0045/0046). `lua-5.5-v3`+ resolves an activity's effect class and
  contract from the extension registry (ADR-0052).
- **Bundles:** `bundle.json` + one `entry` file, installed by the host,
  published and retired by lifecycle (ADR-0047/0048/0055).
- **Run control:** durable pause/resume/cancel with safe quiescence (ADR-0018).
- **Recovery:** `recover_workflows` at start-up (suspend, then auto-resume).

### Third-party dependencies

Vendored in Centurion: spdlog, simdjson, sqlite, lua 5.5.0, libuv, curl,
ftxui, Catch2, Botan, uuidv7, `etc`, abseil, protobuf, grpc (+ zlib, c-ares,
re2, BoringSSL).

The engine needs: **sqlite, lua, Botan (minimised) + uuidv7, Catch2** (no libuv: see [dependencies](dependencies.md)),
plus public replacements for what `etc` provides (JSON, logging, argument
parsing; see [dependencies](dependencies.md#planned-packages)). It drops gRPC, protobuf,
abseil, BoringSSL, curl and FTXUI.

`etc` is a **private** repository (Centurion ADR-0028). The engine uses
`etc.error`, `etc.json`, `etc.log` and (for the CLI) `etc.argpcli`.
**Decided:** the engine replaces them with first-party modules over public
packages ([ADR-0001](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0001-conventions-naming-and-public-dependencies.md),
[dependencies](dependencies.md#planned-packages)), which also removes the
blocker for a public release.

## 3. The boundary in detail

### 3.1 Modules that move

`async`, `notify`, `crypto`, `identity`, `workflow`, `lua`, `activity`,
`extension`, plus the core part of `store`. Module names change from
`centurion.*` to `centurion.engine.*` (decided, ADR-0001). Where each one
lands is in the [module map](#9-where-each-module-landed).

### 3.2 Splitting `store` (the largest piece of work)

`store.cpp` is 21,088 lines and `store.cppm` 4,125, holding 14 repositories.

- **Engine:** `workflow_repository`, `activity_repository`,
  `run_control_repository`, `interaction_repository`, `bundle_repository`,
  plus the shared connection, transaction and migration-runner code.
- **Stays in Centurion:** `console_repository`,
  `model_registry_repository`, `workspace_repository`,
  `tool_registry_repository`, `tool_call_repository`,
  `agent_turn_repository`, `rpc_request_repository`,
  `rpc_audit_repository`, `artifact_repository`.

Expect shared private helpers and cross-repository transactions. Map them
before cutting: list every function in `store.cpp` with the repositories it
touches, and treat any cross-boundary transaction as a design question, not
a mechanical move.

The map is [store-split-map.md](store-split-map.md): 453 functions, 25
cross-boundary items, and decisions D1 to D6 for the owner.

### 3.3 Splitting the schema

Core tables and the Centurion migrations that create or alter them:

| Migration | Core tables | Coupling to non-core tables |
|---|---|---|
| 0001 workflow_core | workflow_definitions, workflow_runs, workflow_events | none |
| 0002 activities | activities, activity_attempts | none |
| 0003 durable_timers | durable_timers | none |
| 0009 run_control | run_control_outcomes (+ alters activities, workflow_runs) | **references `rpc_requests`** |
| 0010 interactions | interactions (+ alters workflow_events) | **references `agent_sessions`** |
| 0023 run_resource_reservations | run_resource_budgets, activity_attempt_resource_reservations | none |
| 0024 activity_contract_references | activity_contracts (+ alters activities) | none |
| 0025 durable_extension_evidence | activity_effect_records | none |
| 0026 workflow_bundles | workflow_bundles, bundle_run_admissions | **references `rpc_requests`** |
| 0028 bundle_admission_lifecycle | workflow_bundle_lifecycle | none |

Plan:
1. The engine starts its **own migration series**: one consolidated `0001`
   with the final shape of the core tables, with the `rpc_requests` and
   `agent_sessions` references removed (or turned into consumer-supplied
   extension points).
2. The engine records its schema version **separately** from the consumer's
   (its own version table or a name prefix), so an engine database and a
   Centurion database can share one file.
3. For Centurion's existing databases: one Centurion migration marks the
   engine schema as already at its baseline, so nothing is re-created (Dropped
   on 2026-12-05: under Centurion ADR-0058 no Centurion database is migrated.)
   Centurion's later migrations keep their non-core tables and their
   references to core tables.
4. `run_control_outcomes` and `bundle_run_admissions` reference
   `rpc_requests` because of Centurion's RPC idempotency ledger. **Decided:**
   the engine owns its idempotency record, `engine_requests`
   ([ADR-0002](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0002-engine-owned-request-idempotency.md)); run
   ownership replaces the console joins ([ADR-0003](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0003-generic-run-ownership.md));
   consumers compose through an engine transaction handle
   ([ADR-0004](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0004-composable-engine-transactions.md)); the engine has
   its own version table and a documented read-only schema subset
   ([ADR-0005](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0005-engine-schema-ownership-and-sqlite-layer.md)).

### 3.4 A minimal runtime composition

Centurion's `runtime` (`centurion.daemon`) composes the model router, HTTP
and agents. The engine needs a small composition of its own: open the
store, run migrations, recover, run the workflow supervisor and the activity
supervisor on one executor, accept an `extension::registry`, and shut down
in bounded time. Start from `runtime/engine.cppm`'s lifecycle and leave out
everything that isn't in the core module set. (Since
[ADR-0009](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0009-runtime-scheduling-policies.md), one scheduler replaces
the two supervisors.)

## 4. The engine CLI

Binary `centurion-workflow` (decided, ADR-0001; Centurion's CLI is already
`centurion`). Its command handlers belong to the binary, one directory per
domain under `src/commands/handlers/` (the module `centurion.engine.commands`, which the binary composes), as etcli-cpp
trees (a lib-layer CLI11 wrapper, `centurion_engine::cli`, until change P-177
replaced it; see [the CLI guide](cli.md#layout)).

| Command | Purpose |
|---|---|
| `db migrate` / `db status` | apply or report engine migrations |
| `bundle install <dir>` / `bundle list` / `bundle publish <name@ver>` / `bundle retire <name@ver>` | bundle lifecycle (the host-side capability from ADR-0047/0055) |
| `script check <file.lua>` | load in the sandbox, report syntax errors and the engine version |
| `script run <file.lua> [--input JSON] [--wait]` | install as a `generated` definition, start, and optionally wait |
| `run start <name@ver> [--input JSON] [--wait]` | start a bundle run |
| `run list` / `run show <id>` | runs and their status |
| `run history <id> [--follow] [--json]` | the event history |
| `run pause` / `run resume` / `run cancel <id>` | durable run control |
| `run replay <id>` | re-evaluate against the frozen source and report any divergence (read-only) |
| `run export <id>` | the history, activities and evidence records as JSONL |

How it's used: one process runs the scheduler for as long as there's work
(`run start --wait` and `script run --wait` stay in the foreground), and the
read-only commands work against the same file at any time (WAL mode).

**Extension API** (for consumers): register activity handlers on the
`extension::registry`, build a binary on `centurion_engine::commands`, etcli-cpp and
`centurion_engine::runtime` with its own handlers, embed bundles in the
binary or point at a bundle directory, and declare the consumer's own schema
(see gap G6).

<a id="5-gaps-found-for-the-first-consumer-herdr-prompter"></a>

## 5. Gaps found for the first consumer (impulsor)

The consumer was named herdr-prompter until 2026-12-01; accepted ADRs keep that name.

Each item that changes the Lua host surface, the replay model or the schema
needs an engine ADR.

| ID | Gap | Why impulsor needs it | Proposed direction |
|---|---|---|---|
| G1 | **No standard library in the sandbox, and JSON only as strings** | Scenarios read activity results (turn kind, timestamps, reply text) and branch on them. Without `string`/`table` and JSON there is no practical way to do that. | A new engine version (`lua-5.5-v5`) that opens a safe subset (`string`, `table`, `utf8`, `math` without `random`) and adds host `json.decode`/`json.encode` with canonical output. Deterministic by construction. Accepted as [ADR-0007](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0007-lua-v5-standard-library-and-json.md) and implemented: the runtime always serves `lua-5.5-v5`, by name. |
| G2 | **One file per bundle**, and no `require` | impulsor ships a Lua helper library (`continue_while_running` and so on) next to scenarios. | Either (a) a consumer build step concatenates the library and the scenario into the bundle's frozen entry, with no engine change, or (b) bundles become multi-file, frozen as a set, with a sandboxed `require` restricted to them (ADR). Start with (a). |
| G3 | **One new durable command per evaluation**, so one outstanding activity per run | T-071's chat groups run concurrently, but each group is sequential inside. | Built: `workflow.children` and `workflow.child` on `lua-5.5-v6` ([ADR-0015](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0015-child-workflows-and-fan-out.md)). |
| G4 | **No timers in Lua** (`timer.sleep` is `Planned`) | Windows such as "within 15 s of a turn end" and "5 min after a send". | Built: `workflow.sleep` and `workflow.sleep_until` on `lua-5.5-v8` ([ADR-0021](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0021-durable-timers.md)). Before v8, deadlines were absolute times computed in Lua from recorded timestamps and passed to activities. |
| G5 | **One attempt and no timeout for every activity** | Sends must not be retried. Waits are long (up to an hour). | Fine as it is: one attempt is what a send needs, and the handler enforces its own deadline and heartbeats its lease. Check lease and heartbeat behaviour for hour-long activities. |
| G6 | **No consumer-owned schema** | impulsor keeps chat bindings, operator notes and fixture locks. | Either the consumer gets its own migration series in the same file (the engine's separate version table makes this possible), or it keeps a sidecar file. Decide with 3.3. |
| G7 | **A failure reason doesn't reach every client surface** (a known Centurion defect in library-consumption.md) | impulsor's stop outcomes (`blocked`, `needs_session` and so on) must be visible to the CLI and the viewer. | The embedded CLI reads the store directly, so it can show the reason. Make the failure payload structured (`{"outcome":..., "reason":...}`). |
| G8 | **No regular expressions in the sandbox** | Reply rules such as T-071's B4 (`\bsign(ing)?[\s-]*off\b`) need alternation, word boundaries and Unicode classes; Lua patterns have none of them. | Decided: host functions over **RE2** on the same new engine version as G1. RE2 runs in linear time for any pattern, so a script cannot stall the host outside the instruction budget, and a pinned version gives the same answer on every platform. Patterns are compiled and cached per evaluation. Accepted as [ADR-0008](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0008-regular-expressions-over-re2.md) and implemented: `regex.find`, `match`, `gmatch`, `gsub` and `escape` on `lua-5.5-v5`. |
| G9 | **No consumer path to settle an ambiguous effect from external evidence** | `impulsor.send` records its intent before it types and its outcome after. If the host dies in between, the activity is parked in `reconciliation_required` (`ambiguous_start`). The proof of what happened is outside the engine: a turn in the Codex rollout that opened after the intent. `reconcile_recovered_activities` and `accept_reconciled_outcome` accept only terminal evidence published under the parked attempt's live fence, and evidence published after the fence moved is `documentary` and can't be accepted. So the consumer can find the answer (`impulsor::activities::reconcile_send`) but can't settle the activity. | Open; needs an ADR because it changes the public consumer API and the recovery model. One direction: an optional per-contract reconciler in the extension registry. The recovery pass would call it for parked activities of that contract, and it would return a proven result, a proven absence (which permits a retry only if the contract allows one), or nothing. The engine would record its finding as evidence and accept it once, under the same fencing as today. Until then, a parked send waits for the operator. |
| G10 | **Every run gets the compiled default budget** (16 attempts, 4 live, 1 MiB of input, results and evidence, a 30-minute deadline), and an exhausted budget stalls the run instead of failing it | T-071 chat B needs 18 activities before any repeat, and runs wait on agents for over an hour. impulsor's scenario tests stop at the attempt ceiling. | Accepted as [ADR-0012](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0012-consumer-run-budgets.md) and implemented: `runtime::run_budget` on `runtime_options` (profile) and on `bundle_start` / `script_start` (invocation), resolved by `runtime::resolve_budget` and built by `store::admission_snapshots`. A budget that can't admit an attempt fails it with `resource_exhausted` or `run_deadline_exceeded`, naming the ceiling. |

## 6. Phases

Each phase ends with a green build and green tests on the `debug` and
`asan` presets.

| Phase | Work | Exit criteria |
|---|---|---|
| P0 Bootstrap | `CLAUDE.md`, `docs/` (imported conventions, architecture, ADR index and ADR-0001, dependencies, toolchain), `CMakeLists.txt`, `CMakePresets.json` (LLVM toolchain file, `import std`, Ninja, CMake 4.5), `cmake/` helpers (targets, architecture check, lint), `Makefile` gates, Catch2 vendored under `vendor/` (each later phase vendors what it uses), CI | an empty library and a test target build on macOS and Linux |
| P1 Move the leaf modules | `async` (without `io_executor` and libuv), `notify`, `crypto` and their tests; `identity` is deferred to P2 (see [where each module landed](#9-where-each-module-landed)) | their tests pass in the engine |
| P2 Split `store` (per ADR-0002 to ADR-0006) | in three stages: P2a the SQLite layer, migrator and engine schema; P2b workflow and activity; P2c run control, interactions and bundles. The engine repositories and their tests (`workflow_repository_tests`, `activity_repository_tests`, `run_control_repository_tests`, `interaction_repository_tests`, `workflow_bundle_tests`, `activity_contract_tests`, `activity_effect_record_tests`, `store_tests` where they apply); the engine migration series (3.3) | store tests pass against the engine schema |
| P3 Move the engine modules | `workflow`, `lua`, `activity`, `extension` and their tests (`tests/workflow`, `tests/lua`, `tests/activity`, `tests/extension`) | the replay, nondeterminism, recovery and extension tests pass |
| P4 Runtime and CLI | the minimal composition (3.4), `centurion_engine::cli` (since replaced by etcli-cpp, ADR-0037), the `centurion-workflow` binary, an end-to-end test: install a bundle, run it, replay it, export it | `script run` completes a sample workflow; `run replay` reports no divergence; a forced edit reports `nondeterministic` |
| P5 Centurion consumes the engine | Per Centurion [ADR-0058](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0058-centurion-consumes-centurion-engine.md) (accepted 2026-12-05), which replaces the earlier plan for this phase. The old daemon's code, console, gRPC and embedded engine retire (tagged `legacy/daemon-final`), and Centurion is rebuilt on the engine as a submodule with the engine's toolchain and libraries. `centuriond` comes back later on the engine's daemon ([ADR-0014](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0014-shared-engine-daemon.md)) and an on-demand lifecycle, not as part of P5. No schema baseline, backfill or store split: no Centurion database is migrated. | `make test-all` and `make test PRESET=asan` pass in Centurion against a pinned engine commit; its `centurion` binary runs a bundle and a script; a Centurion-registered activity runs from a Lua workflow |
| P6 Gaps for impulsor | engine ADRs and implementations for G1 and G8 (and G2/G6 as decided) | impulsor's T-071 scenario runs against fake activities |
| P7 Public release | resolve the `etc` blocker, add the licence and DCO, documentation | the repository can be made public. When is a product decision, kept in the products repository (`products/company/roadmap.md`) |

P5 can run in parallel with P6. Nothing in impulsor waits on P5.

## 7. Risks

- **The store split is bigger than it looks:** 21k lines in one
  implementation unit, with transactions that may cross repositories. Do
  P2's mapping before moving anything.
- **Schema identity across two projects.** No longer applies: under
  Centurion ADR-0058 no Centurion database is migrated.
- **Replacing `etc`** adds package choices to P1 to P4 and means every move
  rewrites its `etc` imports.
- **C++26:** Centurion has to move from C++23 to C++26 before P5, because
  clang won't import modules built for another standard.
- **Toolchain:** the build needs LLVM clang 23+ with its libc++ modules and
  CMake 4.5+ (see [toolchain](toolchain.md)). Consumers inherit that
  requirement.
- **Engine versions are frozen per definition.** New host functions (G1) go
  on a new engine version. Existing definitions keep theirs.

## 8. Open decisions (for the owner)

Decided on 2026-11-29 and recorded in
[ADR-0001](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0001-conventions-naming-and-public-dependencies.md): replace
`etc` with public libraries; module names `centurion.engine.*`; CLI binary
`centurion-workflow`; conventions from `conventions-cpp` with C++26.

Open when the plan was written, answered since:

4. Consumer schema (G6): a migration series in the same file, or a sidecar
   file? Answered by [ADR-0005](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0005-engine-schema-ownership-and-sqlite-layer.md):
   the engine keeps its own version table and a documented schema subset,
   and a consumer may keep its own migrations in the same file
   ([schema](schema.md)).
5. Multi-file bundles (G2): concatenate at build time (no engine change), or
   frozen multi-file bundles with a sandboxed `require`? Answered by
   [ADR-0029](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0029-lua-modules-frozen-with-the-run.md): bundles carry
   Lua modules, frozen with the definition, loaded with `require` on
   `lua-5.5-v10`.

G9 (settling an ambiguous effect from outside evidence) is still open; see
the spec's [Not built yet](https://github.com/locusipse/products/blob/main/centurion/specs/engine-spec.md#not-built-yet).

## 9. Where each module landed

Moved here from the [architecture](https://github.com/locusipse/products/blob/main/centurion/architecture/engine-architecture.md#module-map) on
2026-12-07, which now keeps only each module's current role. "Status" was
the state of the repository at that date.

| Engine module | Layer | From Centurion | Phase | Status |
|---|---|---|---|---|
| `version` | lib | (new) | P0 | built |
| `async` | lib | `centurion.async`, without `io_executor` | P1 | built |
| `notify` | lib | `centurion.notify` | P1 | built |
| `wire` | lib | (new, [ADR-0014](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0014-shared-engine-daemon.md)) the daemon protocol's framing, handshake and envelope ([protocol](protocol.md)) | after P4 | built |
| `crypto` | lib | `centurion.crypto` | P1 | built |
| `error` | lib | `etc.error` | before P2 | built |
| `json` | lib | `etc.json` (over Glaze) | before P2 | built |
| `log` | lib | `etc.log` (over Quill) | before P2 | built |
| `store.sqlite` | domain | the SQLite layer of `centurion.store` (connection, transactions, helpers, migrator) | P2a | built |
| `store` | domain | engine part of `centurion.store`: the schema (P2a), the workflow and activity repositories (P2b), run control, interactions and bundles (P2c) | P2 | built |
| `workflow` | domain | `centurion.workflow` | P3 | built |
| `activity` | domain | `centurion.activity` | P3 | built |
| `extension` | domain | `centurion.extension` | P3 | built |
| `capability` | domain | (new, [ADR-0030](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0030-capabilities-and-grants-on-the-run.md)) the capability interface a host implements, the registry of what a runtime serves, the grant check every call passes, and an attempt's calls recorded in the effect log ([ADR-0032](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0032-the-effect-log.md)) under ADR-0031's retry rules. The engine ships no capability | after P4 | built |
| `lua` | domain | `centurion.lua`; also runs Lua activities on `lua-5.5-activity-v1` ([ADR-0031](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0031-lua-activities-over-capabilities.md)) | P3 | built |
| `scheduler` | domain | (new, [ADR-0009](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0009-runtime-scheduling-policies.md)) the pass and when it runs; replaces the workflow and activity supervisors and takes run-control reconciliation from `runtime` | after P4 | built |
| `runtime` | domain | minimal composition (plan 3.4): recovery, bundle loading and starts, and starting the scheduler | P4 | built |
| `client` | domain | (new, [ADR-0014](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0014-shared-engine-daemon.md)) the daemon's C++ client: connect, handshake, call an operation, follow a run, and serve activities as a remote worker ([protocol](protocol.md)) | after P4 | built |
| `transport` | domain | (new, [ADR-0014](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0014-shared-engine-daemon.md)) the daemon lock and the Unix-socket server: handshake, principals, reads, following, mutations posted to the scheduler's thread, and remote workers through proxy extensions ([protocol](protocol.md), [ADR-0028](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0028-remote-workers-through-proxy-handlers.md)) | after P4 | phase 3 worker operations built |
| `cli` | lib | `etc.argpcli` (over CLI11): command trees, global options, help and usage | P4 | removed: the commands are etcli-cpp trees ([ADR-0037](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0037-commands-as-etcli-cpp-trees.md)) |
| `commands` | domain | (new, [ADR-0025](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0025-consumer-binaries-share-the-engine-commands.md)) the command families, one per domain, for any binary ([CLI](cli.md#layout)) | after P4 | built |
| `centurion-workflow` | cmd | (new) the engine's binary: every command family with its own defaults ([CLI](cli.md)) | P4 | built |

Not moving:

- `io_executor` (the libuv-backed executor in `centurion.async`) stays in
  Centurion, which uses it for its HTTP client and gRPC listeners. It
  implements the engine's `executor` interface.
- `centurion.identity` holds the fixed IDs of Centurion's own built-in
  workflows. The engine's store should not know a consumer's workflows; how
  built-ins are registered is settled with the P2 store split.
