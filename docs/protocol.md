# The daemon protocol

The contract between the engine daemon and its callers
([ADR-0014](adr/0014-shared-engine-daemon.md)). Callers in any language
implement it from this page. The golden frames in
[`src/libs/wire/testdata/golden/`](../src/libs/wire/testdata/golden/) pin the
encoding, and a client should check itself against them.

**Status, 2026-12-05.** The framing, handshake and envelope are built in
`centurion.engine.wire`. `centurion-workflow serve` serves the read side
(`centurion.engine.transport`): `run.get`, `run.list`, `run.follow` and
`activity.pending`. `centurion.engine.client` is the C++ client, and the
shared-daemon example follows runs with it. Mutations, client mode and remote
workers come in ADR-0014's rollout phases 2 and 3.

## Connecting

The daemon listens on a Unix domain socket, `<database>.sock` by default. The
socket is owner-only: a peer whose uid isn't the daemon's is closed before a
byte is read.

## Frames

Each frame is a 4-byte unsigned big-endian length, then that many bytes of
one UTF-8 JSON object.

- A frame is at most 8 MiB by default. The daemon announces its limit in
  `welcome`, and it can be configured up to 64 MiB.
- An oversized or unparsable frame ends the connection. The daemon sends a
  final `error` frame of code `protocol` first.

## Handshake

The first client frame must be `hello`:

```json
{"type":"hello","protocols":[1],"client":"mediavault/3.2","scope":"app"}
```

| Field | Required | Meaning |
|---|---|---|
| `protocols` | yes | the versions the client speaks |
| `client` | no | the client's name and version, for logs |
| `scope` | no, default `default` | 1 to 64 of `a-z`, `0-9`, `.`, `_` and `-` |

The daemon answers with the highest version both speak:

```json
{"type":"welcome","protocol":1,"engine":"0.1.0","principal":"unix:501:app","ops":["run.get","run.list","run.follow","activity.pending"],"limits":{"max_frame_bytes":8388608,"max_in_flight":64}}
```

Or, when no version is shared, it sends this and closes:

```json
{"type":"error","code":"unsupported_protocol","message":"no common protocol version","details":{},"supported":[1]}
```

Any other first frame closes the connection.

**The principal** is `unix:<uid>:<scope>`. It comes from the socket's peer
credentials and the scope in `hello`, never from a request. A principal sees
only the runs it owns. A run it doesn't own is `not_found`, the same answer
as a run that doesn't exist.

## Messages

After the handshake, every frame has a `type`:

| Type | From | Fields | Meaning |
|---|---|---|---|
| `request` | client | `id`, `op`, `args` | one operation; `id` is an unsigned integer the client chooses, unique among its open requests; `args` is an object, `{}` when omitted |
| `response` | daemon | `id`, then `result` or `error` | the answer to a unary request |
| `event` | daemon | `id`, `data` | one item of a stream opened by request `id` |
| `end` | daemon | `id`, `reason`, `cursor` | a stream ended: `terminal`, `cancelled`, `lagging` or `shutdown`, with the cursor to resume from |
| `cancel` | client | `id` | stop the stream or long poll opened by request `id` |
| `error` | daemon | `code`, `message`, `details` | a connection error; the daemon closes after it |

Requests are multiplexed. A connection may have up to `max_in_flight` open at
once, and responses may come back in any order.

An `error`, in a response or as a frame, is
`{"code", "message", "details"}`. `details` is an object. The codes are:

| Code | Meaning |
|---|---|
| `invalid` | the request is malformed: an unknown op, an unknown or missing arg, a bad value |
| `not_found` | the thing named doesn't exist, or the principal may not see it |
| `conflict` | a request key was reused for another request, or state changed underneath it |
| `fenced` | a worker's lease is no longer current |
| `resource_exhausted` | a limit was reached, such as too many requests in flight |
| `unavailable` | the daemon can't serve now, such as while it is stopping |
| `unsupported` | the operation exists in the protocol but not in this daemon |
| `protocol` | the connection broke the protocol; it is closed |
| `internal` | the daemon failed |
| `unsupported_protocol` | no version in `hello` is one the daemon speaks |

A client reads a code it doesn't know as `internal`.

## Evolution

- Within protocol 1, either side may add fields to the messages it sends. A
  receiver ignores fields it doesn't know.
- A request's `args` are closed: each operation refuses an unknown arg as
  `invalid`, so a typo is never silently ignored.
- A new operation is additive. A client discovers it from `ops` in
  `welcome`.
- Anything else is protocol 2, offered alongside 1 for at least one release.

## Operations

Each operation's args are closed: an arg not listed is `invalid`. Runs,
events and activity groups are encoded as below.

**A run:**

```json
{"id":"…","definition_id":"…","root_run_id":"…","parent_run_id":null,"status":"waiting_signal",
 "last_event_sequence":4,"input":{},"result":null,"error":null,
 "created_at":"2026-12-05T21:39:19.771Z","updated_at":"2026-12-05T21:39:19.902Z"}
```

`status` is one of `pending`, `runnable`, `running`, `waiting_activity`,
`waiting_retry`, `waiting_user`, `waiting_children`, `waiting_timer`,
`waiting_signal`, `paused`, `suspended`, `completed`, `failed`, `cancelled`
and `nondeterministic`. `input`, `result` and `error` are JSON values.

**An event:** `sequence`, `id`, `type` (such as `workflow.completed`),
`command_key`, `activity_id`, `interaction_id`, `causation_event_id`,
`correlation_id`, `payload` (a JSON value) and `created_at`.

**An activity group:** `type`, `effect`, `contract_id`, `served` (whether
this daemon can run them), `served_by` (`in_process`, or null when nothing
serves them; `worker` comes with remote workers), `activities`, `runs` and
`oldest_created_at`.

### `run.get`

| Arg | Required | Meaning |
|---|---|---|
| `run_id` | yes | the run |

Result: `{"run": <run>, "activities": [<group>…]}`, the run and its pending
activities. A run the principal doesn't own is `not_found`. Pending
interactions are added with `interaction.list`, in phase 2.

### `run.list`

| Arg | Required | Meaning |
|---|---|---|
| `status` | no | `all` (the default), `live` (not ended), or one run status |
| `after` | no | the `next` of the previous page |
| `limit` | no, default 100 | 1 to 1,000 |

Result: `{"runs": [<run>…], "next": <run id or null>}`, the principal's runs,
newest first. `next` is set when the page is full. An `after` that isn't one
of the principal's runs is `invalid`.

### `run.follow`

| Arg | Required | Meaning |
|---|---|---|
| `run_id` | yes | the run |
| `after_sequence` | no, default 0 | the cursor: events after this sequence |
| `until_settled` | no, default true | end the stream once the run is settled |

A stream. The daemon sends each event after the cursor as an `event`, in
sequence order, then each new event as it commits. A run the principal
doesn't own is a `not_found` response, and no stream opens.

The stream ends with an `end` whose `cursor` is the last sequence sent:

| `reason` | When |
|---|---|
| `terminal` | with `until_settled`, the run is settled: ended, or waiting on something outside the engine (an answer, a resume) |
| `cancelled` | the client sent `cancel` |
| `lagging` | more than 1,024 events were queued for a client that isn't reading |
| `shutdown` | the daemon is stopping |

To resume, follow again with `after_sequence` set to the cursor. Nothing is
lost.

### `activity.pending`

| Arg | Required | Meaning |
|---|---|---|
| `run_id` | no | only this run's activities |

Result: `{"groups": [<group>…]}`, pending and retry-waiting activities
grouped by type, effect and contract, unserved first. With `run_id`, a run
the principal doesn't own is `not_found`. Without it, the groups count every
run's activities, and name no run.

### Later operations

| Op | Rollout phase |
|---|---|
| `bundle.list`, `run.start_bundle`, `run.start_script`, `run.pause`, `run.resume`, `run.cancel`, `interaction.list`, `interaction.answer` | 2, mutations |
| `worker.register`, `activity.claim`, `activity.heartbeat`, `activity.evidence`, `activity.complete`, `activity.fail` | 3, remote workers |
