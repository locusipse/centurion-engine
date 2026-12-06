# ADR 0014 — A shared engine daemon: transport, principals and remote activity workers

**Status** · Accepted. Its principal format (`unix:<uid>:<scope>` for the
daemon's own uid) is superseded by [ADR-0027](0027-own-uid-callers-are-principals-by-scope.md).

## Context

Two consumers need one engine process shared by several callers
([use cases](../use-cases.md), topologies H3 and H5):

- **Centurion** (`centuriond`) serves its CLI, TUI and library clients over
  loopback TCP, Unix-socket gRPC and mutual-TLS gRPC. It embeds the engine
  (P5) and keeps its own transports, so it is a reference here rather than a
  caller of what this ADR builds.
- **media-vault** is a macOS app plus CLIs (`mediavault run`,
  `mediavault worker`) that today run several equal executors over one GRDB
  database (H4). Its activities live in Swift (Core ML, AVFoundation, GRDB),
  and Swift's C++ interop can't import C++26 named modules with `import std`
  (H5).

`centurion-workflow serve` today recovers, then runs the `daemon` scheduling
policy until interrupted ([CLI](../cli.md),
[ADR-0009](0009-runtime-scheduling-policies.md)). It has no transport. The
shared-daemon trial on 2026-12-03 showed that a database is already a queue:
three caller processes started fifteen runs, and `serve` finished all of them
after noticing their writes through its 1 s fallback scan. It also found:

- callers aren't isolated: every principal's `run list --all` shows every
  caller's runs, and `--principal` is whatever the caller types;
- a caller that wants to follow a run polls, at best every fallback interval;
- a caller must open the SQLite file and link the engine, which a Swift app
  can't, and which a second user or machine shouldn't;
- concurrent `script run` calls race on installing the generated definition
  (a bug, fixed separately with a red test first; not decided here).

What the daemon still needs, in Centurion's terms (`protos/centurion/v1/run.proto`
`RunService`, `interaction.proto`, `docs/transport.md` at `b98cb4aa`):
start, get, list, follow history from a cursor (`WatchRun` with
`after_sequence`), pause, resume and cancel with a request id and an expected
event sequence, answer interactions, principals derived by the transport, and
a durable `(principal, request_id)` ledger. media-vault adds one thing
Centurion never needed: activities that run in another process, in another
language.

This changes the public consumer API, the concurrency topology and the
dependency policy's reach, so it needs an ADR.

## Decision

`serve` becomes the **engine daemon**: the single owner of run evaluation for
one database, reachable over a **Unix domain socket** that speaks a small,
versioned, **length-prefixed JSON** protocol. Callers start, read, follow and
control runs through it; **remote activity workers** claim and complete
activities through it.

### What `serve` becomes

- `centurion-workflow serve [--socket PATH] [--remote-contracts FILE]`
  opens the database, takes the **daemon lock**, recovers, starts the
  `daemon` policy and listens.
- **One daemon per database.** The lock is an exclusive advisory lock
  (`flock`) on `<database>.serve.lock`. A second `serve` on the same file
  exits 1 with `conflict: database is served by pid N`. The lock makes single
  ownership a rule, not a habit: fencing (ADR-0009, "What doesn't change")
  already keeps two evaluating processes safe, but only one can be notified
  of every commit.
- **The socket** defaults to `<database>.sock`. macOS limits a socket path to
  103 bytes; a longer default is refused with a message naming `--socket`.
- **`centurion-workflow` becomes a client when a daemon is present.** A
  command that would evaluate (`run start --wait`, `script run --wait`)
  connects to the socket when the lock is held, and follows the run there
  instead of starting its own scheduler. `--local` forces in-process
  evaluation and is refused while the lock is held. Read-only commands keep
  reading the file directly; they are always safe under WAL.
- **Consumers build their own daemon the same way.** A C++ consumer with
  in-process extensions (planar-impulsor, a future Centurion-like host) calls
  the same `transport::serve(runtime&, options)` from its own binary; the
  engine's binary is the default for consumers whose activities are all
  remote, such as media-vault.

### Transport: a Unix socket, owner-only, JSON frames

**Why a Unix socket first.** Every caller named in the use cases is on the
same machine as its database. A Unix socket gives the kernel's peer
credentials for free (no tokens to store or rotate), file-system permissions
as the first gate, and no network exposure.

**Why not gRPC and Protobuf.**

- Generated Protobuf headers don't compile inside a C++ module unit on the
  pinned toolchain; Centurion had to keep every Protobuf type in plain
  translation units behind Protobuf-free headers (`docs/transport.md`, "The
  invariant that shapes everything"). The engine is modules throughout.
- gRPC brings abseil, c-ares, BoringSSL and its own build, which the vendoring
  policy ([dependencies](../dependencies.md): release archives, committed
  under `vendor/`, no `find_package`) would carry for one listener.
- Every payload the engine stores is already canonical JSON: inputs, results,
  evidence, error documents and history `payload_json`. Protobuf would wrap
  JSON in `Struct` and convert twice. The engine already parses JSON with
  Glaze (`centurion.engine.json`).
- Swift reads JSON with `Codable` and opens a Unix socket with
  Network.framework or SwiftNIO, without a code generator.

What we give up is generated stubs and schema-checked messages. The protocol
document (`docs/protocol.md`, written with phase 1) is the contract,
golden-frame tests pin it, and a conformance test runs the C++ client against
the server on every build.

**The frame.** Each frame is a 4-byte unsigned big-endian length, then that
many bytes of one UTF-8 JSON object. Frames are at most 8 MiB by default
(`--max-frame-bytes`, up to 64 MiB). An oversized or unparsable frame ends the
connection with a final `error` frame of code `protocol`.

**The handshake.** The first client frame must be

```json
{"type": "hello", "protocols": [1], "client": "mediavault/3.2", "scope": "app"}
```

and the server answers with the highest version both speak:

```json
{"type": "welcome", "protocol": 1, "engine": "<engine version>", "principal": "unix:501:app",
 "ops": ["run.start_bundle", "run.get", "run.follow", "..."],
 "limits": {"max_frame_bytes": 8388608, "max_in_flight": 64}}
```

or `{"type": "error", "code": "unsupported_protocol", "supported": [1]}` and a
close. Any other first frame closes the connection.

**Messages.** After the handshake every frame has a `type`:

| Type | From | Fields | Meaning |
|---|---|---|---|
| `request` | client | `id`, `op`, `args` | one operation; `id` is a client-chosen unsigned integer, unique among its open requests |
| `response` | server | `id`, `result` or `error` | the answer to a unary request |
| `event` | server | `id`, `data` | one item of a stream opened by request `id` |
| `end` | server | `id`, `reason`, `cursor` | a stream ended (`terminal`, `cancelled`, `lagging`, `shutdown`), with the cursor to resume from |
| `cancel` | client | `id` | stop the stream or long poll opened by request `id` |

Requests are multiplexed: a connection may have up to `max_in_flight` open
at once, and responses may come back in any order. `error` is
`{"code", "message", "details"}`, where `code` is one of `invalid`,
`not_found`, `conflict`, `fenced`, `resource_exhausted`, `unavailable`,
`unsupported`, `protocol` or `internal`, mapped from the engine's error codes.

**Evolution.** Within protocol 1, the server may add fields to what it sends
and clients ignore fields they don't know. Request `args` are closed, as
bundle manifests are: an unknown field is `invalid`, so a typo is never
silently ignored. A new operation is additive; a client discovers it from the
`ops` list in `welcome`. Anything else is protocol 2, offered alongside 1 for
at least one release.

**Remote callers later.** Nothing in the protocol relies on the socket being
local: no file-descriptor passing, and the principal comes from the
listener's authenticator, never from a frame. A TCP listener with mutual TLS,
whose principal is the client certificate's subject, can follow as a second
listener over the same frames. It needs a TLS dependency, so it gets its own
ADR.

### Principals and isolation

- **The socket is owner-only.** Its directory is created `0700` and the
  socket `0600`. On accept, the daemon reads the peer's credentials
  (`getpeereid` on macOS, `SO_PEERCRED` on Linux) and closes the connection
  before reading a byte if the peer's uid isn't the daemon's effective uid.
- **The principal is `unix:<uid>:<scope>`.** `scope` comes from `hello`
  (`[a-z0-9._-]{1,64}`, default `default`). It separates one user's callers
  (the app, the CLI, a test) the way `--principal` does in-process today.
  The security boundary is the uid; the scope is bookkeeping, since any
  process of that uid could claim any scope. Admitting other uids, each its
  own principal, is a later option (`--allow-uid`), not part of phase 1.
- **A principal sees only the runs it owns.** `run.get`, `run.list`,
  `run.follow`, `interaction.list` and every control operation check
  `run_owners` ([ADR-0003](0003-generic-run-ownership.md)). A run the caller
  doesn't own is `not_found`, the same answer as one that doesn't exist, as
  bundle starts already do.
- **The in-process CLI gets the same rule.** `run list` filters by
  `--principal`, with or without `--all`, which fixes the trial's finding for
  direct database callers too. An operator who wants every run reads the
  file with `run export` or SQL.

### Operations (protocol 1)

| Op | Args | Result |
|---|---|---|
| `bundle.list` | none | bundles the principal may start, published versions marked |
| `run.start_bundle` | `bundle`, `version?`, `input`, `request_key`, `budget?`, `auto_resume?` | the run |
| `run.start_script` | `name`, `source`, `engine_version?`, `input`, `request_key`, `budget?` | the run |
| `run.get` | `run_id` | the run, its pending activities and pending interactions |
| `run.list` | `status?`, `after?` (a run id), `limit?` (default 100, at most 1,000) | a page of runs, newest first, and the next cursor |
| `run.follow` | `run_id`, `after_sequence` (default 0), `until_settled?` (default true) | a stream of history events in sequence order, then `end` |
| `run.pause`, `run.resume`, `run.cancel` | `run_id`, `request_key`, `expected_sequence?` | the run after the control |
| `interaction.list` | `run_id?` | pending interactions the principal may answer |
| `interaction.answer` | `interaction_id`, `answer`, `request_key` | the interaction and its outcome (`answered` or `achieved`) |
| `activity.pending` | `run_id?` | pending activities, each with whether an in-process handler or a connected worker serves it |

Plus the worker operations below. Inputs, results and answers travel as JSON
values, not strings holding JSON.

- **Follow pushes.** `run.follow` replays history after the cursor, then
  sends each new event as it commits. Commits wake it through the run
  notifier, never a poll. Each event carries its `sequence`, so a client that
  reconnects resumes with `after_sequence` and loses nothing. With
  `until_settled` the stream ends `terminal` once the run is settled
  (`runtime::settled`). A follower whose bounded queue (1,024 events by
  default) fills is ended with `lagging` and its cursor, as Centurion's
  `max_stream_output_frames_` does; it resumes from there.
- **Mutations are idempotent on `(principal, request_key)`.** Every start,
  control and answer requires a `request_key` (1 to 128 bytes) and goes
  through the engine request ledger
  ([ADR-0002](0002-engine-owned-request-idempotency.md)): a retry with the
  same request replays the first outcome, and the same key with a different
  request is `conflict`. Run starts already work this way; control and
  answer gain a required key on the transport.
- **`expected_sequence` fences control.** When given, the control applies
  only if the run's `last_event_sequence` still equals it, else `conflict`
  with the current sequence. This is Centurion's `expected_event_sequence`:
  a caller acting on what it last saw doesn't cancel a run that has moved on.

### Remote activity workers

A worker is a client that serves activity contracts: media-vault's Swift
worker process, or a second C++ process.

- **Contracts are the daemon's to accept.** `--remote-contracts FILE` lists
  the descriptors (qualified name, schema digests, effect class,
  `max_concurrent_attempts`, required capabilities) the daemon admits from
  workers, with their capability grants. At startup the daemon records them
  as contracts exactly as in-process extensions are recorded
  (`extension::record_contracts`), so a `lua-5.5-v3`+ script resolves them
  whether or not a worker is connected. A run that schedules one while no
  worker is connected waits in `waiting_activity`, and the `blocked` reason
  names it ([ADR-0010](0010-claim-only-served-activities.md)).
- **`worker.register`** `{worker, contracts: [qualified names]}` declares
  what this connection serves. Each name must be in the remote-contracts
  file, with an identical descriptor if the worker sends one; anything else
  is `invalid`. A connection registers once.
- **`activity.claim`** `{max, wait_ms}` is a long poll: it returns up to
  `max` claimed attempts, or an empty list after `wait_ms` (at most 30 s).
  Each attempt carries `activity_id`, `attempt_id`, `lease_generation`,
  `lease_expires_at`, the contract, the input, and the evidence recorded by
  earlier attempts (so a chunked activity resumes from its last checkpoint,
  shape S5). The claim is `claim_next` with `served_` set to this worker's
  `(type, effect)` pairs, so a worker never receives what it doesn't serve.
  `max` is the worker's credit; the contract's `max_concurrent_attempts` and
  the run's `activity_concurrency` still apply across all workers.
- **`activity.heartbeat`** `{activity_id, attempt_id, lease_generation}`
  extends the lease by the daemon's lease duration and answers
  `{"stop": false}`, or `{"stop": true, "reason": "cancel" | "pause"}` when the
  run's control intent asks the attempt to stop.
- **`activity.evidence`** `{fence, kind, operation_key, content}` publishes an
  intent, checkpoint or evidence record through `evidence_publisher`, with
  its idempotence: identical content repeats, changed content is refused.
- **`activity.complete`** `{fence, result, evidence?}` and **`activity.fail`**
  `{fence, error_class, message, error, retryable}` settle the attempt.
- **Fencing.** `fence` is `{activity_id, attempt_id, lease_generation}`.
  Every worker call is checked against the store's current attempt and
  generation, as in-process completions are. A worker that lost its lease
  (it stalled past expiry, or its connection dropped and recovery reissued
  the activity) gets `fenced` and must abandon the attempt; its late result
  never reaches history. Repeating an identical completion of the current
  attempt is acknowledged, so a worker may retry after a lost response.
- **A dropped connection expires its leases at once.** The daemon sets the
  session's live leases to expire now and wakes the scheduler, so recovery
  applies the effect class rules (repeat a safe activity, park an unsafe one
  for reconciliation) within one pass instead of after the lease length.

### Threads, and single ownership of evaluation

The daemon keeps ADR-0009's topology and ADR-0013's rule: while the
scheduler's thread runs, no other thread uses the runtime's connection.

- **The transport has one I/O thread** (kqueue on macOS, epoll on Linux)
  that accepts, reads and writes frames and never touches the store.
- **Reads** (`get`, `list`, `follow`, `pending`) run on a small read pool,
  each thread with its own read-only connection to the same WAL file.
- **Mutations and worker calls** are posted to the scheduler's thread as
  jobs and run there between passes, on the runtime's connection, in the
  order they arrived. A posted job is a new wake source for the `daemon`
  policy, next to the four in ADR-0009. The pass and its order don't change.
- **Push** uses the run notifier, which fires on every commit on the
  scheduler's thread; the transport turns each `(run_id, sequence)` into a
  wake for that run's followers, and the followers read on their own
  connections.
- **What stays in-process:** evaluation, admission, timers, recovery, run
  control and the store; in-process extensions; the embedding API
  (`runtime::open`, `drain`, `run_until_settled`) for H1 and H2. The
  transport adds a way in; it doesn't move any of these.

### Where it lives

- **`centurion.engine.wire`** (lib): framing, the handshake and the message
  envelope, with no workflow concepts. Server and client both use it.
- **`centurion.engine.transport`** (domain, depends on `runtime`): the
  listener, sessions, principals, the operations and the worker protocol.
- **`centurion.engine.client`** (domain, depends on `wire` and `store`'s value
  types only): a C++ client used by `centurion-workflow` in client mode and
  by the `shared-daemon` example. A Swift client package lives with its
  consumer and is checked against the same golden frames.

## Consequences

- media-vault can drop its own engine: one daemon per workspace, the app and
  CLIs as callers, and a Swift worker serving its capability clients. No
  Swift-to-C++ binding is needed.
- Callers stop opening the database to follow runs, and see events as they
  commit instead of after a fallback scan.
- Runs are private to their principal, over the socket and in the CLI.
- Control and answers become retry-safe for remote callers, and
  `expected_sequence` makes a stale cancel visible instead of destructive.
- Every activity type now has two ways to be served, so `activity.pending`
  and the `blocked` reason must say which (in-process, a connected worker,
  or neither).
- The engine owns a wire protocol and must keep protocol 1 stable. Changes
  are additive or a new version.
- Writes from processes that bypass the daemon (direct `--local` use, a
  consumer's own tables) still wait for the 1 s fallback scan.
- `engine_requests.operation` gains no new values: starts, control and
  answers already have theirs. Worker calls are fenced by lease generation,
  not by the ledger. There's no schema change in this ADR.
- Centurion is unaffected: it embeds the runtime and keeps its gRPC
  listeners, mapping them onto the same runtime calls the transport uses.

## Alternatives considered

1. **Several equal executors over one database (H4)**, as media-vault runs
   today. Each process would evaluate, admit and claim. It is safe under the
   store's fences, but every process must link the engine and register the
   same evaluators and contracts; the run notifier is in-process, so cross-
   process latency is the fallback interval; and a Swift process still can't
   link the engine. Rejected; it stays possible for C++ processes, and
   ADR-0010 keeps it from doing harm.
2. **A C ABI (`centurion_engine_c`) wrapped in a Swift package.** In-process
   and fast, but activity handlers cross as C callbacks into async Swift, the
   app owns the engine so the CLIs fall back to H4, and the C ABI becomes a
   second public API to version. Rejected for now. A C ABI over the *client*
   protocol, not the runtime, remains cheap to add later.
3. **gRPC with Protobuf**, as Centurion does. Rejected for the module,
   dependency and double-encoding reasons above.
4. **HTTP with JSON and server-sent events or WebSocket.** Familiar, but it
   needs an HTTP server and parser for a local socket, and adds nothing the
   frames above don't. It can come later as an adapter over the same
   operations.
5. **XPC.** macOS only; the engine also targets Linux.
6. **The database as the only interface.** What the trial used. It can't
   serve Swift, other users or push, so it stays an option for C++ callers
   only.

## Rollout

1. **Read side.** `centurion.engine.wire`, `docs/protocol.md`, the daemon
   lock, `serve --socket` with `hello`, `run.get`, `run.list`, `run.follow`
   and `activity.pending`; principals and isolation, including the CLI's
   `run list`. The `shared-daemon` example follows runs over the socket.
2. **Mutations.** Starts, control with `expected_sequence`,
   `interaction.list` and `interaction.answer` (which also closes S9's
   missing answer command); `centurion-workflow` client mode.
3. **Remote workers.** `--remote-contracts`, `worker.register`, claim,
   heartbeat, evidence, complete and fail; lease expiry on disconnect; the
   `swift-caller` example with a Swift worker.
4. **Later, each with its own ADR:** a TCP listener with mutual TLS;
   schedules and triggers in the daemon (S11); activity progress reports on
   the follow stream (S19).

## Questions settled at acceptance

The owner accepted the decision as written, so each question below takes the
answer this ADR proposes. Any of them can be reopened by a later ADR.

1. Is the scope label in `unix:<uid>:<scope>` worth having, or should
   phase 1 use one principal per uid and add scopes when a consumer asks?
2. Should the remote-contracts file live outside the database (as proposed),
   or should contracts be installed into it with a command, like bundles?
3. Is refusing `--local` evaluation while a daemon holds the lock right for
   tests and recovery tools, or should it warn instead?

## References

- [Use cases](../use-cases.md): H3, H4, H5, S9, S19, the shared-daemon trial,
  the Swift caller recommendation and the gap table.
- [CLI](../cli.md): `serve`, host surfaces and building another binary.
- [ADR-0002](0002-engine-owned-request-idempotency.md) (request ledger),
  [ADR-0003](0003-generic-run-ownership.md) (run owners),
  [ADR-0009](0009-runtime-scheduling-policies.md) (policies, wake sources),
  [ADR-0010](0010-claim-only-served-activities.md) (claims by served pairs),
  [ADR-0013](0013-settled-waits-read-on-the-scheduler-thread.md) (the
  connection belongs to the scheduler's thread).
- `src/runtime/runtime.cppm`, `src/scheduler/scheduler.cppm`,
  `src/extension/extension.cppm` (`registry`, `evidence_publisher`),
  `src/store/api.cppm` (`claim_activity_request`, `activity_heartbeat`,
  `complete_activity_request`, `workflow_repository::events`).
- Centurion at `b98cb4aa`: `protos/centurion/v1/run.proto` (`RunService`,
  `WatchRunRequest.after_sequence`, `CancelRunRequest.expected_event_sequence`,
  `StartBundleRunRequest`), `protos/centurion/v1/interaction.proto`,
  `docs/transport.md` (framing, principals, ledger, backpressure).
- media-vault: `src/MediaVaultWorkflows/` (several executors per workspace,
  leases and heartbeats).
