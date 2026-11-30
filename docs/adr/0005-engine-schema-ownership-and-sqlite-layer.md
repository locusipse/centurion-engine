# ADR 0005 — Engine schema ownership and the SQLite layer

**Status** · Accepted (owner decision, 2026-11-29; store split D4 and D5)

## Context

An engine database and a consumer's tables share one SQLite file. Centurion's
core and non-core migrations are interleaved in one series
(0001 to 0003, 0009, 0010 and 0023 to 0028 are core), recorded in one
`_sqlx_migrations` table whose migrator rejects missing or extra versions.
Seven Centurion tables have foreign keys into core tables, several triggers
join them, and 28 Centurion store methods read core tables. Both sides use
about 600 call sites of one set of SQLite helpers (`statement`,
`writer_transaction`, bind and column helpers, the store error type)
([store split map](../store-split-map.md), X9, X12, X17, X18, X20).

## Decision

**Schema.**

- The engine has its own migration series, starting at one consolidated
  `0001` with the final shape of the core tables, recorded in its own
  version table, `_engine_migrations`. The migrator takes the table name, so
  a consumer keeps its own series in the same file.
- Consumer tables may reference engine tables (the allowed direction). Engine
  tables never reference consumer tables. Because engine down-migrations and
  table rebuilds must keep consumer foreign keys valid, the rebuild procedure
  checks foreign keys across the whole file (Centurion ADR-0023).
- A documented **read-only subset** of the engine schema (tables, columns and
  status strings) is part of the consumer contract and is versioned with the
  engine schema. Consumers may read it in their own queries; writes go
  through engine operations ([ADR-0004](0004-composable-engine-transactions.md)).
  Engine query functions that take a transaction are preferred where they
  exist.

**SQLite layer.**

- The statement, transaction, binding, column and error helpers become a
  public partition, `centurion.engine.store.sqlite`, used by the engine
  store and by consumer repositories. It is not copied into consumers.
- The store error type becomes `centurion::engine::store::error`, with the
  same `code()` and `message()` surface as today's `etc::basic_error`
  alias, so call sites do not change.

## Consequences

- Centurion's P5 baseline migration marks engine `0001` as applied in
  `_engine_migrations` for existing databases and renumbers nothing in its
  own series. This is tested on a copy of a real database before merging.
- The read-only subset is a compatibility promise: changing a column in it
  needs a new engine schema version and a note to consumers.

## References

- Centurion ADR-0023 (checked deferred foreign-key rebuilds),
  `migrations/README.md`.
- [Extraction plan](../extraction-plan.md), section 3.3.
- [Store split map](../store-split-map.md), sections 2.2 to 2.4 and 3.
