# Engine schema

The engine's durable state is one SQLite migration series in
[`migrations/`](../migrations/), embedded in the `centurion.engine.store`
library at build time and recorded in its own version table,
`_engine_migrations`. A consumer keeps its own series, with its own version
table, in the same database file
([ADR-0005](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0005-engine-schema-ownership-and-sqlite-layer.md)).

## Migrations

| Version | File | What it does |
|---|---|---|
| 0001 | `0001_engine_core` | Every engine table in its final shape, consolidated from Centurion's core migrations at `b98cb4aa`, with the couplings to Centurion tables removed |
| 0002 | `0002_evaluation_leases` | `workflow_runs.evaluation_owner` and `evaluation_lease_expires_at`, a trigger that clears both when a run leaves `running`, and an index on the expiry of `running` runs ([ADR-0018](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0018-evaluation-leases.md)). Its down migration drops the trigger, the index and the columns |
| 0003 | `0003_child_workflows` | Owned child workflow groups and detached starts ([ADR-0015](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0015-child-workflows-and-fan-out.md)): `workflow_child_groups` and `workflow_child_items`; the `waiting_children` run status (`workflow_runs` and `run_control_outcomes` are rebuilt, because SQLite can't change a check constraint); `workflow_runs.started_by_run_id` and `started_by_command_key`; `run_resource_budgets.child_ceiling` and `children_started`; a trigger that settles a child's item in its terminal transition, and one that skips a parent's unstarted items when it ends. Its down migration refuses a run still `waiting_children` |
| 0004 | `0004_activity_timeouts` | A partial index on `activities(timeout_at)` over pending and retrying activities, for the scheduler pass that fails an activity past its call's timeout and for the next deadline ([ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0020-call-options-and-failures-as-values.md)). No table changes |
| 0005 | `0005_durable_timers` | Durable timers from `workflow.sleep` ([ADR-0021](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0021-durable-timers.md)): `durable_timers` gains `run_id` and `command_key`, `activity_id` becomes nullable, and `timer_type` allows `workflow_sleep` (a check keeps a retry timer on its activity and a sleep on its run and key); a unique index on `(run_id, command_key)` and a due index over pending sleeps; the `waiting_timer` run status (`workflow_runs` and `run_control_outcomes` are rebuilt again). Its down migration refuses a run still `waiting_timer`, and drops sleep timers |
| 0006 | `0006_signals` | Signals ([ADR-0022](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0022-signals.md)): `workflow_signals`, a run's inbox outside its history (unique `(run_id, ordinal)`, a bounded name, valid JSON payloads of at most 64 KiB, `pending` or `consumed`), and `workflow_signal_waits`, one row per `workflow.receive` keyed by `(run_id, command_key)` (`open`, `received`, `timed_out` or `cancelled`, with an optional timeout); the `waiting_signal` run status (`workflow_runs` and `run_control_outcomes` are rebuilt again); `engine_requests.operation` allows `signal.send` (`engine_requests` is rebuilt). Its down migration refuses a run still `waiting_signal`, drops both tables and forgets `signal.send` requests |
| 0007 | `0007_resource_reservation_overruns` | `activity_attempt_resource_reservations.overran` (0 or 1, default 0): set when a proven or reconciled outcome settles above what its attempt reserved, and is charged in full ([ADR-0024](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0024-proven-overruns-settle-in-full.md)). Its down migration drops the column and keeps the settled usage |
| 0008 | `0008_capability_grants` | Capability grants ([ADR-0030](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0030-capabilities-and-grants-on-the-run.md)): `run_capability_grants`, the grants a run holds, keyed by `(run_id, capability)`, and `workflow_bundle_grants`, the grants a bundle's runs request, keyed by `(bundle_id, capability)`. A capability name is 1 to 64 characters of `a-z`, `0-9`, `_` and `.`, and its limits are a JSON object. Rows are never updated or deleted (schema triggers). Its down migration drops both tables |
| 0009 | `0009_lua_modules` | Lua modules frozen with a definition ([ADR-0029](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0029-lua-modules-frozen-with-the-run.md)): `lua_module_sources`, each module source stored once under its SHA-256 (64 lowercase hex), and `workflow_definition_modules`, a definition's module map from name (1 to 128 characters of `a-z`, `0-9`, `_` and `.`) to digest, keyed by `(definition_id, name)`. Both are immutable (schema triggers). Its down migration drops both tables |
| 0010 | `0010_effect_log` | The effect log ([ADR-0032](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0032-the-effect-log.md)): `capability_calls`, one row per capability call, `started` before the call and settled once as `finished` or `failed`, or written `memoized` naming the row it reuses; unique per `(attempt_id, position)`. Its payloads are absent under `metadata` capture, past the run's ceiling (`ceiling`) or once retention has dropped them (`pruned`). `output_is_value` marks a recorded output that is the value the activity got, nothing redacted, so a retry may reuse it. Otherwise a row never changes and is never deleted (schema triggers). `run_effect_settings`, a run's capture, retention, effect log ceiling and the unclear-call settings of [ADR-0031](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0031-lua-activities-over-capabilities.md), fixed at its start; only its recorded byte count grows. A run created before 0010 has no row and gets the defaults. Its down migration drops both tables |
| 0011 | `0011_lua_activities` | Lua activities ([ADR-0031](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0031-lua-activities-over-capabilities.md)): `activity_lua_sources` and `activity_lua_modules` pin the code an activity's first attempt ran (surface, source and the modules it may require, stored once per SHA-256 in `lua_module_sources`), so every retry runs the same code; `activity_park_deadlines` holds when a park nobody reconciled fails. All three are immutable and never deleted (schema triggers). Its down migration drops them; stored sources stay with 0009 |
| 0012 | `0012_child_grants` | Narrowed child grants ([ADR-0030 §2](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0030-capabilities-and-grants-on-the-run.md), `lua-5.5-v11`): `workflow_child_items.grant_names_json`, the capability names a child may hold, as a sorted JSON array; null holds all of the parent's grants, as before. Resolved against the parent's grants when the child starts. Its down migration drops the column; children already started keep what they were granted |

Rules for a new migration:

- A reversible pair, `NNNN_name.up.sql` and `NNNN_name.down.sql`, with the
  next version number. The runner refuses gaps, unpaired files and edits to
  an applied migration (its SHA-384 checksum is recorded).
- Each migration runs in one transaction, and foreign keys are checked across
  the whole file (consumer tables included) before it commits.
- A schema change that alters an architectural invariant needs an ADR first.
- Update this page and the [data model](data-model.md) diagrams in the same change.

## Tables

The tables, their relationships and their state machines are in the
[data model](data-model.md), with diagrams.

What changed from Centurion's core tables:

| Centurion | Engine | Why |
|---|---|---|
| `run_control_outcomes.rpc_request_id` → `rpc_requests` | `engine_request_id` → `engine_requests` | [ADR-0002](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0002-engine-owned-request-idempotency.md) |
| `bundle_run_admissions.rpc_request_id`, and a trigger matching the ledger's principal | `engine_request_id`, and a trigger matching `engine_requests.scope` | ADR-0002 |
| `interactions.session_id` → `agent_sessions`, checked by a lineage trigger | `requester_ref`: opaque, nullable, no foreign key | [ADR-0003](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0003-generic-run-ownership.md) |
| A trigger keeping bundle-admitted runs out of `console_run_links` | `run_owners`, whose owners of one run share one `lineage_kind` | ADR-0003 |
| (none) | `engine_requests`, `run_owners` | ADR-0002, ADR-0003 |

## Consumers

- Consumer tables may reference engine tables. Engine tables never reference
  consumer tables.
- Consumers write engine tables only through engine operations
  ([ADR-0004](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0004-composable-engine-transactions.md)).
- The read-only subset of this schema that consumers may query is defined
  with Centurion's move onto the engine (P5); until then, nothing outside the
  engine reads these tables.
