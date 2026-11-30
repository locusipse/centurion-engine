# ADR 0004 — Composable engine transactions

**Status** · Accepted (owner decision, 2026-11-29; store split D3)

## Context

Some consumer operations must commit together with engine changes. Centurion
does this today by writing core tables with its own SQL: console admission
inserts `workflow_runs`, `workflow_events` and `run_resource_budgets` without
going through `create_run` or firing the event hook (Centurion ADR-0011), and
`finish_model_attempt` writes `activities.result_json` while the activity
runs (Centurion ADR-0015). Centurion's repositories reach the connection
as `friend`s of `database`
([store split map](../store-split-map.md), X7, X8, X11, X19).

## Decision

The engine exports a transaction handle, and consumers change engine state
only through engine operations.

- `centurion::engine::store` exposes a writer transaction type that a
  consumer opens, passes to engine operations and to its own repositories,
  and commits once. Engine operations that a consumer may compose take it as
  their first parameter (`create_run(tx&, …)`, `add_run_owner(tx&, …)`,
  `checkpoint_result(tx&, activity_id, bytes)` with the activity's fence,
  and the read helpers consumers need for lineage checks).
- Engine invariants, validation and event hooks run inside those operations,
  so a composed write behaves exactly like a standalone one. Hooks fire after
  the outer commit.
- Consumers never write engine tables with their own SQL. They may read the
  documented read-only subset of the engine schema
  ([ADR-0005](0005-engine-schema-ownership-and-sqlite-layer.md)).
- The `friend` access ends. The transaction handle gives consumer
  repositories their connection.

**Clarified while implementing (P2a, 2026-11-29).** The transaction handle
is `centurion::engine::store::sqlite::writer_transaction`, which already
nests: opened inside a transaction it is a savepoint. An engine operation
that a consumer calls inside its own writer transaction therefore commits or
rolls back with it, on the same connection, without a transaction parameter.
Only the operations a consumer composes use `writer_transaction`:
`workflow_repository::create_run` and `activity_repository::checkpoint_result`
(P2b) and `run_control_repository::add_owner` (P2c). The workflow worker's own operations
(claim, heartbeat, complete, transition and so on) keep their own
`BEGIN IMMEDIATE` transactions and must not be called inside a caller's
transaction. When a composable operation runs nested, nothing is durable
until the caller commits, so it does not call the event hook; the caller
signals after its commit. The connection itself is reachable through
`database::native_handle()`.

## Consequences

- Centurion's console admission becomes one transaction that calls
  `create_run(tx&, …)` and `add_run_owner(tx&, …)` and then writes its own
  rows, so the event hook now fires for console-admitted runs too. Its model
  checkpoint calls `checkpoint_result`.
- The transaction must not suspend (Centurion's coroutine rules): it is
  opened, used and committed inside one writer-queue task.
- The engine's public API grows by the composable operations. Each one is
  documented as part of the consumer contract.

## References

- Centurion ADR-0011 (console transaction boundaries), ADR-0015 (result
  checkpoint).
- [Store split map](../store-split-map.md), sections 2.1, 2.2 and 2.4.
