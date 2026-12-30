# The daemon protocol

The contract between the engine daemon and its callers. Callers in any language
implement it from this page. The golden frames in
[`src/libs/wire/testdata/golden/`](../src/libs/wire/testdata/golden/) pin the
encoding, and a client should check itself against them.

**Status, 2026-12-05.** The framing, handshake and envelope are built in
`centurion.engine.wire`. `centurion-workflow serve`
(`centurion.engine.transport`) serves every operation below: reads, follows,
and the mutations (starts, run control and answers).
`centurion.engine.client` is the C++ client, and the shared-daemon example
follows runs with it. `centurion-workflow` starts, answers, signals and
controls runs through a daemon when one serves the database, and with
`--daemon auto` starts one on demand (client mode, [CLI](cli.md#client-mode)). With
`serve --remote-contracts`, the daemon also serves the remote-worker
operations ([below](#remote-workers)), and `client::worker` is
the C++ worker; the remote-worker example runs one. The swift-caller example
is a Swift client and worker written from this page, checked against the
golden frames. A program that embeds the daemon may serve operations of its
own beside these ([consumer operations](#consumer-operations)).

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
{"type":"hello","protocols":[1],"client":"libraryapp/3.2","scope":"app"}
```

| Field | Required | Meaning |
|---|---|---|
| `protocols` | yes | the versions the client speaks |
| `client` | no | the client's name and version, for logs |
| `scope` | no, default `default` | 1 to 64 of `a-z`, `0-9`, `.`, `_` and `-` |

The daemon answers with the highest version both speak:

```json
{"type":"welcome","protocol":1,"engine":"0.1.0","principal":"app","ops":["bundle.list","bundle.get","run.start_bundle","run.start_script","run.get","run.list","run.follow","run.pause","run.resume","run.cancel","run.signal","interaction.list","interaction.answer","activity.pending","run.effects","daemon.status","daemon.stop","daemon.hold","daemon.release"],"limits":{"max_frame_bytes":8388608,"max_in_flight":64},"server":"libraryapp 3.2.0","contracts":"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855","schema":16}
```

`server`, `contracts` and `schema` were added within protocol 1,
so a daemon from before them sends none:

| Field | Meaning |
|---|---|
| `server` | the daemon binary's name and version, such as `centurion 0.2.0`; `centurion-engine` and the engine's version unless the program that serves it names itself (`serve_options::server_`) |
| `contracts` | a digest of the activity contracts the daemon serves, in process and through remote workers: SHA-256, as 64 lowercase hexadecimal digits, over the distinct qualified names (`namespace.name@version`) in byte order, each followed by a newline (`\n`). A daemon that serves none sends the digest of the empty string, `e3b0c442…b855` |
| `schema` | the newest engine schema migration the daemon's program knows (`store::schema_version`) |

A client that starts daemons on demand compares all three with its own before
it joins one. A client that only joins, and then starts or changes something,
compares `schema` before it sends the request: the request would be acted on
even if the client could not read the database afterwards.

Or, when no version is shared, it sends this and closes:

```json
{"type":"error","code":"unsupported_protocol","message":"no common protocol version","details":{},"supported":[1]}
```

Any other first frame closes the connection.

Embedded runtimes can start an owner-only socket in read-only mode. Its
`ops` list contains the queries and `run.follow`. Requests outside that
list return `unsupported` before dispatch. Run access still uses the
principal from the handshake.

**The principal** is the scope in `hello`, for a peer with the daemon's own
uid, the only uid it admits. So scope
`alice` is the same owner as `centurion-workflow --principal alice`, and
`bundle.json` authorizes it by that name. It comes from the socket's peer
credentials and `hello`, never from a request. A principal sees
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
once, and responses may come back in any order. A stream stays open until its
`end`: a client that stops waiting for one sends `cancel` and reads to its
`end`, or the stream keeps counting against `max_in_flight`. The engine's
client does this when a follow times out, so a `--wait` that follows a run in
slices never runs out of requests however long the run takes.

An `error`, in a response or as a frame, is
`{"code", "message", "details"}`. `details` is an object. The codes are:

| Code | Meaning |
|---|---|
| `invalid` | the request is malformed: an unknown op, an unknown or missing arg, a bad value |
| `not_found` | the thing named doesn't exist, or the principal may not see it |
| `conflict` | a request key was reused for another request, or state changed underneath it |
| `fenced` | a worker's lease is no longer current |
| `resource_exhausted` | a limit was reached, such as too many requests in flight |
| `unavailable` | the daemon can't serve now, such as while it is stopping; a retiring daemon puts `{"reason": "retiring"}` in `details` ([Retiring](#retiring)) |
| `unsupported` | the operation exists in the protocol but not in this daemon |
| `protocol` | the connection broke the protocol; it is closed |
| `internal` | the daemon failed |
| `unsupported_protocol` | no version in `hello` is one the daemon speaks |

A client reads a code it doesn't know as `internal`.

## Retiring

A daemon started with `serve --idle-exit <cooldown>` retires once it has been
idle for the whole cooldown.
It is idle when nothing it serves is runnable, claimed or running or waits for
nothing but a [slot of a pool](cli.md#pools), no
durable timer is armed (`workflow.sleep`, a retry backoff), and no request
is in flight. A consumer's open stream counts as a request in flight. Runs parked on an interaction, a signal or a resume don't keep
it up, nor do connections, open follows and a worker's waiting
`activity.claim`. A daemon whose only work is a long sleep stays up until
the timer fires. An interrupt (SIGINT, SIGTERM) goes through the same steps:

1. It removes the socket file and closes the listener, so no new client
   connects. A connection already queued is accepted, to hear step 2.
2. Each open stream ends with `end`, reason `shutdown`, and its cursor.
   Each new request on an open connection is answered `unavailable` with
   `{"reason": "retiring"}` in `details`.
3. It drains its scheduler for at most 10 seconds. Work still running then
   is abandoned: its leases expire, and the next daemon's recovery takes it
   over.
4. It exits, which releases the daemon lock.

A client that gets `retiring` waits for the lock to be released, then
starts a new daemon or works in-process. Runs are durable, so nothing is
lost: the next daemon recovers them.

A [hold](#daemonhold-and-daemonrelease) keeps an idle daemon up, and the
cooldown runs again from when the last hold goes.
[`daemon.stop`](#daemonstop) takes the same steps at once, whatever the idle
state and whatever holds there are.

## Starting a daemon on demand

A client may start the daemon itself when none serves the database.
`client::start_or_join` in `centurion.engine.client` does it this way, and
a client in another language follows the same steps:

1. Connect to `<database>.sock` and handshake. A `welcome` means the daemon
   is ready: it binds the socket only after taking the lock, opening the
   database and recovering.
2. When nothing accepts and no process holds the lock
   (`<database>.serve.lock`, probed with a non-blocking shared `flock` and
   dropped at once), run the daemon command detached, in its own session,
   with standard input from `/dev/null` and output appended to
   `<database>.serve.log`: `<program> --database <database> <words>
   --idle-exit <cooldown>`. Clients that race may each start one. The one
   that takes the lock serves; the others exit at once.
3. Try again until the deadline (10 seconds by default, `--daemon-wait`),
   then fail with `unavailable`, naming the log. A daemon that is retiring
   has removed its socket but still holds the lock, so the client waits for
   the lock to go and starts the next one.

The client never takes the lock and never removes the socket file. Before
it uses a daemon it started or found, a client that knows its own binary
and contracts compares them with `welcome`'s `server` and `contracts`, and
refuses a mismatch with `conflict`, telling the user to stop that daemon.
A client that knows a person is looking keeps the daemon up with a
[hold](#daemonhold-and-daemonrelease); `client::hold` owns the connection it
holds on, and releases the hold when destroyed.

## Evolution

- Within protocol 1, either side may add fields to the messages it sends. A
  receiver ignores fields it doesn't know.
- A request's `args` are closed: each operation refuses an unknown arg as
  `invalid`, so a typo is never silently ignored.
- A new operation is additive. A client discovers it from `ops` in
  `welcome`.
- A daemon may serve fewer operations than protocol 1 defines. One started
  with `serve_options::direct_actions_` false withholds `interaction.answer`
  and `run.signal`: they are left out of `ops`, and both answer
  `unsupported` to every caller, whatever its scope, before any store work.
  A consumer that does this serves its own operations as the route to them
  ([Consumer operations](#consumer-operations)).
  Within one uid this is a route rule, not an authority: a process that opens
  the database itself still answers and signals.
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

**An interaction:** `id`, `run_id`, `type` (`question`, `approval` or
`choice`), `prompt`, `options` (a choice's array, else null), `requested_at`,
`expires_at` (or null) and `held_start`, true for the question of a
[held start](cli.md#held-starts), which `interaction.answer` does not take.

**An activity group:** `type`, `effect`, `contract_id`, `served` (whether
this daemon can run them now), `served_by` (`in_process`, `worker` for a
remote contract while a worker asks for work, or null when nothing serves
them), `activities`, `runs` and `oldest_created_at`.

### `run.get`

| Arg | Required | Meaning |
|---|---|---|
| `run_id` | yes | the run |

Result: `{"run": <run>, "activities": [<group>…], "interactions":
[<interaction>…]}`, the run, its pending activities and its pending
interactions. A run the principal doesn't own is `not_found`.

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

### `run.effects`

| Arg | Required | Meaning |
|---|---|---|
| `run_id` | yes | the run |
| `activity_id` | no | only this activity's calls |

Result: `{"calls": [<call>…]}`, the run's capability calls from its
[effect log](cli.md#the-effect-log), oldest first. A run the principal
doesn't own is `not_found`, as for `run.get`. A call has `id`,
`activity_id`, `attempt_id`, `position`, `capability`,
`capability_version`, `implementation`, `rule`, `state`, `capture`,
`input_digest` and `started_at_ms`, and when present `finished_at_ms`,
`reuses`, `input`, `output` and `failure`.

### `bundle.list`

No args. Result: `{"bundles": [{"name", "version", "published",
"definition_id", "input_contract", "content_sha256", "purpose"}…]}`, the bundles the principal may start, by name and
version. `purpose` is the manifest's, or null for a bundle installed in the
[earlier form](cli.md#the-earlier-form). `published` marks the version a start without `version` selects.
Retired versions aren't listed. `content_sha256` is the bundle's
[content digest](cli.md#content-digest), or null when it cannot be known. Older
daemons omit `definition_id` and `content_sha256`.

### `bundle.get`

Read an authorized catalog version by `name` and positive integer `version`. Omit `module` to read the installed entry, or pass a frozen module name. The response contains `name`, `version`, `published`, `definition_id`, `engine_version`, `lua_version`, `content_sha256`, `input_contract`, `manifest` (the whole stored [manifest](cli.md#bundles), or null for a bundle installed in the earlier form), the list of module names in `modules`, and the selected `source` and `sha256`. Absent, unauthorized and retired bundles return `not_found`. Clients discover this optional operation in the handshake.

### `interaction.list`

| Arg | Required | Meaning |
|---|---|---|
| `run_id` | no | only this run's interactions |

Result: `{"interactions": [<interaction>…]}`, the pending interactions of the
runs the principal owns, oldest first. With `run_id`, a run the principal
doesn't own is `not_found`.

### Mutations

Every mutation takes a `request_key`, 1 to 128 bytes, and goes through the
engine's request ledger:
a retry with the same principal, key and request returns the first outcome,
and the same key with a different request is `conflict`. A refusal is
recorded too, and a retry gets the same refusal.

Mutations run on the daemon's scheduler thread, between passes, in the order
they arrive, and a pass follows at once: a start is picked up without
waiting for the fallback scan.

### `run.start_bundle`

| Arg | Required | Meaning |
|---|---|---|
| `bundle` | yes | the bundle's name |
| `version` | no | a version; without it, the published one |
| `input` | no, default `{}` | the input, a JSON object checked against the bundle's input contract |
| `request_key` | yes | |
| `budget` | no | the run's budget: any of `input_bytes`, `result_bytes`, `evidence_bytes`, `activity_concurrency`, `attempt_ceiling`, `run_deadline_ms` and `effect_log_bytes` |
| `auto_resume` | no, default true | resume the run after a restart |
| `effects` | no | what the run's [effect log](cli.md#the-effect-log) records: any of `capture` (`full` or `metadata`), `retention_ms`, `unclear` (`park` or `fail`) and `park_timeout_ms` |
| `slots` | no | code for the bundle's [slots](cli.md#slots): an object from slot name to `{"source": "<lua>"}`. Kept with the run for good, so it must hold no password. A daemon takes it only when its host has turned it on; otherwise the start is `invalid`, with `{"reason": "slot_not_accepted"}` in `details` |

`input.options` sets the bundle's [options](cli.md#options).

Result: `{"run": <run>}`. The run holds the bundle's grants, their
[blanks](cli.md#blanks) filled from the input. A bundle installed in the
[earlier form](cli.md#the-earlier-form) is refused as `invalid`, with
`{"reason": "manifest_form"}` in `details`. A bundle with
[activities of its own](cli.md#activities-of-a-bundles-own), in a host that
does not run them, is `invalid` with
`{"reason": "bundle_activities_refused"}`. A bundle that doesn't exist, that the principal
isn't authorized for, or that is retired is `not_found`. An input the
contract refuses is `invalid`, and one over the input byte ceiling is
`resource_exhausted`.

### `run.start_script`

| Arg | Required | Meaning |
|---|---|---|
| `name` | yes | the definition's name: the run's definition is `script:<name>` |
| `source` | yes | the Lua source |
| `engine_version` | no | the host surface, such as `lua-5.5-v9`; without it, the daemon's default |
| `modules` | no | an object from module name to Lua source: the script's own modules, on `lua-5.5-v10` and later; the daemon adds its host modules |
| `grants` | no | the run's [capability grants](cli.md#capabilities-and-grants): an array of `{"capability": NAME, "limits": {…}}` |
| `input`, `request_key`, `budget`, `auto_resume`, `effects` | | as for `run.start_bundle` |

Result: `{"run": <run>}`. The principal owns the run. A script with the same
name, source, engine version and modules reuses its definition. Grants the daemon's
grant policy refuses are `invalid`, with the policy's reason.

### `run.pause`, `run.resume`, `run.cancel`

| Arg | Required | Meaning |
|---|---|---|
| `run_id` | yes | the run |
| `request_key` | yes | |
| `expected_sequence` | no | apply only if the run's `last_event_sequence` is still this |
| `reason` | no | recorded with the control |

Result: `{"run": <run>, "replayed": <bool>, "achieved": <bool>}`, the run as
the control left it. `achieved` is true when the run was already where the
control would take it. A run the principal doesn't own is `not_found`. A run
that has moved past `expected_sequence` is `conflict`, with
`{"sequence": <current>}` in `details`. Without `expected_sequence`, the
control applies to the run as the daemon reads it just before.

### `run.signal`

Sends a signal to a run's inbox.

| Arg | Required | Meaning |
|---|---|---|
| `run_id` | yes | the run |
| `name` | yes | 1 to 128 bytes of letters, digits, `.`, `:`, `_` and `-` |
| `payload` | no, default `{}` | a JSON value, at most 64 KiB once encoded |
| `request_key` | yes | |
| `expected_sequence` | no | send only if the run's `last_event_sequence` is still this |

Result: `{"signal_id", "ordinal", "outcome", "replayed"}`. `outcome` is
`delivered` when a run waiting on the name took the signal at once, and
`queued` when it waits in the inbox. `ordinal` is its place in the run's
inbox.

The send is the one `centurion-workflow run signal` and `runtime::signal`
make, with the same request digest: a send retried over the socket replays
one first made in-process under the same principal and key, and the other
way round. `expected_sequence` is not part of the digest.

Refusals:

- a run the principal doesn't own, or that doesn't exist: `not_found`;
- the key reused for another signal: `conflict`;
- a run that has ended: `conflict`, with `{"reason": "ended"}` in `details`;
- a run that has moved past `expected_sequence`: `conflict`, with
  `{"sequence": <current>}` in `details`;
- an inbox that holds 1,000 unconsumed signals: `resource_exhausted`;
- a bad name or payload: `invalid`.

### `interaction.answer`

| Arg | Required | Meaning |
|---|---|---|
| `interaction_id` | yes | the interaction |
| `answer` | yes | the answer, a JSON value: `"approve"` or `"reject"` for an approval, one of the options for a choice, a string for a question |
| `request_key` | yes | |
| `expected_sequence` | no | answer only if the run's `last_event_sequence` is still this |

The question of a [held start](cli.md#held-starts) is refused as `conflict`,
with `{"reason": "held_start"}` in `details`: the program that serves the
daemon settles it with an operation of its own.

Result: `{"id", "run_id", "outcome", "replayed", "released"}`. `outcome` is
`answered`, or `achieved` when the same answer was already given. `released`
is true when the answer made the run runnable. An interaction of a run the
principal doesn't own is refused. An answer whose run has moved past
`expected_sequence` is `conflict`, with `{"sequence": <current>}` in
`details`.

### Remote workers

A worker in another process serves activity contracts over the socket. The daemon
accepts the contracts named in its `--remote-contracts` file
([CLI](cli.md#commands)); without one, these operations are `unsupported` and
`welcome` doesn't list them. Each contract is a proxy inside the daemon: the
daemon claims, budgets, retries, times out and settles the attempt as it does
an in-process one, and the worker only runs it.

A contract is served only while a worker has asked for work. With no worker
waiting, its activities stay pending and their group says `served: false`.

**A fence** names the attempt a worker holds: `activity_id`, `attempt_id` and
`lease_generation`, as the claim gave them. A call with a fence the worker
doesn't hold (settled, stopped, lost, or another worker's) is `fenced`, and
the worker drops the attempt.

#### `worker.register`

| Arg | Required | Meaning |
|---|---|---|
| `worker` | yes | a name for logs |
| `contracts` | yes | the contracts it serves, `namespace.name@version`, each one the daemon accepts |

Once per connection, before the other worker operations. Result:
`{"contracts", "lease_ms"}`. `lease_ms` is how long the worker may go without
a heartbeat before it loses an attempt.

#### `activity.claim`

| Arg | Required | Meaning |
|---|---|---|
| `max` | no | the most attempts to take, 1 to 64, default 1 |
| `wait_ms` | no | how long to wait for work, at most 30000, default 0 |

A long poll: it answers as soon as it has an attempt, or empty when `wait_ms`
passes. While it waits, the daemon claims up to `max` activities of the
worker's contracts for it. Result: `{"attempts": [...]}`, each attempt with
its fence, `lease_expires_at` (the deadline for the first heartbeat),
`contract`, `run_id`, `attempt` (1 for the first), `input` (a JSON value) and
`evidence`: what earlier attempts of the activity published, each
`{"attempt_id", "kind", "operation_key", "content", "terminal"}`, oldest
first. A worker resuming an effect reads it to decide what is already done.

#### `activity.heartbeat`

Args: the fence's three members. Result: `{"stop": false}`, or
`{"stop": true, "reason": "control"}` when a pause or cancel stopped the
attempt; the worker stops, and anything it sends for the attempt after that
is `fenced`. A worker heartbeats within every `lease_ms`.

#### `activity.evidence`

| Arg | Required | Meaning |
|---|---|---|
| `fence` | yes | the attempt |
| `kind` | yes | `intent`, `checkpoint` or `evidence` |
| `operation_key` | yes | the record's key, unique within the attempt |
| `content` | yes | a JSON value, with nothing secret in it |
| `terminal` | no | for `evidence`: whether it proves the effect's final outcome |

Publishes a durable record for the attempt and answers once it has
committed, `{"repeated"}`. An intent comes first: it is what lets recovery
know that an effect never started. An attempt admits one operation, so a
second intent under another key, or a key republished with other content, is
`conflict`.

#### `activity.complete` and `activity.fail`

| Arg | Required | Meaning |
|---|---|---|
| `fence` | yes | the attempt |
| `result` | `complete` | the result, a JSON value matching the contract |
| `error_class` | `fail` | a short class, such as `not_found` |
| `message` | `fail` | for people |
| `retryable` | no | `fail`: whether the call's retry policy may retry it, default false |
| `error` | no | `fail`: the error a workflow sees, an object; default `{"code": error_class, "message", "retryable"}` |

Settles the attempt with the worker's outcome. Result: `{"repeated"}`. The
same call repeated after a lost response is acknowledged with `repeated:
true`; a different one is `fenced`.

**Losing an attempt.** A worker whose connection closes, or that misses a
heartbeat, loses what it holds. The daemon gives the attempt up as it would
an expired lease: an effect safe to repeat is retried, and an unsafe one
waits for reconciliation. An attempt the daemon had picked for a claim but
not yet sent goes to the next claim instead. One race remains: a claim
answer in flight when the connection closes is lost with it.

### Pools

[Pools of slots](cli.md#pools) are set by the daemon's host. None of these
takes a request key.

#### `pool.list`

A read, served on a read-only socket too, and not scoped by principal. No
args. Result:

```json
{"pools":[{"name":"build","capacity":2,"held":2,
  "holders":[{"run_id":"…","activity_id":"…","slots":1,"since":"…","waited_ms":0,"waits_for_slot":false},
             {"label":"nightly","slots":1,"since":"…","waited_ms":1200,"waits_for_slot":false}],
  "waiters":[{"run_id":"…","activity_id":"…","slots":1,"since":"…","waited_ms":5300,"waits_for_slot":true}]}]}
```

A holder or waiter is an activity (`run_id`, `activity_id`) or an outside
caller (`label`). `since` is when it got its slots, or when it joined the line.
`waited_ms` is how long it has waited for a slot. A waiter with
`waits_for_slot` false waits for something else and holds nothing back.

#### Slots outside a run

A connected client asks for slots, waits its turn, and holds them while the
connection lives. Only the daemon's own uid may, and a read-only socket
serves none of the three.

`pool.acquire`:

| Arg | Required | Meaning |
|---|---|---|
| `uses` | yes | an object of 1 to 16 pool names to slots |
| `label` | no | at most 256 bytes, which the daemon only reports |

Result: `{"request_id": "slot-…", "state": "waiting"}`, or `"held"` when the
slots were free. An unknown pool is `not_found`; more slots than a capacity is
`invalid`. A connection may make up to 64 requests; one more is
`resource_exhausted`.

`pool.status`, `{"request_id": "…"}`: the same result. A client waiting its
turn asks until the state is `held`. A request this connection doesn't have,
or one that stopped existing (its capacity fell below what it asks, or
another process removed it after its lease ran out), is `not_found`.

`pool.release`, `{"request_id": "…"}`: gives back the slots, or the place in
line. Result: `{"released": true}`.

Closing the connection releases every request it made. The daemon keeps their
leases while the connection lives, also over a stall of its own longer than a
lease: a request this connection has is `not_found` only once something removed
it, which another process on the same database does when the lease ran out.

A daemon that stops in order drops the waiting requests and leaves the held
slots to their leases, so a command that goes on running is not counted out at
once; if the daemon dies, each ends when its lease runs out too (30 s unless
the host says otherwise). The daemon cannot stop what a caller runs: a caller
that learns its slot is gone, from `pool.status` or the lost connection, decides
whether to go on. A request also keeps an
on-demand daemon from retiring, and `daemon.status` lists it among `holds` with
its label as the reason.

### The daemon's own operations

`daemon.status`, `daemon.stop`, `daemon.hold` and `daemon.release`
are answered from the daemon's state, not the store, and take no request
key. A read-only socket serves `daemon.status` only; the other three are
`unsupported` there. Stopping and holding spend the owner's resources, so
only the daemon's own uid may call them, whatever the caller's scope. Every
peer the daemon admits has that uid ([Connecting](#connecting)), so today
any connected client may.

#### `daemon.status`

No args. Result:

```json
{"server":"centurion-engine 0.1.0","engine":"0.1.0","contracts":"e3b0…b855","pid":4242,
 "mode":"on_demand","idle_exit_ms":60000,"uptime_ms":81234,"reason":"held","connections":2,
 "holds":[{"id":"hold-1","reason":"viewer: 2 browser connections","principal":"local","since":"2026-12-11T10:02:03.123Z"}]}
```

`mode` is `on_demand` for a daemon started with `--idle-exit`, else
`long_running`, whose `idle_exit_ms` is null. `reason` says why the daemon
is not retiring now, the first of these that holds:

| `reason` | Meaning |
|---|---|
| `long_running` | it has no idle exit, and runs until stopped |
| `request_in_flight` | a request, or a consumer's stream, is open on some connection |
| `active_work` | work it serves is runnable, claimed or running, or was just posted |
| `armed_timer` | a durable timer is armed (`workflow.sleep`, a retry backoff) |
| `held` | a client holds it |
| `within_cooldown` | it is idle, and retires in `retires_in_ms` unless that changes |

`holds` lists every connection's holds and [requests for slots](#slots-outside-a-run), oldest first. `principal` is the
holder's, from its handshake.

#### `daemon.stop`

No args. Result: `{"retiring": true}`, sent before anything else the stop
causes. The daemon then [retires](#retiring) at once, held or not and busy or
not: open streams end `shutdown`, and every new request, a second stop too,
is `unavailable` with `{"reason": "retiring"}`. Work still running after the
drain is abandoned to the next daemon's recovery.

#### `daemon.hold` and `daemon.release`

`daemon.hold` takes a hold on the connection that sends it, so the daemon
does not retire while the hold lasts.

| Arg | Required | Meaning |
|---|---|---|
| `reason` | no | at most 256 bytes, which the daemon only reports, such as `viewer: 2 browser connections` |

Result: `{"hold_id": "hold-1"}`. A connection may take up to 64 holds; one
more is `resource_exhausted`.

`daemon.release` releases one:

| Arg | Required | Meaning |
|---|---|---|
| `hold_id` | yes | a hold this connection took |

Result: `{"released": true}`. A hold this connection doesn't hold, released
or another connection's, is `not_found`.

A hold lives no longer than its connection: when the connection closes, for
any reason, every hold it took is released. When the last hold goes, the
daemon's cooldown starts again from then. Holds don't stop a `daemon.stop`.
A client that only wants to see a daemon, such as a follower in a terminal,
takes no hold.

## Consumer operations

A program that embeds the daemon may serve operations of its own beside the
engine's.
It registers them in `serve_options::operations_` before `server::start`;
a client finds them in `welcome.ops`, after the engine's operations, in the
order registered. What each one takes and answers is the consumer's to
document. The engine fixes only the following.

**Names.** `<consumer>.<name>`: `<consumer>` is 1 to 32 of `a-z`, `0-9`, `_`
and `-`, and `<name>` is 1 to 64 of `a-z`, `0-9`, `.`, `_` and `-`. The
engine's prefixes (`bundle`, `run`, `interaction`, `activity`, `worker`,
`daemon` and `pool`) are reserved, and a name is registered once. `server::start`
refuses a list that breaks a rule, so a client never sees such a name.

**Kinds.**

| Kind | Answers with | Runs on | Read-only socket |
|---|---|---|---|
| `read` | one `response` | the read pool, with a read connection | listed and served |
| `mutation` | one `response` | the scheduler's thread, like the engine's mutations | not listed; `unsupported` |
| `stream` | `event` frames, then one `end` | the read pool | not listed; `unsupported` |

A mutation's `args` must carry `request_key`, 1 to 128 bytes, or it is
`invalid` before the consumer's handler runs. The engine passes the key on
and does not record the request itself: making the consumer's own writes
idempotent on it is the consumer's job.

A stream's request is answered with a `response` only when it is refused.
Once open, the consumer is polled for events at once, then at the daemon's
follow fallback interval (one second by default), and at once again when it
says more is ready. It ends with:

- `terminal` when the consumer says it is done;
- `cancelled` on the client's `cancel`;
- `lagging` when the client doesn't keep up, as for `run.follow`;
- `shutdown` when the daemon stops, or the consumer's poll fails.

The `cursor` of a consumer stream's `end` is the number of events it sent.

**The caller.** An operation runs inside the daemon with the caller's
principal, the one from the handshake. When it acts on runs, it does so as
that principal, through the engine's own `interaction.answer` and
`run.signal` with their ownership check, request ledger and errors: a run the
caller doesn't own is `not_found`. Only a mutation may act on runs this way.

**Errors.** A consumer answers with the codes above. A handler that fails
unexpectedly, or answers with a result that isn't JSON, is `internal`.
