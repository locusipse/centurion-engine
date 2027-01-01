# Engine schema

The engine's durable state is one SQLite migration series in
[`migrations/`](../migrations/), embedded in the `centurion.engine.store`
library at build time and recorded in its own version table,
`_engine_migrations`. A consumer keeps its own series, with its own version
table, in the same database file.

## Migrations

| Version | File | What it does |
|---|---|---|
| 0001 | `0001_engine_core` | Every engine table in its final shape, consolidated from Centurion's core migrations at `b98cb4aa`, with the couplings to Centurion tables removed |
| 0002 | `0002_evaluation_leases` | `workflow_runs.evaluation_owner` and `evaluation_lease_expires_at`, a trigger that clears both when a run leaves `running`, and an index on the expiry of `running` runs. Its down migration drops the trigger, the index and the columns |
| 0003 | `0003_child_workflows` | Owned child workflow groups and detached starts: `workflow_child_groups` and `workflow_child_items`; the `waiting_children` run status (`workflow_runs` and `run_control_outcomes` are rebuilt, because SQLite can't change a check constraint); `workflow_runs.started_by_run_id` and `started_by_command_key`; `run_resource_budgets.child_ceiling` and `children_started`; a trigger that settles a child's item in its terminal transition, and one that skips a parent's unstarted items when it ends. Its down migration refuses a run still `waiting_children` |
| 0004 | `0004_activity_timeouts` | A partial index on `activities(timeout_at)` over pending and retrying activities, for the scheduler pass that fails an activity past its call's timeout and for the next deadline. No table changes |
| 0005 | `0005_durable_timers` | Durable timers from `workflow.sleep`: `durable_timers` gains `run_id` and `command_key`, `activity_id` becomes nullable, and `timer_type` allows `workflow_sleep` (a check keeps a retry timer on its activity and a sleep on its run and key); a unique index on `(run_id, command_key)` and a due index over pending sleeps; the `waiting_timer` run status (`workflow_runs` and `run_control_outcomes` are rebuilt again). Its down migration refuses a run still `waiting_timer`, and drops sleep timers |
| 0006 | `0006_signals` | Signals: `workflow_signals`, a run's inbox outside its history (unique `(run_id, ordinal)`, a bounded name, valid JSON payloads of at most 64 KiB, `pending` or `consumed`), and `workflow_signal_waits`, one row per `workflow.receive` keyed by `(run_id, command_key)` (`open`, `received`, `timed_out` or `cancelled`, with an optional timeout); the `waiting_signal` run status (`workflow_runs` and `run_control_outcomes` are rebuilt again); `engine_requests.operation` allows `signal.send` (`engine_requests` is rebuilt). Its down migration refuses a run still `waiting_signal`, drops both tables and forgets `signal.send` requests |
| 0007 | `0007_resource_reservation_overruns` | `activity_attempt_resource_reservations.overran` (0 or 1, default 0): set when a proven or reconciled outcome settles above what its attempt reserved, and is charged in full. Its down migration drops the column and keeps the settled usage |
| 0008 | `0008_capability_grants` | Capability grants: `run_capability_grants`, the grants a run holds, keyed by `(run_id, capability)`, and `workflow_bundle_grants`, the grants a bundle's runs request, keyed by `(bundle_id, capability)`. A capability name is 1 to 64 characters of `a-z`, `0-9`, `_` and `.`, and its limits are a JSON object. Rows are never updated or deleted (schema triggers). Its down migration drops both tables |
| 0009 | `0009_lua_modules` | Lua modules frozen with a definition: `lua_module_sources`, each module source stored once under its SHA-256 (64 lowercase hex), and `workflow_definition_modules`, a definition's module map from name (1 to 128 characters of `a-z`, `0-9`, `_` and `.`) to digest, keyed by `(definition_id, name)`. Both are immutable (schema triggers). Its down migration drops both tables |
| 0010 | `0010_effect_log` | The effect log: `capability_calls`, one row per capability call, `started` before the call and settled once as `finished` or `failed`, or written `memoized` naming the row it reuses; unique per `(attempt_id, position)`. Its payloads are absent under `metadata` capture, past the run's ceiling (`ceiling`) or once retention has dropped them (`pruned`). `output_is_value` marks a recorded output that is the value the activity got, nothing redacted, so a retry may reuse it. Otherwise a row never changes and is never deleted (schema triggers). `run_effect_settings`, a run's capture, retention, effect log ceiling and the unclear-call settings, fixed at its start; only its recorded byte count grows. A run created before 0010 has no row and gets the defaults. Its down migration drops both tables |
| 0011 | `0011_lua_activities` | Lua activities: `activity_lua_sources` and `activity_lua_modules` pin the code an activity's first attempt ran (surface, source and the modules it may require, stored once per SHA-256 in `lua_module_sources`), so every retry runs the same code; `activity_park_deadlines` holds when a park nobody reconciled fails. All three are immutable and never deleted (schema triggers). Its down migration drops them; stored sources stay with 0009 |
| 0012 | `0012_child_grants` | Narrowed child grants (`lua-5.5-v11`): `workflow_child_items.grant_names_json`, the capability names a child may hold, as a sorted JSON array; null holds all of the parent's grants, as before. Resolved against the parent's grants when the child starts. Its down migration drops the column; children already started keep what they were granted |
| 0013 | `0013_pools` | Pools of slots (`lua-5.5-v12`): `resource_pools`; `pool_requests` and `pool_request_slots`, the queue and what is held; `pool_workers`, what each worker serves, has room for and reserves, for one lease; `workflow_bundle_pools`, a bundle's `pools`; and `run_resource_budgets.pool_waiting_since`. Triggers on `activities` and `activity_attempts` queue an activity and release its slots on every change of status. Its down migration drops them all; a deadline that moved stays moved, and a bundle's `pools` is lost. Applying it again gives every unfinished activity with `uses` its request back: a running one holds its slots. The pools themselves are gone too: the host sets them again before it claims, or those activities fail with `pool_capacity` |
| 0014 | `0014_bundle_manifests` | Bundle manifests: `workflow_bundle_manifests`, each bundle's manifest, never changed; `workflow_runs_before_manifests`, the runs that were open when it was applied; and `workflow_child_items.run_input_json`, a child's input with its options filled in. A bundle installed before it has no manifest and starts no run. Its down migration drops all three; bundles stay, and a child not yet started runs with the input its parent gave. Applying it again does not bring the manifests back, and reinstalling an unchanged folder is refused as a redefinition, so each bundle then needs a new version |
| 0015 | `0015_held_starts` | Held starts: `workflow_run_holds`, the hold of a root run's start, `held` until it is `admitted`, `refused`, `expired` or `cancelled`. Triggers keep a run that was not admitted from starting and its question from taking an answer while it is held. Its down migration refuses while a start is held |
| 0016 | `0016_run_slots` | [Slots](cli.md#slots): `workflow_run_slots`, each run's copy of the code it holds for a slot, keyed by `(run_id, name)`, with the version of the functions it was written for and the source's SHA-256 (the source is in `lua_module_sources`). Rows are never updated or deleted (schema triggers). Its down migration refuses once a run holds a copy |

`store::migrate` applies nothing and fails with `conflict` when a migration is
pending and another process holds the database's daemon lock
([updating under a running daemon](cli.md#updating-under-a-running-daemon)).
It holds that lock shared while it
migrates. Programs that migrate one database at once apply each migration once.

Rules for a new migration:

- A reversible pair, `NNNN_name.up.sql` and `NNNN_name.down.sql`, with the
  next version number. The runner refuses gaps, unpaired files and edits to
  an applied migration (its SHA-384 checksum is recorded).
- Each migration runs in one transaction, and foreign keys are checked across
  the whole file (consumer tables included) before it commits.
- A schema change that alters an architectural invariant needs a recorded
  decision first: open an issue before the code.
- Update this page and the [data model](data-model.md) diagrams in the same change.

## Tables

The tables, their relationships and their state machines are in the
[data model](data-model.md), with diagrams.

What changed from Centurion's core tables:

| Centurion | Engine | Why |
|---|---|---|
| `run_control_outcomes.rpc_request_id` → `rpc_requests` | `engine_request_id` → `engine_requests` | The engine keeps its own record of request identity for idempotency, not Centurion's RPC ledger |
| `bundle_run_admissions.rpc_request_id`, and a trigger matching the ledger's principal | `engine_request_id`, and a trigger matching `engine_requests.scope` | The same |
| `interactions.session_id` → `agent_sessions`, checked by a lineage trigger | `requester_ref`: opaque, nullable, no foreign key | Ownership and lineage are opaque to the engine: it knows no consumer's sessions |
| A trigger keeping bundle-admitted runs out of `console_run_links` | `run_owners`, whose owners of one run share one `lineage_kind` | The same |
| (none) | `engine_requests`, `run_owners` | The two records above |

## Consumers

- Consumer tables may reference engine tables. Engine tables never reference
  consumer tables.
- Consumers write engine tables only through engine operations.
- The read-only subset of this schema that consumers may query is not
  defined yet. Until it is, read engine state through the engine's
  operations or `centurion-workflow`: a direct query may break with any
  migration. For a database file that no runtime opens, see [reading its runs](#reading-the-runs-of-a-database-file).

## Reading the runs of a database file

A database that was copied or moved holds the same unfinished runs as the one it came from, and both could act on
them. A program that has to know, before it lets anything act, which runs a file holds calls
`store::runs_in_file(database)` (module `centurion.engine.store`). It gives each run's id, root run, workflow name and
version, status and owners' principals, oldest first; `{.live_only_ = true}` leaves out the runs that have ended
(`completed`, `failed`, `cancelled` and `nondeterministic`). A status this program does not know counts as not ended.

- **Every principal.** It checks no principal: it is for a caller that may read the file itself, who could read every
  row of it anyway. It is a library operation only, not one of the daemon's.
- **Every schema up to this program's**, and nothing is migrated.
- **Nothing is written or made beside the file**: no `-wal`, no `-shm`, no lock file, and no lock of the engine is
  taken, so a daemon that serves the database does not stop it.
- **A file alone** is read in place, as a file that does not change. **A file with a `-wal` or `-journal`** is read
  from a copy of both. The caller passes the database itself; a link to it is followed, and the log is the one beside
  the file it leads to.
- **A file in use** is read the same way. If a writer changes it during the read, the answer is `conflict` and no runs:
  stop the writers, or call again.

The copy is made in a new folder of the temporary directory (`TMPDIR`), open to its owner only and named
`centurion-engine-runs-` and six characters, and needs room for the database and its log. It is removed as soon as
SQLite has it open, before a row is read. A process stopped while it copies, by Ctrl-C, `SIGTERM` or otherwise, leaves
the folder with the whole database in it; no signal is handled for the caller. Remove what is left with
`rm -r "${TMPDIR:-/tmp}"/centurion-engine-runs-*` while no such call is running.

**A wrong, missing or cut log cannot be recognised**, and no error tells of it. Nothing in a database says that it had a
log, and a log is taken to be the file's own, as SQLite takes it:

- a database copied, or hard-linked under another name, without its `-wal` gives an older list;
- a `-wal` that was cut short gives the runs up to the cut;
- a `-wal` left beside a database that was since replaced may give the other database's runs.

Move, copy or replace a database together with its `-wal`, and tell whoever does so. A `-wal` or `-journal` that is
there but is not a readable file, such as a link that leads nowhere, is refused with `io`.

**Do not call it in a process that has the same database open.** It opens and closes the file itself, and on Linux and
macOS closing a file drops every lock the process holds on it, SQLite's among them, which SQLite names as a way to
damage a database.

A run whose workflow definition the file lacks, which the engine's own writes cannot leave, is listed with an empty
name and version 0.

The errors tell one file from another:

| `store::error_code` | The file |
|---|---|
| `not_found` | Is not there |
| `not_database` | Is not a SQLite database |
| `not_engine_database` | Is a SQLite database without the engine's schema, or empty |
| `missing_migration` | Has a newer schema than this program's |
| `conflict` | Changed while it was read |
| `io` | Cannot be read or is damaged, or no copy of it could be made |

