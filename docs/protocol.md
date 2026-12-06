# The daemon protocol

The contract between the engine daemon and its callers
([ADR-0014](adr/0014-shared-engine-daemon.md)). Callers in any language
implement it from this page. The golden frames in
[`src/libs/wire/testdata/golden/`](../src/libs/wire/testdata/golden/) pin the
encoding, and a client should check itself against them.

**Status, 2026-12-05.** The framing, handshake and envelope are built in
`centurion.engine.wire`. No daemon serves them yet: the transport, the
operations and the C++ client come next (ADR-0014 rollout phase 1). The
operations section lists what protocol 1 will serve, and it changes as they
are built.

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

What protocol 1 will serve
([ADR-0014](adr/0014-shared-engine-daemon.md#operations-protocol-1)). None is
served yet. Each one gets its args, result and errors here when it is built.

| Op | Rollout phase |
|---|---|
| `run.get`, `run.list`, `run.follow`, `activity.pending` | 1, the read side |
| `bundle.list`, `run.start_bundle`, `run.start_script`, `run.pause`, `run.resume`, `run.cancel`, `interaction.list`, `interaction.answer` | 2, mutations |
| `worker.register`, `activity.claim`, `activity.heartbeat`, `activity.evidence`, `activity.complete`, `activity.fail` | 3, remote workers |
