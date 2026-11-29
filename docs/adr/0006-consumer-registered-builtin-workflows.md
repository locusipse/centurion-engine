# ADR 0006 — Consumer-registered built-in workflows

**Status** · Accepted (owner decision, 2026-11-29; store split D6)

## Context

Centurion's store defines Centurion's own built-in workflows: the IDs in
`centurion.identity`, the frozen definitions of `interactive.chat.turn`
(v1 to v3) and `builtin.workflow-agent` (v1 and v2), and `builtin.fake-echo`.
Three `ensure_*` functions reconcile them at startup: insert if absent, verify
if present, refuse drift (Centurion ADR-0022). They use only the public
`workflow_repository` API. No engine-side store, workflow, Lua, activity or
extension code uses the constants
([store split map](../store-split-map.md), X24 and section 2.5).

## Decision

- Built-in workflows belong to their consumer. The constants, the frozen
  definitions and the `ensure_*` functions move to Centurion, together with
  `centurion.identity`.
- The engine provides one generic operation,
  `workflow_repository::reconcile_builtin(definition)`: insert if absent,
  accept if byte-identical, refuse drift. Frozen older versions are
  registered too, so their histories still replay. Bundle installation's
  identical-content check uses the same comparison.
- A consumer registers its built-ins at startup through the runtime
  composition.
- `builtin.fake-echo` is not an engine built-in. A trivial definition for the
  engine's tests and CLI sample is a test fixture.

## Consequences

- The engine knows no consumer's workflows. herdr-prompter can register its
  own built-ins the same way, although it ships bundles instead.
- Centurion's migrations that hard-code built-in IDs in triggers stay in
  Centurion's series.

## References

- Centurion ADR-0022 (versioned built-in workflow evolution).
- [Store split map](../store-split-map.md), section 2.5.
