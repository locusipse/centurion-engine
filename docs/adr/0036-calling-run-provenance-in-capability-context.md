# ADR 0036 — Calling run provenance in the capability context

**Status** · Accepted (2026-12-08)

## Context

A capability sees a call through its `capability_context`: the run, the
activity, the attempt, the position, a cancellation token and a deadline
([ADR-0030](0030-capabilities-and-grants-on-the-run.md)). It cannot tell which
tree of runs the call belongs to, nor what code the run executes. A host
capability needs both for ordinary, generic reasons:

- **A resource per tree of runs.** A capability that keeps one scratch
  directory, connection or lease for a whole execution tree must name it by the
  root run. A child run has its own id, so `run_id_` alone gives each child a
  separate resource.
- **Admission by provenance.** A definition enters the engine as a built-in, an
  operator's installed file, a generated script or an import
  (`workflow_origin`). A capability that does something an unreviewed script
  must not do can refuse a call unless the definition that executes it and the
  definition that fixed the run's grants are both installed ones. The grant
  policy cannot decide this: it sees only the principal and the requested
  grants of a root start ([ADR-0030](0030-capabilities-and-grants-on-the-run.md)
  §2), and a script and a bundle can ask for the same grants. The executing
  definition alone is not enough: a child run and a run started with
  `workflow.start` hold what their parent holds, so a script that chooses a
  grant and its limits can run an installed bundle under them, and that bundle's
  calls report an installed definition.

media-vault, a Swift application with no AI in it, would use the same two
facts: a library scan's capability that holds one open index per scan tree, or
a capability that mutates the file system only for an installed bundle. So the
change passes the [engine-boundary test](0033-the-engine-boundary.md). Without
it a consumer can only encode the root or the origin in each call's input,
which the workflow's author controls and can forge.

The engine already holds both facts. A run's projection has its `root_run_id_`,
and its frozen definition has its name, version, source digest and origin.
`attempt_calls` is built, per attempt, in `runtime::internals::calls_for`, which
already reads the run's grants from the same store.

## Decision

`capability_context` gains three fields, and `attempt_scope` gains the same three
from which `attempt_calls` fills them:

- `root_run_id_`: the id of the root of the run's tree. A root run's own id.
  A child run, and a run continued as new (the store records the link; the
  Lua verb is not built), carry their root's id. A run started
  with `workflow.start` is detached ([ADR-0015](0015-child-workflows-and-fan-out.md)) and is a
  root of its own: its `root_run_id_` is its own id.
- `caller_`, a `caller_definition`: `definition_id_`, `name_`, `version_`,
  `source_sha256_` and `origin_` (a `store::workflow_origin`) of the definition
  the run executes.
- `granted_by_`, a `caller_definition` of the same shape: the definition of the
  run whose start fixed the grants and their limits. A bundle run's grants come
  from its manifest and a script run's from its start request, so for a root run
  it is the root's own definition. A child run and a continued run hold their
  root's grants, so the root's definition grants them. A run started with
  `workflow.start` is a root of its own but holds a subset of its starter's
  grants, so its grantor is its starter's: the engine follows `started_by`
  through every start until a run nobody started, and reports that run's
  definition. A script cannot launder its grants through an installed bundle,
  by `workflow.child`, `workflow.start` or a chain of them.

`runtime::internals::calls_for` reads the run's projection, its definition and
the lineage that fixed its grants from the workflow repository, on the executor
where it already reads the grants, and fails as it does when the grants can't be
read (`store`, so the attempt fails `effect_log_unavailable`, retryable). The
walk reads the run's root, then the run that started it, if any
(`workflow_repository::started_by`, a read of the existing
`started_by_run_id` column), and repeats from that run's root. Nothing is cached
across attempts, so a capability never sees a stale origin.

A `caller_definition` nobody filled, such as a context a test or a host builds
directly, reads `origin_ == generated`, the least trusted origin, and empty
strings: it never passes for an installed definition. A capability that admits
by provenance allows a listed origin for both `caller_` and `granted_by_` and
refuses the rest; it does not merely deny `generated`.

What the origins do and do not say. `caller_` describes the code that executes.
`granted_by_` describes who chose the grants and their limits. Neither says who
chose the **input**: a script can start an installed bundle with any input the
bundle's contract accepts, and the bundle is trusted to handle it as it would
from an operator. A capability that must also refuse an input a script chose has
to say so in its grant limits or its own checks.

What the engine does not do:

- It does not change the `grant_policy_` signature or any grant rule. The
  fields describe the call, not the run's permission.
- It does not record the fields in the effect log, the history or the schema.
  No migration. A call's record keeps what ADR-0032 says it keeps.
- It does not decide what an origin means. That is the capability's.
- It names no model, prompt, token or tool.

An origin proves how a definition entered the engine, not that anyone reviewed
it: installing a bundle is a local command. A capability that needs review
must ask for more than `file`.

## Consequences

- A capability can scope a resource per root run and admit by provenance
  without the engine learning what either is for.
- Each attempt follows the start chain of its run: one more row read per
  `workflow.start` hop, and none for a run nobody started. A chain is as long as
  the starts the run budget admitted.
- `capability_context` and `attempt_scope` grow. A host that builds either by
  designated initializers under `-Wmissing-designated-field-initializers`
  (the engine's own tests do) must name the new fields; no capability that only
  reads a context changes.
- Each attempt reads one more run row and two definition rows (the caller's and
  the grantor's, the same row when they are one run's), and a definition
  includes its frozen source and modules. Both are the reads a replay already
  makes; the cost is small beside an attempt.
- A consumer pinned to an older engine has no fields. A consumer that wants
  them moves its pin in its own change.
- The fields are not durable: a restarted run's retried attempt reads them
  again, from the same frozen definition, so they are the same.

## References

[ADR-0030](0030-capabilities-and-grants-on-the-run.md) ·
[ADR-0031](0031-lua-activities-over-capabilities.md) ·
[ADR-0032](0032-the-effect-log.md) ·
[ADR-0033](0033-the-engine-boundary.md) ·
`src/capability/capability.cppm` · `src/runtime/runtime.cpp`
