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

Replaces `etc.log` for the engine: `trace` to `critical` with
`std::format` strings, a minimum level (`info` by default), and a
replaceable sink. A consumer calls `set_sink` to route engine messages into
its own logging; without one, messages go to stderr through Quill's
background thread, which starts on the first message the default sink
receives. Messages below the minimum level are never formatted.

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

The tests in `src/libs/telemetry/` are the contract, against a fake collector
on loopback. The engine emits no signals yet: the run lifecycle's spans and
metrics, and the bridge from `centurion.engine.log`, come next in the same
change.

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
