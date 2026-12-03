# at-most-once

A notification that must never be sent twice. The send is an `at_most_once`
activity that records its intent before sending and its outcome after, so
when its process dies, recovery can tell from that evidence what it may do.
This is shape S16 in [docs/use-cases.md](../../../docs/use-cases.md), the
shape of planar-impulsor's `send`.

```sh
make build
EXAMPLE_CRASH_AT=after-send build/debug/bin/at-most-once amo.db outbox   # exits 75; outbox has the message
build/debug/bin/at-most-once amo.db outbox 4000
# parked: activity 01a2… awaits reconciliation; not sending again          (exit 3)
```

## The send

[notify.cpp](notify.cpp), in order:

1. `publish_intent("send", ...)` commits before anything is sent.
2. The effect: a line appended to the outbox file, standing in for a
   notification service.
3. `publish_evidence("send/outcome", result, terminal = true, ...)` records
   the outcome. Its content is exactly the activity's result, because
   recovery accepts it as the result in place of the attempt that crashed.

## What recovery does after a crash at each point

Run the binary with `EXAMPLE_CRASH_AT` set to the point, then again without
it. The tests in [notify.t.cpp](notify.t.cpp) do each.

| Crash | Evidence | Next process | Outbox |
|---|---|---|---|
| none | intent, outcome | completes | one message |
| `after-evidence` | intent, outcome | accepts the recorded outcome and completes, without sending | one message |
| `after-send` | intent only | parks the send in `reconciliation_required`; the run waits (exit 3) | one message |
| `before-intent` | none | parks the send too (exit 3) | none |

The last row is a limit, not a choice: no intent means nothing can have been
sent, and `extension::reconcile` decides `retry`. But the worker marks the
attempt `dispatched` before calling the handler, and recovery acts only on
proven outcomes, so it parks the send like an ambiguous one. The gap is
recorded in the use-case document.

A parked send stays parked: no later process sends it again. Today the only
way out is to cancel the run; settling it from outside evidence (an operator
saying "it was sent") is gap G9.
