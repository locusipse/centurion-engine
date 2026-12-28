# Libraries

The engine's `src/libs/` modules: facilities with no workflow concepts. Each
module's interface (`*.cppm`) documents its API; this page covers what the
interfaces don't: why a module exists and how it differs from what it
replaced. `error`, `json` and `log` replaced an earlier internal library. The layers and the module map are in the [source layout](../../README.md#source-layout).

## `centurion.engine.error`

`basic_error<Code>`: the one classified-error carrier every module aliases
(`using error = error::basic_error<error_code>;`), carried in
`std::expected`. Same surface as the earlier error type (`code()`, `message()`,
`location()`), so moved code changed only its import.

## `centurion.engine.json`

Replaces the earlier JSON module for the parts the engine uses: `document::parse`,
`value` (`type`, `get<T>`, `get_object`, `get_array`, `at_pointer`,
`at_key`), `object` and `array` iteration, and `writer`. Parsing goes
through Glaze's generic DOM; Glaze stays in the implementation unit.

What it keeps from that module:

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

| | earlier module (simdjson) | `centurion.engine.json` |
|---|---|---|
| Maximum nesting | 1024 | 256 (Glaze's limit) |
| Duplicate keys | kept; lookups return the first | one entry; the last occurrence wins, as in JavaScript and Python |
| Big integers (`parse_options::big_integers_`) | opt-in digit strings | not offered; never used by the engine |
| `parser` reuse, `raw_fragment`, `number(digits)`, `minify` | offered | not offered; never used by the engine |

The tests in `src/libs/json/json.t.cpp` are the contract.

## `centurion.engine.log`

Replaces the earlier logging module for the engine: `trace` to `critical`, a minimum level
(`info` by default), and a replaceable sink. A consumer calls `set_sink` to
route engine records into its own logging; without one, records go to stderr
through Quill's background thread, which starts on the first record the
default sink receives. Records below the minimum level are never built.

- **Structured records** (the shape is project-standards'
  [`log:record-shape`](https://github.com/locusipse/project-standards/blob/main/general/logging.md#logrecord-shape--a-log-record-carries-a-level-a-component-a-fixed-message-and-typed-fields)). A `log::logger` names a
  component, a dotted name such as `engine.workflow`, and writes records of
  a fixed message and typed fields: `logger.warn("activity lease not
  released", {{"run_id", id}, {"error_code", store::code_name(failure.code())}})`. Field keys
  are `snake_case`; values are strings, integers or booleans that identify
  or measure, never a payload, an input, a result or text a user wrote. An
  identifier is a field named for it: `run_id`, `activity_id`,
  `attempt_id`.
- **Local-only fields.** A failure's message can hold a database path or a
  statement, so a record carries the failure's code, in a field that is
  exported, and the message in a field made with `log::field::local`. The
  stderr sink prints both; the bridge to OTLP drops the local one. A new
  record never puts `error().message()` in an ordinary field; the
  `code_name` functions of the store and the scheduler name an error's code.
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

Spans, metric points (counters, up-down counters, histograms, gauges) and log
records, a replaceable `exporter` that receives batches of each, and a
`pipeline` that batches them on one background thread. Engine code calls
`emit` unconditionally; with no pipeline installed, the default, `emit`
returns at once and nothing is sent.

- **Gauges** (`instrument::gauge`) are sampled levels: the latest point of a
  series is its value, exported as an OTLP gauge. A level that goes up and
  down with events is wrong when two processes share a database or one
  restarts, so the runtime reads the backlog from the database instead.
- **Bounded labels.** A label whose values come from workflows or consumers
  (a definition, a contract, an error code) goes through
  `bounded_label(metric, label, value)`. A value is exported as it is when it
  matches `^[A-Za-z0-9][A-Za-z0-9._@/:-]{0,63}$` (so `script:<name>`, the
  definition name of a script run, passes) and its label of its metric has
  held fewer than 64 distinct values for the life of the process; any other
  value is exported as `other`, and each distinct value replaced adds to
  `engine.telemetry.label_overflow{metric}`. The run lifecycle admits its
  values as its signals leave, after the transaction that holds them commits,
  so a rolled-back transaction uses no slot. An error code that only a span or
  a log record carries is guarded under the name of its signal, `engine.run`
  or `engine.activity`, and `metric` then reports that name.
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
  by the fields (a local-only field is dropped), and the record's trace and span ids. A host installs it with
  `log::set_sink(telemetry::log_sink())` when it installs a pipeline.

The tests in `src/libs/telemetry/` are the contract, against a fake collector
on loopback.

### The run lifecycle's signals

Emitted once, at the commit point, never from replay. Every workflow event goes through the store's `insert_event`; with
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
  it closes, so it cannot be keyed by its closing event. An attempt's span has
  `span_id_of(attempt_id, 0)`, derived from the attempt's own id, so a
  consumer can name it as the parent of spans for the work it does during the
  attempt, which are emitted before the attempt ends.
- **Spans.** `run`, from the run's creation to its terminal event
  (`workflow.completed`, `.failed`, `.cancelled`, `.nondeterministic`), with
  `error_code` (the failure's or cancellation's code, never its message),
  `children` (runs it started) and one `signal.received` event per signal it
  took, with the signal's name; a
  child run's is a child of its parent's `run` span in the root's trace, and
  a detached run's links to the run that started it. `evaluation`, from a
  `workflow.running` dispatch to the next event of the run that is not a
  liveness record, with `events_replayed` and the closing event as
  `outcome`. `activity.attempt`, from the attempt's start to the event that
  ends it (`activity.completed`, `.failed`, `.retry_scheduled`,
  `.reconciliation_required`, `.cancelled`), with the contract and its
  version, and, when it did not complete, `error_code`, `final` and, when a
  retry is scheduled, `retry_in_ms`. `daemon.request`, from a request's
  arrival to its answer or its stream's end, with `operation` and
  `error_code` (`ok` when it succeeded); a request whose operation is
  `run.*` and names a run that exists is in that run's trace, as a child of
  its `run` span, and any other request has a trace of its own.
- **Metrics** (milliseconds unless named; none carries a run or attempt id):
  `engine.run.completed` (counter, by `definition` and `outcome`:
  `completed`, `failed`, `cancelled` or `nondeterministic`) and
  `engine.run.duration` (creation to the terminal event, same labels),
  `engine.run.pickup_delay` (from the event that made a run runnable to its
  dispatch), `engine.evaluation.duration`, `engine.evaluation.events_replayed`
  (events), `engine.activity.duration` (by `contract` and `outcome`),
  `engine.activity.pickup_delay` (by `contract`: from when an attempt could be
  claimed, the activity's creation or the previous attempt's retry time, to its
  claim; recorded when the attempt ends), `engine.activity.retries` (by
  `contract` and `error_code`), `engine.activity.lease_lost` (by `contract`: a
  worker's renewal was refused because the lease was no longer its own, as
  when it expired or another process's recovery took the activity over; a
  renewal that failed inside the database, such as a busy one, and a lease
  that could not be released are not counted), `engine.signal.received` and
  `engine.timer.fired` (by `definition`), `engine.activities.recovered` (activities
  that startup or a pass's recovery found with an expired lease, by `kind`:
  `returned_to_pending` or `parked`), `engine.effects.pruned` (rows whose payloads
  pruning dropped),
  `engine.store.transaction.duration` (by `outcome`, `commit` or
  `rollback`) and `engine.store.busy_wait` (how long beginning a transaction
  took), `engine.daemon.request.duration` (by `operation` and `error_code`),
  `engine.daemon.connections` (up-down), `engine.follow.lag` (events a
  follow step was behind the run when it read) and
  `engine.telemetry.label_overflow` (by `metric`), and `engine.pool.wait` (by
  `pool` and `holder`, `activity` or `caller`: how long a request had waited for
  a slot when its grant committed, zero when it never waited).
- **Gauges**, sampled from the database by the runtime's scheduler thread on
  its first pass and then every `gauge_interval_` (15 seconds), with one
  statement: `engine.runs.active` (by `status`: `pending`, `running`,
  `waiting`, `suspended`, which includes paused), `engine.activities.pending`,
  `engine.activities.parked` and `engine.timers.armed`. Two processes on
  one database report the same values, so a dashboard takes the maximum across
  instances, not the sum.
- **Log records**, emitted at the same commit points, with the run's trace and
  span ids: `run started` and `run ended` (component `engine.run`; `run ended`
  is `warn` unless the run completed, with `outcome`, `error_code`,
  `duration_ms`, `events` and `children`), `signal received` (with the
  signal's name), `activity attempt failed` (component `engine.activity`, with
  `attempt`, `contract`, `error_code`, `retry_in_ms` and `final`; `warn`, or
  `error` when final) and `effects pruned` (`runs`, `rows`, `bytes`). They go to
  the pipeline directly, so a host that installed one exports them whatever
  its log level.
- **Attributes** carry ids, names, counts, outcomes and error codes, never a
  run's input or result, a payload, an answer or a failure's message. An
  `error_code` is a short code: a workflow's own failure code (checked against
  the label shape above) or an activity's error class.
- **Not yet:** `capability.call` spans (the effect log's rows are not workflow
  events, so they need their own commit point).

## `centurion.engine.wire`

New, for the daemon. It holds the protocol's framing (`encode_frame`, `frame_reader`), the handshake
(`hello`, `welcome`, `negotiate`) and the message envelope (`request`,
`response`, `event`, `end`, `cancel`, `error`), encoded and parsed over
`centurion.engine.json`. It has no sockets and no workflow concepts: the
daemon's transport and its client both use it. Operation arguments and
results pass through as JSON text. The contract is the
[protocol](../protocol.md), and the golden frames under
`src/libs/wire/testdata/golden/` pin it.
