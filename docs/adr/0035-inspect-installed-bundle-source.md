# ADR 0035 — Inspect installed bundle source

**Status** · Proposed

## Context

The catalog lists the workflow bundles visible to a principal. A reviewer also needs the Lua and input contract for a particular version. A working directory can change after installation.

## Decision

Expose an optional read operation on regular and read-only sockets. A principal can inspect the entry, named modules and input contract of a bundle version visible in its catalog. Repeat the visibility check on every read. Read the definition bound at install time and return one source at a time. Module names come from the frozen module map.

## Consequences

The bundle's authorized principals can read its workflow code. An unknown or retired version and an unauthorized version return the same missing-bundle response. The API returns persisted values. The original manifest formatting and entry filename are not stored.

## References

[Protocol](../protocol.md) · [Frozen Lua modules](0029-lua-modules-frozen-with-the-run.md)
