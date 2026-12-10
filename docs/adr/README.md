# Architecture decision records

Use an ADR for a decision that changes ownership, public contracts,
dependency direction, platform support, or another lasting constraint. In
this engine that always includes:

- the durability or replay model;
- the SQLite schema's architectural invariants;
- the Lua host surface or sandbox policy (every new capability lands on a new
  engine version);
- the coroutine, executor or store concurrency topology;
- the public API consumers build on;
- a dependency outside the [vendoring convention](../dependencies.md).

Engine ADRs are numbered from 0001 in this repository. Centurion's ADRs
(0001 to 0057 at `b98cb4aa`) keep their own numbers; when an engine ADR
carries over a Centurion decision, it links the original as `Centurion ADR-NNNN`.

## Index

| ADR | Title | Status |
|---|---|---|
| [0001](0001-conventions-naming-and-public-dependencies.md) | Conventions, naming and public dependencies | Accepted |
| [0002](0002-engine-owned-request-idempotency.md) | Engine-owned request idempotency | Accepted |
| [0003](0003-generic-run-ownership.md) | Generic run ownership | Accepted |
| [0004](0004-composable-engine-transactions.md) | Composable engine transactions | Accepted |
| [0005](0005-engine-schema-ownership-and-sqlite-layer.md) | Engine schema ownership and the SQLite layer | Accepted |
| [0006](0006-consumer-registered-builtin-workflows.md) | Consumer-registered built-in workflows | Accepted |
| [0007](0007-lua-v5-standard-library-and-json.md) | `lua-5.5-v5`: a safe standard library and JSON values | Accepted |
| [0008](0008-regular-expressions-over-re2.md) | Regular expressions in the sandbox, over RE2 | Accepted |
| [0009](0009-runtime-scheduling-policies.md) | Scheduling policies in the engine | Accepted |
| [0010](0010-claim-only-served-activities.md) | Workers claim only the activities they serve | Accepted |
| [0011](0011-deterministic-table-iteration-on-v5.md) | Deterministic table iteration on `lua-5.5-v5` | Accepted |
| [0012](0012-consumer-run-budgets.md) | Consumers set a run's resource budget | Accepted |
| [0013](0013-settled-waits-read-on-the-scheduler-thread.md) | A settled wait reads its run on the scheduler's thread | Accepted |
| [0014](0014-shared-engine-daemon.md) | A shared engine daemon: transport, principals and remote activity workers | Accepted; principal format superseded by 0027 |
| [0015](0015-child-workflows-and-fan-out.md) | Child workflows and fan-out | Accepted |
| [0016](0016-stop-returns-interrupted-evaluations.md) | Stopping the scheduler returns the runs it interrupted | Accepted |
| [0017](0017-claim-only-what-a-lane-can-take.md) | A claim takes only what its type's limit has room for | Accepted |
| [0018](0018-evaluation-leases.md) | Evaluation leases on runs | Accepted |
| [0019](0019-intent-gates-dispatch.md) | An intent gates dispatch for handlers that declare one | Accepted |
| [0020](0020-call-options-and-failures-as-values.md) | Retry policy and timeouts per call, and activity failures as values | Accepted |
| [0021](0021-durable-timers.md) | Durable timers | Accepted |
| [0022](0022-signals.md) | Signals | Accepted |
| [0023](0023-deduplicated-starts-and-exclusive-keys.md) | Deduplicated starts and exclusive keys | Accepted |
| [0024](0024-proven-overruns-settle-in-full.md) | A proven outcome settles its actual size, marked as an overrun | Accepted |
| [0025](0025-consumer-binaries-share-the-engine-commands.md) | Consumer binaries share the engine's commands | Accepted |
| [0026](0026-on-demand-daemon-and-idle-retirement.md) | An on-demand daemon that retires when idle | Accepted (2026-12-10) |
| [0027](0027-own-uid-callers-are-principals-by-scope.md) | A daemon's own-uid callers are principals by scope | Accepted |
| [0028](0028-remote-workers-through-proxy-handlers.md) | Remote workers are served through proxy activity handlers | Accepted |
| [0029](0029-lua-modules-frozen-with-the-run.md) | Workflows load Lua modules, frozen with the definition | Accepted |
| [0030](0030-capabilities-and-grants-on-the-run.md) | Capabilities: a native interface the host implements, and grants on the run | Accepted |
| [0031](0031-lua-activities-over-capabilities.md) | Lua activities over capabilities, retried call by call | Accepted; built |
| [0032](0032-the-effect-log.md) | The effect log: every capability call, recorded beside the history | Accepted |
| [0033](0033-the-engine-boundary.md) | The engine boundary: nothing specific to AI | Accepted (2026-12-07; records a decision of 2026-12-05) |
| [0034](0034-read-only-embedded-transport.md) | Read-only embedded transport | Accepted (2026-12-07) |
| [0035](0035-inspect-installed-bundle-source.md) | Inspect installed bundle source | Proposed |
| [0036](0036-calling-run-provenance-in-capability-context.md) | Calling run provenance in the capability context | Accepted (2026-12-08) |


The first consumer was called herdr-prompter until 2026-12-01 and is now
[impulsor](https://github.com/locusipse/impulsor) (binary
`impulsor`, activities `impulsor.<name>@1`). Accepted ADRs keep the old name
as written.

## Add or supersede a decision

1. Copy the [template](template.md) to the next unused `NNNN-short-title.md`
   and add it to the index with status **Proposed**.
2. State the problem, the decision, the important trade-offs, and its
   consequences. Link the affected modules and the PR.
3. Mark it **Accepted** once the owner adopts it. Accepted ADRs are not
   edited: to replace one, add a new record, mark the old one
   **Superseded by NNNN**, and link the two.
