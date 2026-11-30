# ADR 0002 — Engine-owned request idempotency

**Status** · Accepted (owner decision, 2026-11-29; store split D1)

## Context

In Centurion, every mutating RPC is admitted exactly once through the
`rpc_requests` ledger: one `(principal, request_id)` row, written in the same
SQLite writer transaction as the domain change, so a retried request replays
its original outcome (Centurion ADR-0005). Four engine operations take part
in that directly: `workflow_repository::create_run`,
`run_control_repository::control`, `interaction_repository::answer`, and the
bundle start and refusal paths (`bundle_repository::fail_request`,
`replay_start`). They read and write `rpc_requests` themselves, key engine
rows on its id (`run_control_outcomes.rpc_request_id`,
`bundle_run_admissions.rpc_request_id`), and hard-code Centurion wire names
such as `centurion.v1.StartRunResponse`
([store split map](../store-split-map.md), X1 to X4, X13, X15, X21, X23).

The engine cannot depend on a consumer's ledger, but it must keep the
guarantee: a retried admission never runs twice, and replays its outcome.
Consumers such as herdr-prompter's CLI need the same guarantee without an RPC
layer.

## Decision

The engine owns its idempotency record.

- A new engine table, `engine_requests`, holds one row per admitted engine
  operation: `scope` (opaque; Centurion passes the principal), `key` (the
  caller's request id), `operation` (an engine operation name such as
  `run.start`, `run.control`, `interaction.answer`), `operation_digest` (the
  SHA-256 of the canonical request), the terminal `outcome` (succeeded or a
  deterministic failure, with its engine payload), and timestamps.
  `(scope, key)` is unique.
- The four operations take an optional `idempotency_key{scope, key,
  operation_digest}` and follow Centurion ADR-0005's invariant inside one
  writer transaction: insert or read the row; a different operation or digest
  is an idempotency conflict with no domain change; a terminal row replays its
  outcome with no domain change; otherwise perform the change and record the
  outcome, committing both together.
- Outcomes are engine values (an outcome kind and payload), never consumer
  wire names. A consumer maps them to its own responses.
- Engine rows that were keyed on the ledger (`run_control_outcomes`,
  `bundle_run_admissions`) reference `engine_requests` instead. The trigger
  that stopped a bundle admission from claiming a principal its request did
  not carry compares against `engine_requests.scope`.
- Authorization is still checked on every call, including replays
  ([ADR-0003](0003-generic-run-ownership.md)).

**Clarified while implementing (P2c, 2026-11-29).** A completed row may also
carry an `outcome_kind`, for operations whose replay must reproduce which of
two outcomes the first delivery had: `interaction.answer` records `answered`
or `achieved` (an identical answer was already committed), which Centurion
kept as two response types. The bundle-admission trigger checks only that
the admission's principal equals the request's scope, exactly as Centurion's
checked the ledger principal.

## Consequences

- The engine is usable without any consumer ledger, and herdr-prompter's
  `run start` and `run control` commands are safely retryable.
- Centurion keeps `rpc_requests` for its own RPCs and audit, and links each
  ledger row to the engine request it produced. Its four engine-backed RPCs
  map `(principal, request_id)` onto `(scope, key)`; the P5 migration
  backfills `engine_requests` from the existing ledger rows of those methods.
- Two records describe one Centurion request. Centurion writes its ledger
  row through the same transaction as the engine row
  ([ADR-0004](0004-composable-engine-transactions.md)), so they cannot
  disagree.

## References

- Centurion ADR-0005 (request ledger), ADR-0018 (run control), ADR-0019
  (interactions), ADR-0047 and ADR-0048 (bundle admission).
- [Store split map](../store-split-map.md), section 2.
