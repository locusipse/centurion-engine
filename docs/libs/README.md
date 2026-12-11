# Libraries

The engine's `src/libs/` modules: facilities with no workflow concepts. Each
module's interface (`*.cppm`) documents its API; this page covers what the
interfaces don't: why a module exists and how it differs from what it
replaced. The layers and the module map are in [architecture](https://github.com/locusipse/products/blob/main/centurion/architecture/engine-architecture.md).

## `centurion.engine.error`

`basic_error<Code>`: the one classified-error carrier every module aliases
(`using error = error::basic_error<error_code>;`), carried in
`std::expected`. Same surface as `etc::basic_error` (`code()`, `message()`,
`location()`), so moved code changes only its import.

## `centurion.engine.cli`

Replaces `etc.argpcli`. A binary declares a command tree as data
(`command`: a path of words, positionals, options and a handler), global
options accepted before or after the command words, and descriptions for
command groups. `application::run` parses with CLI11, prints help (exit 0)
and usage errors (exit 2), and returns the selected handler's status. CLI11
stays in the implementation unit, the same way Tessera's `tessera.cli`
wraps it.

The library knows nothing about workflows. Handlers, their context and the
exit codes for run outcomes belong to each binary; see
[the CLI guide](../cli.md#layout).

## `centurion.engine.json`

Replaces `etc.json` for the parts the engine uses: `document::parse`,
`value` (`type`, `get<T>`, `get_object`, `get_array`, `at_pointer`,
`at_key`), `object` and `array` iteration, and `writer`. Parsing goes
through Glaze's generic DOM; Glaze stays in the implementation unit.

What it keeps from `etc.json`:

- **Number classification:** an integer is `signed_integer` when it fits
  `int64_t` and `unsigned_integer` when it fits only `uint64_t`; a number
  with a fraction or an exponent is `floating`. Glaze alone would read `1e2`
  as an integer, so a lexical pass gives it `.0` before parsing; otherwise a
  double the writer prints as `1e+16` would come back as an integer.
- **Strictness:** UTF-8 only, no comments, nothing after the value, and
  integers outside 64 bits fail the parse instead of becoming doubles.
- **Errors:** `parse_failed`, `not_found`, `wrong_type`,
  `non_finite_number`, `malformed_document`, with the same meaning.
- **The writer:** automatic separators, RFC 8259 escaping, shortest
  round-trip doubles, NaN and infinity refused, sticky misuse errors,
  one-shot `finish()`.

Where it differs, deliberately:

| | `etc.json` (simdjson) | `centurion.engine.json` |
|---|---|---|
| Maximum nesting | 1024 | 256 (Glaze's limit) |
| Duplicate keys | kept; lookups return the first | one entry; the last occurrence wins, as in JavaScript and Python |
| Big integers (`parse_options::big_integers_`) | opt-in digit strings | not offered; never used by the engine |
| `parser` reuse, `raw_fragment`, `number(digits)`, `minify` | offered | not offered; never used by the engine |

The tests in `src/libs/json/json.t.cpp` are the contract.

## `centurion.engine.log`

Replaces `etc.log` for the engine: `trace` to `critical`, a minimum level
(`info` by default), and a replaceable sink. A consumer calls `set_sink` to
route engine records into its own logging; without one, records go to stderr
through Quill's background thread, which starts on the first record the
default sink receives. Records below the minimum level are never built.

- **Structured records** (ADR-0104, "Structured log records"; the shape is
  project-standards' `log:record-shape`). A `log::logger` names a
  component, a dotted name such as `engine.workflow`, and writes records of
  a fixed message and typed fields: `logger.warn("activity lease not
  released", {{"run_id", id}, {"error", failure.message()}})`. Field keys
  are `snake_case`; values are strings, integers or booleans that identify
  or measure, never a payload, an input, a result or text a user wrote. An
  identifier is a field named for it: `run_id`, `activity_id`,
  `attempt_id`.
- **Trace context.** A record carries the trace and span ids of the span it
  is written inside: the context named on the logger (`logger.in(...)`,
  for code that may resume on another thread, such as a coroutine), or else
  the calling thread's innermost `log::scoped_trace`. The engine's records
  about a run carry the run's span, `telemetry::run_trace(root, run)`.
- **The stderr sink** writes `component: message key=value ...`
  (`stderr_text`); `stderr_sink()` returns it, for a sink that adds a
  destination and keeps stderr.
- The `std::format` helpers (`log::info("...", args...)`) remain for a
  consumer's messages that have no component and fields yet. The engine's
  own calls all use a component's logger.

The engine's components: `engine.workflow` (admission, evaluation, leases,
hand-back), `engine.activity` (lease release, late-outcome evidence),
`engine.extension`, `engine.scheduler` and `engine.runtime` (recovery, the
scheduler's end, the idle check).

## `centurion.engine.telemetry`

New (ADR-0104, proposed in change P-82; the engine's ADRs are listed in the
[ADR index](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md)).
Spans, metric points (counters, up-down counters, histograms) and log
records, a replaceable `exporter` that receives batches of each, and a
`pipeline` that batches them on one background thread. Engine code calls
`emit` unconditionally; with no pipeline installed, the default, `emit`
returns at once and nothing is sent.

- **Batching:** a signal's batch goes when 512 items wait or 1 s after its
  first item. Each signal queues at most 2,048 items; when full, the oldest
  is dropped and counted as the counter `engine.telemetry.dropped`. A send
  times out after 2 s and is not retried; shutdown flushes for at most 1 s.
  `submit` takes a short lock and never waits on the exporter.
- **The OTLP exporter** (`make_otlp_http_json`) writes OTLP's JSON encoding
  through `centurion.engine.json` (Glaze) and posts it with a hand-written
  HTTP/1.1 client over a plain TCP socket: `POST <base>/v1/traces`,
  `/v1/metrics` and `/v1/logs`, `Content-Type: application/json`. Sums and
  histograms are cumulative; it keeps at most 2,048 series. Its failures go
  to its diagnostic (stderr by default) at most once a minute, never back
  into telemetry. No package is added ([dependencies](../dependencies.md)).
- **No TLS, so loopback only by default.** `parse_endpoint` refuses an
  `https` endpoint, and a host that is not `localhost`, `127.0.0.0/8` or
  `::1` unless remote export is allowed; the exporter connects only to
  loopback addresses unless allowed.
- **The library reads no environment.** A host calls `install_from` with a
  lookup (`process_environment()` for its own): telemetry is on when
  `OTEL_EXPORTER_OTLP_ENDPOINT` is set and `OTEL_SDK_DISABLED` is not
  `true`; `OTEL_SERVICE_NAME` overrides the host's service name;
  `CENTURION_OTLP_ALLOW_REMOTE=1` allows a remote host. A refused endpoint
  is reported once and nothing is installed, so no socket is opened.
  `centurion-workflow` does this at start ([CLI](../cli.md#telemetry)).

- **The bridge from `centurion.engine.log`.** `telemetry::log_sink()` is a
  log sink that writes each record to the stderr sink (or the sink it is
  given) and, when a pipeline is installed, emits it as an OTLP log record:
  the level as the severity (`trace` to `critical` are the severity numbers
  1, 5, 9, 13, 17 and 21, and the level's name is the severity text), the
  message as the body, the component as the attribute `component` followed
  by the fields, and the record's trace and span ids. A host installs it with
  `log::set_sink(telemetry::log_sink())` when it installs a pipeline.

The tests in `src/libs/telemetry/` are the contract, against a fake collector
on loopback.

### The run lifecycle's signals

Emitted once, at the commit point, never from replay (ADR-0104, "Emitted
once"). Every workflow event goes through the store's `insert_event`; with
telemetry installed, it makes that event's spans and metric points there
(`src/store/telemetry.cpp`) and hands them to
`store::sqlite::after_commit`, which runs them after the outermost
transaction on the connection commits and drops them on a rollback,
including a rolled back savepoint. Workflow evaluation appends nothing, so a
replay emits nothing; a committed event is never appended again, so a
restart cannot emit a step twice.

- **Identity.** A trace is a root run: its id is the root run's UUID
  (`telemetry::trace_id_of`). A span closed by an event has the id
  `span_id_of(run, sequence)`, the first 8 bytes of SHA-256 over the run id,
  a newline and the sequence. A run's own span has `span_id_of(run, 0)`: its
  evaluations, its attempts and its children name it as their parent before
  it closes, so it cannot be keyed by its closing event.
- **Spans.** `run`, from the run's creation to its terminal event
  (`workflow.completed`, `.failed`, `.cancelled`, `.nondeterministic`); a
  child run's is a child of its parent's `run` span in the root's trace, and
  a detached run's links to the run that started it. `evaluation`, from a
  `workflow.running` dispatch to the next event of the run that is not a
  liveness record, with `events_replayed` and the closing event as
  `outcome`. `activity.attempt`, from the attempt's start to the event that
  ends it (`activity.completed`, `.failed`, `.retry_scheduled`,
  `.reconciliation_required`, `.cancelled`), with the contract and its
  version. `daemon.request`, from a request's arrival to its answer or its
  stream's end, with `operation` and `error_code` (`ok` when it succeeded).
- **Metrics** (milliseconds unless named): `engine.run.pickup_delay` (from
  the event that made a run runnable to its dispatch),
  `engine.evaluation.duration`, `engine.evaluation.events_replayed`
  (events), `engine.activity.duration` (by `contract` and `outcome`),
  `engine.store.transaction.duration` (by `outcome`, `commit` or
  `rollback`) and `engine.store.busy_wait` (how long beginning a transaction
  took), `engine.daemon.request.duration` (by `operation` and `error_code`),
  `engine.daemon.connections` (up-down) and `engine.follow.lag` (events a
  follow step was behind the run when it read).
- **Attributes** carry ids, names, counts, outcomes and error codes, never a
  run's input or result, a payload or an answer.
- **Not yet:** `capability.call` spans (the effect log's rows are not workflow
  events, so they need their own commit point), and a `daemon.request` span's
  link to the run it starts or acts on.

## `centurion.engine.wire`

New, for the daemon ([ADR-0014](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0014-shared-engine-daemon.md)). It
holds the protocol's framing (`encode_frame`, `frame_reader`), the handshake
(`hello`, `welcome`, `negotiate`) and the message envelope (`request`,
`response`, `event`, `end`, `cancel`, `error`), encoded and parsed over
`centurion.engine.json`. It has no sockets and no workflow concepts: the
daemon's transport and its client both use it. Operation arguments and
results pass through as JSON text. The contract is the
[protocol](../protocol.md), and the golden frames under
`src/libs/wire/testdata/golden/` pin it.
