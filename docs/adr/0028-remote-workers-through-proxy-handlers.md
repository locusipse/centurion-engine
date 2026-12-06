# ADR 0028 — Remote workers are served through proxy activity handlers

**Status** · Accepted (2026-12-05)

## Context

[ADR-0014](0014-shared-engine-daemon.md#remote-activity-workers) lets a
worker in another process serve activity contracts over the daemon's socket:
it registers what it serves, claims attempts with a long poll, heartbeats,
publishes evidence, and completes or fails each attempt under a fence. It
specifies the wire protocol, not how the daemon settles a remote attempt.

The in-process activity worker already settles attempts, and most of what
it does is subtle and easy to get wrong twice:

- the `activity.completed` and failure event payloads;
- retry delays from the call's policy ([ADR-0020](0020-call-options-and-failures-as-values.md));
- budget refusals and result reservations ([ADR-0012](0012-consumer-run-budgets.md));
- dispatch records and intent gating ([ADR-0019](0019-intent-gates-dispatch.md));
- attempt and activity timeouts;
- control stops (pause, cancel) and late outcomes;
- parking an unresolved unsafe effect for reconciliation.

The transport could call `claim_next`, `heartbeat`, `complete` and `fail` on
the store itself, but it would have to repeat all of that, and the two
copies would drift.

## Decision

**A remote contract is an extension whose handler is a proxy.** The daemon
registers each contract from `--remote-contracts` in its
`extension::registry`, like any in-process extension, with a factory whose
handler hands the attempt to a connected worker and waits for its answer.
The in-process worker claims, dispatches, heartbeats and settles the attempt
as it does for any handler. The wire protocol stays as ADR-0014 specifies:

- `activity.claim` returns attempts that proxy handlers are waiting to hand
  out, up to the worker's `max`.
- `activity.heartbeat` keeps the worker's attempt alive. A worker that
  doesn't heartbeat within the lease duration has lost it. The answer says
  `stop` when the attempt's cancellation token has fired (pause or cancel).
- `activity.evidence` publishes through `extension::evidence_publisher` on
  the attempt's claim, on the scheduler's thread.
- `activity.complete` and `activity.fail` resolve the proxy handler with the
  result, and the worker settles it.
- An attempt the proxy no longer holds (settled, timed out, stopped, or
  handed out to a worker that has since disconnected) is `fenced`.

Two additions to the activity API make this work, and both are useful to
any handler:

1. **A registration's capacity can change at run time.**
   `activity_registration::capacity_`, when set, is read each time the
   worker lists what it serves. At 0 the type isn't served, so its
   activities stay pending, `waiting_activity` with the `blocked` reason
   naming the type ([ADR-0010](0010-claim-only-served-activities.md)).
   Above 0, it caps `max_running_` (ADR-0017). A proxy's capacity is the
   attempts its connected workers have asked for plus those they hold, so
   the daemon claims only what a worker will take. `extension::registry`
   passes a capacity given at registration on to the registration `adapt`
   builds.
2. **A handler can give an attempt up.** `execution_status::abandoned`
   means the handler doesn't know what happened. The worker releases the
   attempt's lease without settling it, and the next pass's recovery
   applies the effect-class rules to it, as it would to an expired lease:
   it repeats a safe effect, and parks an unsafe one for reconciliation. A
   proxy returns it when its worker's connection drops, or when the worker
   stops heartbeating. This is ADR-0014's "a dropped connection expires its
   leases at once".

## Consequences

- Remote and in-process attempts are settled by one piece of code, so a
  remote worker gets budgets, retries, timeouts, intent gating, control
  stops and reconciliation unchanged, and so does any future transport.
- A remote attempt holds an in-process worker slot while it runs, so it
  counts against the daemon's activity limit
  (`daemon_policy::limits_.activities_`). A daemon serving many remote
  attempts at once needs that limit raised.
- The store lease is the daemon's. It stays alive while the worker's
  heartbeats keep the proxy waiting, and it isn't the worker's to extend
  directly. `lease_expires_at` in a claimed attempt is the worker's
  deadline to heartbeat.
- An `abandoned` result is only as safe as recovery is. Recovery already
  handles expired leases this way, so nothing new is decided there.

## References

- [ADR-0014](0014-shared-engine-daemon.md), remote activity workers.
- [ADR-0010](0010-claim-only-served-activities.md),
  [ADR-0017](0017-claim-only-what-a-lane-can-take.md),
  [ADR-0019](0019-intent-gates-dispatch.md),
  [ADR-0020](0020-call-options-and-failures-as-values.md).
- `src/activity/` (`capacity_`, `abandoned`), `src/extension/` (the capacity
  passed through `adapt`), `src/transport/` (the proxies and the worker
  operations).
