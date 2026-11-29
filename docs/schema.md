# Engine schema

The engine's durable state is one SQLite migration series in
[`migrations/`](../migrations/), embedded in the `centurion.engine.store`
library at build time and recorded in its own version table,
`_engine_migrations`. A consumer keeps its own series, with its own version
table, in the same database file
([ADR-0005](adr/0005-engine-schema-ownership-and-sqlite-layer.md)).

## Migrations

| Version | File | What it does |
|---|---|---|
| 0001 | `0001_engine_core` | Every engine table in its final shape, consolidated from Centurion's core migrations at `b98cb4aa`, with the couplings to Centurion tables removed |

Rules for a new migration:

- A reversible pair, `NNNN_name.up.sql` and `NNNN_name.down.sql`, with the
  next version number. The runner refuses gaps, unpaired files and edits to
  an applied migration (its SHA-384 checksum is recorded).
- Each migration runs in one transaction, and foreign keys are checked across
  the whole file (consumer tables included) before it commits.
- A schema change that alters an architectural invariant needs an ADR first.
- Update this page in the same change.

## Tables

| Area | Tables |
|---|---|
| Definitions and runs | `workflow_definitions`, `workflow_runs`, `workflow_events` |
| Activities | `activities`, `activity_attempts`, `activity_contracts`, `activity_effect_records`, `durable_timers` |
| Budgets | `run_resource_budgets`, `activity_attempt_resource_reservations` |
| Run control and interactions | `run_control_outcomes`, `interactions` |
| Bundles | `workflow_bundles`, `workflow_bundle_lifecycle`, `bundle_run_admissions` |
| Requests and ownership | `engine_requests`, `run_owners` |

What changed from Centurion's core tables:

| Centurion | Engine | Why |
|---|---|---|
| `run_control_outcomes.rpc_request_id` → `rpc_requests` | `engine_request_id` → `engine_requests` | [ADR-0002](adr/0002-engine-owned-request-idempotency.md) |
| `bundle_run_admissions.rpc_request_id`, and a trigger matching the ledger's principal | `engine_request_id`, and a trigger matching `engine_requests.scope` | ADR-0002 |
| `interactions.session_id` → `agent_sessions`, checked by a lineage trigger | `requester_ref`: opaque, nullable, no foreign key | [ADR-0003](adr/0003-generic-run-ownership.md) |
| A trigger keeping bundle-admitted runs out of `console_run_links` | `run_owners`, whose owners of one run share one `lineage_kind` | ADR-0003 |
| (none) | `engine_requests`, `run_owners` | ADR-0002, ADR-0003 |

### `engine_requests`

One row per engine operation admitted with an idempotency key: `scope` and
`request_key` (unique together), the `operation` (`run.start`,
`bundle.start`, `run.control` or `interaction.answer`), the
`operation_digest`, and the outcome. `status` is `running` only inside the
admitting transaction; a committed row is `completed` with an `outcome_ref`
(and, for `interaction.answer`, an `outcome_kind` of `answered` or
`achieved`), or `failed` with an `error_code` and `error_message`.

### `run_owners`

Who may control a run and answer its interactions. A row names the run, a
`principal`, an opaque `lineage_kind` and an optional `lineage_ref`. A
request that names a `lineage_ref` matches only rows with that ref; a request
that names none matches only rows without one. The two are never tried one
after the other. Owners of one run share one `lineage_kind`, and rows are
immutable.

## Consumers

- Consumer tables may reference engine tables. Engine tables never reference
  consumer tables.
- Consumers write engine tables only through engine operations
  ([ADR-0004](adr/0004-composable-engine-transactions.md)).
- The read-only subset of this schema that consumers may query is defined
  with Centurion's move onto the engine (P5); until then, nothing outside the
  engine reads these tables.
