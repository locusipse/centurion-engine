# ADR 0022 — Signals

**Status** · Proposed

## Context

Both consumers need to deliver an outside event to a run that is already
going ([use cases](../use-cases.md), shape S12):

- **Centurion** has webhooks, and Planar has triggers, that act on a
  running workflow.
- **media-vault** asks a face scan to "run once more" when new photos
  arrive mid-scan.

Durable timers ([ADR-0021](0021-durable-timers.md)) give a debounce its
deadline, but not the other half, "or until the next event". They also
left out cutting a sleep short from outside, because that needs signals.

What the engine has:

- **Interactions** are the only outside input to a run. They are a question
  the run asks: an answer settles one pending interaction, and only while
  the run waits on it.
- **Every command write is fenced on the run's history sequence**
  (`last_event_sequence`). A run being evaluated would lose its next command
  to a `conflict` if anything else appended to its history meanwhile.
- **Outside writes already have a pattern.** Run control and interaction
  answers are authorized by the run's owners ([ADR-0003](0003-generic-run-ownership.md))
  and made idempotent by a request key in the engine's request ledger
  ([ADR-0002](0002-engine-owned-request-idempotency.md)).

The Lua surface, the run state machine, the schema and the consumer API all
change, so this needs an ADR.

## Decision

Signals are delivered to a per-run **inbox**, outside the run's history. A
new engine version, **`lua-5.5-v9`** (`host_api::durable_v9`), a superset of
v8, adds **`workflow.receive`**, which consumes them in order. Only
consumption is recorded in history, because consumption is what replay must
reproduce.

### Sending

```cpp
signal_repository::send(signal_request{
    .lineage_ref_ = ..., .run_id_ = ..., .name_ = "photos.added", .payload_json_ = R"({"count":12})",
    .request_ = request_identity{.scope_ = principal, .key_ = "webhook-8812", .operation_digest_ = ...},
    .sent_at_ = now})
```

- **Authorization and retries.**
  - Only an owner of the run may send to it, the same check as run
    control.
  - The request key makes sending idempotent: a retry with the same key
    and content replays the first outcome. The same key with different
    content is refused.
- **Bounds and refusals.**
  - **Name:** 1 to 128 bytes of letters, digits, `.`, `:`, `_` and `-`.
  - **Payload:** valid JSON, at most 64 KiB.
  - **Inbox:** at most 1,000 unconsumed signals per run; past that a send
    is refused `resource_exhausted`.
  - **Ended runs:** a send to a run that has ended is refused
    `invalid_state`.
- **What a send writes.**
  - It always inserts a row in `workflow_signals`, with the run's next
    **delivery ordinal**. That gives one total order per run, which
    consumption follows per name.
  - It doesn't touch the run's history or sequence, so a signal can arrive
    mid-evaluation without disturbing it.
  - **If the run waits on that name with no control intent,** the same
    transaction also delivers the signal (see Waiting, below).
- **Other entry points.**
  - The runtime exposes `runtime::signal(...)`.
  - The CLI adds `run signal <run-id> <name> [--payload JSON] [--key K]`.

### Receiving

```lua
-- Wait for the next "photos.added", for at most a minute. Returns its payload JSON, or nil when the time ran out.
local payload = workflow.receive("more", "photos.added", { timeout_ms = 60000 })
```

- **The command.** Each call takes a stable command key, as every durable
  command does, and a signal name.
  - **`timeout_ms`** is optional, 0 to 30 days. Without it, the wait is
    open-ended.
  - **`timeout_ms = 0` polls:** it takes a signal already in the inbox, or
    returns `nil` at once.
  - **Bad arguments** fail the run with `invalid_argument`, which `pcall`
    can't catch.
- **A new receive.** The evaluation stops at a new receive, and the worker
  settles it in one transaction, fenced on the run's sequence:
  - **A matching signal is in the inbox:** the worker consumes the oldest
    one, by delivery ordinal. It marks the signal consumed, records
    `signal.received` with `{command_key, name, signal_id, payload}`, and
    the run becomes runnable again.
  - **None is:** the worker records the wait in `workflow_signal_waits`,
    with its name and deadline, and records `signal.waiting`. The run moves
    to a new status, **`waiting_signal`**.
- **Waiting.** A run in `waiting_signal` leaves it in one of two ways,
  whichever commits first. The other then finds the wait already settled
  and does nothing.
  - **A matching send** consumes its signal straight away, in the send's
    own transaction.
  - **A scheduler pass** expires a due wait. It records
    `signal.timed_out`, and the run becomes runnable.

  The next deadline includes open waits. A wait whose run has a control
  intent is left alone, as a sleep is.
- **Replay.**
  - A receive must match its recorded command: the same key, the same name
    and the same `timeout_ms`. Anything else is nondeterminism.
  - It returns the recorded payload, or `nil` for a recorded timeout.
  - A receive that history shows as still waiting is invalid history, as
    for timers.
  - `expected_command_order` gains a `signal` kind.
- **Run control.**
  - **Pause** is allowed in `waiting_signal`. While a run is paused, sends
    only fill its inbox.
  - **Resume** consumes a matching signal that arrived meanwhile and makes
    the run runnable. Otherwise it returns the run to `waiting_signal`.
  - **Cancel** closes the run's open wait. Its unconsumed signals stay in
    the inbox as a record.

### Schema

Migration 0006 makes three changes:

- **It adds `workflow_signals`:**
  - columns `id`, `run_id`, `ordinal` (unique per run), `name`,
    `payload_json`, `payload_sha256`, `status`, `consumed_by_command_key`,
    `sent_at` and `consumed_at`;
  - `status` is `pending` or `consumed`;
  - an index on pending signals by run, name and ordinal.
- **It adds `workflow_signal_waits`:**
  - columns `run_id` and `command_key` (unique together), `name`,
    `timeout_at`, `status` and `signal_id`;
  - `status` is `open`, `received`, `timed_out` or `cancelled`;
  - a due index over open waits.
- **It adds `waiting_signal`** to the run statuses, by rebuilding
  `workflow_runs` and `run_control_outcomes` with the generator 0005 used.

Its down migration refuses a database with a run in `waiting_signal`.

## Consequences

- **S12 is covered,** and timers become complete:
  - **A debounce** is a receive with a timeout in a loop.
  - **A sleep that something outside can cut short** is a receive with a
    timeout and nothing else.
- **Delivery never conflicts with evaluation.** The inbox is outside the
  history, so a signal sent mid-evaluation waits there, and the next receive
  finds it. History holds only what the script consumed, in the order it
  consumed it, so replay is deterministic whenever signals arrived.
- **Order.**
  - Signals of one name are consumed in the order they were sent.
  - Across names, order follows the script's receives, not the order of
    arrival. A script that needs one stream reads one name.
- **Signals can go unread.** A signal nobody receives stays in the inbox.
  Once the run ends, it is a record of what was sent, not an error.
- **Costs.**
  - Two tables, and a third rebuild of `workflow_runs`.
  - One more scheduler step and one more query in the next deadline.
  - The send transaction does more work when a run is waiting.
- **Deferred.**
  - Receiving any of several names at once, `receive_any`.
  - Signal-with-start: start a run when none is active for a key, then
    deliver. This belongs with dedup (S13).
  - Broadcasting to many runs.
  - Queries, which read a run's state without changing it.
  - Sending a signal from one workflow to another.
  - Listing a run's inbox from the CLI, beyond a count in `run show`.

## References

- Use case S12: [docs/use-cases.md](../use-cases.md)
- [ADR-0002](0002-engine-owned-request-idempotency.md): request keys and the request ledger
- [ADR-0003](0003-generic-run-ownership.md): who may act on a run
- [ADR-0021](0021-durable-timers.md): `lua-5.5-v8`, which v9 extends, and the rebuild generator behind migration 0005
- Interactions, the closest existing outside input: `src/store/interaction.cpp`
