# ADR 0034 — Read-only embedded transport

**Status** · Accepted (2026-12-07)

## Context

An embedded runtime may need to serve workflow history to a local viewer
while it owns and executes work. Running another scheduler against the
database would add a second writer. The existing transport lets a local
client use workflow controls as well as queries.

## Decision

The transport library exposes a read-only server option. Its handshake
advertises queries and run following. The server rejects other operations
before dispatch and refuses a remote worker hub in this mode.

The socket ownership rules and run authorization by scope from
[ADR 0027](0027-own-uid-callers-are-principals-by-scope.md) apply. The
embedding application owns the runtime, daemon lock and server lifetime.

## Consequences

A viewer can inspect live and settled state through the existing protocol.
The application decides when to listen and which local scope to configure
in the viewer. The regular daemon keeps its existing operation set.
