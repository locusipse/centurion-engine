# ADR 0019 — An intent gates dispatch for handlers that declare one

**Status** · Proposed

## Context

An `at_most_once`, `reconcilable` or `unsafe` activity must not be repeated
once its effect may have started. The engine reads two durable facts to
decide whether an interrupted attempt may run again:

- the attempt's `dispatch_state`, which the activity worker sets to
  `dispatched` *before* it calls the handler (`execute`, in
  `src/activity/activity.cpp`);
- the attempt's effect evidence, in which an admitted `intent` record is a
  handler's permission to start its effect (`evidence_publisher::publish_intent`,
  in `src/extension/`).

When a lease expires, `activity_repository::recover_expired`
(`src/store/activity.cpp`) returns a non-repeatable activity to `pending`
only if its attempt is still `not_dispatched` and has no admitted intent:

```cpp
retryable = !proven_outcome && (repetition_is_safe || (dispatch == not_dispatched && !admitted_effect));
```

Because the worker always records `dispatched` first, that branch never
applies to an attempt a handler was called for. A handler that crashes
*before* it publishes its intent is parked in `reconciliation_required`, and
its run waits, although nothing can have started. `extension::reconcile`
reads the same evidence and decides `retry` ("no intent was admitted, so no
effect can have started"), but the runtime's reconciliation step only acts on
`accept_completion`, so the `retry` is counted as awaiting and ignored. A
handler failure before the intent goes the same way: `fail` with a retry
time parks a `dispatched` non-repeatable attempt instead of arming its timer.

The at-most-once example pins this as a limit
([its README](../../src/examples/at-most-once/README.md), the
`before-intent` row), and [use cases](../use-cases.md) records it as a gap
(S16).

The worker records `dispatched` first for a reason. Publishing an intent is a
protocol a handler *may* follow; nothing makes it. A handler that never
publishes one can start its effect at any point, so for it a missing intent
proves nothing, and treating it as proof would repeat a real effect. Any fix
has to know which handlers follow the protocol.

Two shapes were considered:

1. **Act on `reconcile`'s `retry`.** Recovery parks the activity as today,
   and the reconciliation step moves a parked activity with no admitted
   intent back to `pending`. It still needs to know the handler follows the
   protocol, adds a park-then-unpark hop with its own events, and leaves a
   failure before the intent parked.
2. **Record `dispatched` when the intent commits.** For a handler that
   follows the protocol, the worker leaves the attempt `not_dispatched`, and
   publishing an admitted intent moves it to `dispatched` in the same
   transaction. The existing recovery and failure rules then decide
   correctly, with no new path.

This changes the durability model, so it needs an ADR first.

## Decision

Take shape 2.

- **A registration declares the protocol.** `activity::activity_registration`
  gains `intent_before_effect_` (default `false`). Setting it promises that
  the handler starts no effect before `publish_intent` has returned an
  admitted record, and starts none when it can't publish one. The extension
  layer's `activity_descriptor` gains the same field, and its adapter copies
  it into the registration it builds. It only changes anything for
  non-repeatable effects; `pure` and `idempotent` are retried either way.
- **The worker doesn't record `dispatched` for such a handler.** In
  `activity_worker::execute`, a registration with `intent_before_effect_`
  and a non-repeatable effect skips the `record_dispatch(dispatched)` call
  and calls the handler with the attempt `not_dispatched`. Every other
  registration keeps today's order.
- **An admitted intent records the dispatch.** `publish_effect_record`, when
  it admits an `intent`, also moves the attempt from `not_dispatched` to
  `dispatched` in the same transaction. The dispatch guard already allows
  that edge, and an attempt already `dispatched` is left as it is, so this
  holds for every attempt, declared or not.
- **Recovery and failure are unchanged.** With the dispatch state now
  recording what happened:
  - a crash before the intent finds `not_dispatched` and no intent, and the
    activity returns to `pending`, as the rule above already says;
  - a crash after the intent finds `dispatched` and an admitted intent, and
    parks, as today;
  - a failure before the intent with a retry time arms the retry timer,
    because `fail` already treats `not_dispatched` as safe to retry.
- **The engine doesn't police the promise.** It can't see a handler's side
  effects. A handler that declares the protocol and starts an effect before
  its intent commits can have that effect repeated. The declaration's
  documentation says so.

## Consequences

- A declared non-repeatable handler that crashes or fails before its intent
  is retried rather than parked, so its run keeps moving without an
  operator. The at-most-once example declares it, and its `before-intent`
  row changes from "parks the send" to "retried; sent once".
- No schema change: `dispatch_state` and the effect evidence already hold
  the facts, and the change is to when the worker writes one of them.
- The retry spends an attempt against the run's `attempt_ceiling`, as any
  retry does.
- An undeclared handler behaves exactly as today. A consumer has to opt in
  per activity type, and a wrong declaration is a consumer bug the engine
  can't detect.
- `extension::reconcile` still decides `retry` for a parked activity with no
  intent. For declared handlers, recovery no longer parks such an activity.
  For undeclared ones, the `retry` stays advisory: settling a parked
  activity from evidence remains gap G9.
- Tests to add with the implementation:
  - a store test that an admitted intent moves a `not_dispatched` attempt to
    `dispatched`;
  - recovery of a declared `at_most_once` attempt with no intent returning
    to `pending`;
  - the same with an intent parking;
  - a failure before the intent arming its retry;
  - the example's `before-intent` case, sending once.

## References

- `src/activity/activity.cpp` (`activity_worker::execute`),
  `src/store/activity.cpp` (`recover_expired`, `fail`,
  `publish_effect_record`), `src/extension/extension.cpp` (`reconcile`,
  `reconcile_recovered_activities`, the activity adapter).
- [At-most-once example](../../src/examples/at-most-once/README.md) and
  [use cases](../use-cases.md), S16.
- Gap G9 in the [extraction plan](../extraction-plan.md): settling an
  ambiguous effect from outside evidence, which this ADR doesn't address.
- [ADR-0010](0010-claim-only-served-activities.md): what a worker claims.
