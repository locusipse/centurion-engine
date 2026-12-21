/// @file
/// @brief Engine telemetry: spans, metric points and log records, a replaceable exporter, a batching
/// pipeline, the first-party OTLP/HTTP JSON exporter, and the bridge from `centurion.engine.log`.
///
/// Off by default. Engine code calls `emit` unconditionally (after checking `installed` when building the item would
/// cost anything); with no pipeline installed `emit` returns at once. A host turns telemetry on by installing a
/// pipeline, usually through `install_from`, which reads the `OTEL_*` settings through a lookup the host passes: the
/// library itself reads no environment. The OTLP exporter has no TLS, so it refuses an `https` endpoint and, unless
/// the host allows remote export, any host that is not loopback; a refused endpoint opens no socket.
export module centurion.engine.telemetry;

import std;
import centurion.engine.error;
import centurion.engine.log;

namespace centurion::engine::telemetry {

/// Why an exporter setting was refused.
export enum class error_code : std::uint8_t {
  malformed_endpoint, ///< The endpoint is not an `http://host[:port][/path]` URL.
  tls_unsupported,    ///< The endpoint is `https`; the exporter has no TLS.
  remote_refused,     ///< The host is not loopback and remote export was not allowed.
};

/// The module's classified error.
export using error = error::basic_error<error_code>;

/// A trace's id: 16 bytes.
export using trace_id = std::array<std::uint8_t, 16>;

/// A span's id: 8 bytes.
export using span_id = std::array<std::uint8_t, 8>;

/// One attribute value: a string, an integer, a boolean or a double.
export using attribute_value = std::variant<std::string, std::int64_t, bool, double>;

/// One attribute: a key and its value.
export struct attribute {
  std::string     key_;   ///< The attribute's name, such as `run_id`.
  attribute_value value_; ///< Its value.
};

/// Attributes in the order they were added.
export using attributes = std::vector<attribute>;

/// A span's kind, as OTLP numbers it (internal is 1).
export enum class span_kind : std::uint8_t {
  internal, ///< Work inside the process.
  server,   ///< A request the process answers.
  client,   ///< A request the process makes.
  producer, ///< A message the process sends.
  consumer, ///< A message the process receives.
};

/// A span's status.
export enum class span_status : std::uint8_t {
  unset, ///< Not set; the default.
  ok,    ///< Explicitly successful.
  error, ///< Failed.
};

/// A link from a span to another span, possibly in another trace.
export struct span_link {
  trace_id   trace_id_{};   ///< The linked span's trace.
  span_id    span_id_{};    ///< The linked span.
  attributes attributes_{}; ///< What the link means.
};

/// A point in time inside a span, such as a signal that arrived.
export struct span_event {
  std::chrono::system_clock::time_point time_{};       ///< When it happened.
  std::string                           name_{};       ///< What happened, such as `signal.received`.
  attributes                            attributes_{}; ///< Its ids and names.
};

/// One finished span.
export struct span {
  trace_id                              trace_id_{};                 ///< The trace it belongs to.
  span_id                               span_id_{};                  ///< Its own id.
  std::optional<span_id>                parent_span_id_{};           ///< Its parent; empty for a trace's root.
  std::string                           name_{};                     ///< Its name, such as `run`.
  span_kind                             kind_{span_kind::internal};  ///< Its kind.
  std::chrono::system_clock::time_point start_{};                    ///< When it started.
  std::chrono::system_clock::time_point end_{};                      ///< When it ended.
  span_status                           status_{span_status::unset}; ///< How it ended.
  attributes                            attributes_{};               ///< Ids, names, counts, outcomes, error codes.
  std::vector<span_link>                links_{};                    ///< Links to related spans.
  std::vector<span_event>               events_{};                   ///< What happened inside it.
};

/// What a metric point measures, and so how points of one series combine.
export enum class instrument : std::uint8_t {
  counter,         ///< A monotonic sum: each point adds a non-negative amount.
  up_down_counter, ///< A sum that may go down: each point adds a signed amount.
  histogram,       ///< A distribution: each point is one measurement.
  gauge,           ///< A sampled level: each point is the value now, and the latest point is the series' value.
};

/// One measurement of an instrument. Points with the same name and attributes form one series.
export struct metric_point {
  std::string                           name_{};                          ///< The instrument, such as `engine.activity.duration`.
  std::string                           unit_{};                          ///< Its unit in UCUM, such as `ms`; may be empty.
  instrument                            instrument_{instrument::counter}; ///< How points combine.
  double                                value_{};                         ///< The amount added or the measurement.
  attributes                            attributes_{};                    ///< The series' attributes.
  std::chrono::system_clock::time_point time_{};                          ///< When it was measured.
};

/// A log record's severity.
export enum class severity : std::uint8_t {
  trace,    ///< Fine-grained tracing.
  debug,    ///< Diagnostics for developers.
  info,     ///< Normal operation worth recording.
  warn,     ///< Something unexpected that was handled.
  error,    ///< A failure.
  critical, ///< A failure the process may not survive.
};

/// One structured log record.
export struct log_record {
  std::chrono::system_clock::time_point time_{};                   ///< When it was emitted.
  severity                              severity_{severity::info}; ///< Its severity.
  std::string                           body_{};                   ///< The message.
  attributes                            attributes_{};             ///< The component and the fields.
  std::optional<trace_id>               trace_id_{};               ///< The enclosing span's trace, if any.
  std::optional<span_id>                span_id_{};                ///< The enclosing span, if any.
};

/// Receives a diagnostic about telemetry itself. The default writes to stderr. It must never emit telemetry.
export using diagnostic = std::function<void(std::string_view message)>;

/// Receives batches of each signal from a pipeline's background thread. Called on that thread only.
export class exporter {
public:
  exporter()                                   = default;
  exporter(exporter const&)                    = delete;
  exporter(exporter&&)                         = delete;
  auto operator=(exporter const&) -> exporter& = delete;
  auto operator=(exporter&&) -> exporter&      = delete;
  virtual ~exporter()                          = default;

  /// Sends a batch of spans.
  /// @param batch The spans, at most one batch's worth.
  /// @param deadline When the send must give up.
  /// @return Whether the batch was delivered.
  virtual auto export_spans(std::span<span const> batch, std::chrono::steady_clock::time_point deadline) -> bool = 0;

  /// Sends a batch of metric points.
  /// @param batch The points, at most one batch's worth.
  /// @param deadline When the send must give up.
  /// @return Whether the batch was delivered.
  virtual auto export_metrics(std::span<metric_point const> batch, std::chrono::steady_clock::time_point deadline) -> bool = 0;

  /// Sends a batch of log records.
  /// @param batch The records, at most one batch's worth.
  /// @param deadline When the send must give up.
  /// @return Whether the batch was delivered.
  virtual auto export_logs(std::span<log_record const> batch, std::chrono::steady_clock::time_point deadline) -> bool = 0;
};

/// How a pipeline batches.
export struct batch_options {
  std::size_t               max_batch_{512};         ///< A signal's batch goes when this many items wait.
  std::chrono::milliseconds max_delay_{1000};        ///< ... or this long after its first item, whichever is first.
  std::size_t               max_queue_{2048};        ///< Items queued per signal; when full the oldest is dropped.
  std::chrono::milliseconds export_timeout_{2000};   ///< One send's limit; a send is not retried.
  std::chrono::milliseconds shutdown_timeout_{1000}; ///< How long shutdown spends flushing.
};

/// The name of the counter that counts items a full queue dropped.
export inline constexpr std::string_view dropped_metric = "engine.telemetry.dropped";

/// A bounded, batching queue in front of an exporter, drained by one background thread.
///
/// `submit` never blocks on the exporter: it takes a short lock, appends, and returns. When a signal's queue holds
/// `max_queue_` items the oldest is dropped and counted; the count is reported as the counter `dropped_metric` with
/// the next metrics batch.
export class pipeline {
  struct state;
  std::unique_ptr<state> _state;

public:
  /// Starts the background thread.
  /// @param target The exporter that receives the batches.
  /// @param options How to batch.
  explicit pipeline(std::unique_ptr<exporter> target, batch_options options = {});
  /// Shuts down: flushes for at most `shutdown_timeout_`, then stops the thread.
  ~pipeline();
  pipeline(pipeline const&)                    = delete;
  pipeline(pipeline&&)                         = delete;
  auto operator=(pipeline const&) -> pipeline& = delete;
  auto operator=(pipeline&&) -> pipeline&      = delete;

  /// Queues a span.
  /// @param item The span.
  auto submit(span item) -> void;
  /// Queues a metric point.
  /// @param item The point.
  auto submit(metric_point item) -> void;
  /// Queues a log record.
  /// @param item The record.
  auto submit(log_record item) -> void;

  /// Sends everything queued now and waits until the exporter has returned, or @p timeout passes.
  /// @param timeout The longest wait.
  /// @return Whether the flush completed in time.
  auto flush(std::chrono::milliseconds timeout) -> bool;

  /// Flushes for at most `shutdown_timeout_` and stops the thread. Later submits are discarded. Idempotent.
  auto shutdown() -> void;

  /// Returns how many items full queues have dropped so far.
  /// @return The count.
  [[nodiscard]] auto dropped() const -> std::uint64_t;
};

/// Installs @p active as the process's pipeline; an empty pointer restores the default, which discards everything.
/// @param active The pipeline, or empty.
export auto install(std::shared_ptr<pipeline> active) -> void;

/// Returns whether a pipeline is installed. Check it before building an item that costs anything to build.
/// @return Whether `emit` sends anywhere.
export [[nodiscard]] auto installed() noexcept -> bool;

/// Hands a span to the installed pipeline, if any.
/// @param item The span.
export auto emit(span item) -> void;

/// Hands a metric point to the installed pipeline, if any.
/// @param item The point.
export auto emit(metric_point item) -> void;

/// Hands a log record to the installed pipeline, if any.
/// @param item The record.
export auto emit(log_record item) -> void;

/// The name of the counter that counts values `bounded_label` replaced, by `metric`.
export inline constexpr std::string_view label_overflow_metric = "engine.telemetry.label_overflow";

/// How many distinct values one label of one metric may export before `bounded_label` folds the rest into `other`.
export inline constexpr std::size_t label_value_limit = 64;

/// Returns the value a metric label may carry. A label whose values come from workflows or consumers (a definition, a
/// contract, an error code) passes through here, so a series count cannot grow without bound.
///
/// A value is exported as it is when it matches `^[A-Za-z0-9][A-Za-z0-9._@/:-]{0,63}$` and its metric's label has fewer
/// than `label_value_limit` distinct values so far, counting this one, for the life of the process. The 65th distinct
/// value and any later one, and a value that does not match, become `other`. Each distinct value replaced is counted
/// once in `label_overflow_metric`, up to 1,024 distinct replaced values per label; beyond that every replacement is
/// counted. Thread-safe.
/// @param metric The metric's name, such as `engine.run.completed`; for a label only spans and logs carry, the name of the
///        signal that carries it, such as `engine.run`, which `label_overflow_metric` then reports as given.
/// @param label The label's name, such as `definition`.
/// @param value The value.
/// @return The value to export.
export [[nodiscard]] auto bounded_label(std::string_view metric, std::string_view label, std::string_view value) -> std::string;

/// Returns the trace id a durable identity names: the 16 bytes of a UUID written as 32 hex digits (dashes ignored),
/// such as a root run's UUIDv7, or the first 16 bytes of SHA-256 over @p identity when it is not one.
/// @param identity The identity, such as a root run id.
/// @return The trace id; the same for the same identity in every process.
export [[nodiscard]] auto trace_id_of(std::string_view identity) -> trace_id;

/// Returns the span id of the step that the record at @p sequence of @p identity closes: the first 8 bytes of SHA-256
/// over the identity, a newline and the sequence in decimal. A span is emitted only when
/// its record commits, so the same step has the same id after a restart and is never emitted twice.
/// @param identity The identity, such as a run id.
/// @param sequence The closing record's sequence; 0 names the identity's own span, such as a run's.
/// @return The span id.
export [[nodiscard]] auto span_id_of(std::string_view identity, std::uint64_t sequence) -> span_id;

/// Returns the trace context of a run's own span: the root run's trace and the span `span_id_of(run, 0)`. A log record
/// about a run carries it, so a run's span leads to what was logged about it.
/// @param root_run_id The run's root run; the run itself when it is a root.
/// @param run_id The run.
/// @return The context.
export [[nodiscard]] auto run_trace(std::string_view root_run_id, std::string_view run_id) -> log::trace_context;

/// Returns the log record a `centurion.engine.log` record becomes: its level as the severity, its message as the body,
/// its component as the attribute `component` followed by its fields, and its trace and span ids.
/// @param entry The record.
/// @return The OTLP log record.
export [[nodiscard]] auto to_log_record(log::record const& entry) -> log_record;

/// Makes the sink that bridges `centurion.engine.log` records to OTLP logs: each
/// record goes to @p beside and, when a pipeline is installed, to it through `emit`. A host installs it with
/// `log::set_sink(telemetry::log_sink())` when it installs a pipeline, beside the stderr sink, not instead of it.
/// @param beside The sink that keeps receiving every record; the stderr sink by default, none when empty.
/// @return The sink.
export [[nodiscard]] auto log_sink(log::sink beside = log::stderr_sink()) -> log::sink;

/// Where an OTLP/HTTP exporter posts: `http://host[:port][/base]`.
export struct endpoint {
  std::string   host_{};      ///< The host name or address, without brackets.
  std::uint16_t port_{4318};  ///< The port; OTLP/HTTP's 4318 when the URL names none.
  std::string   base_path_{}; ///< The path below which `/v1/traces` and the others go; no trailing slash.

  /// Returns whether the host is loopback: `localhost`, `127.0.0.0/8` or `::1`.
  /// @return Whether it is.
  [[nodiscard]] auto loopback() const -> bool;
};

/// Parses an OTLP/HTTP endpoint URL and applies the loopback rule.
/// @param url The URL, such as `http://localhost:4318`.
/// @param allow_remote Whether a host that is not loopback is accepted.
/// @return The endpoint; `tls_unsupported` for `https`, `remote_refused` for a host that is not loopback when
/// @p allow_remote is false, `malformed_endpoint` otherwise.
export [[nodiscard]] auto parse_endpoint(std::string_view url, bool allow_remote) -> std::expected<endpoint, error>;

/// Settings of the OTLP/HTTP JSON exporter.
export struct otlp_options {
  endpoint    endpoint_{};     ///< Where to post.
  bool        allow_remote_{}; ///< Whether addresses that are not loopback may be connected to.
  std::string service_name_{}; ///< The resource's `service.name`.
  attributes  resource_{};     ///< Further resource attributes.
  diagnostic  diagnostic_{};   ///< Where failures go, at most once a minute; empty means stderr.
};

/// Makes the first-party OTLP/HTTP JSON exporter: `POST <base>/v1/traces`, `/v1/metrics` and `/v1/logs` with
/// `Content-Type: application/json`, over plain HTTP/1.1, one connection per post. Sums and histograms are
/// cumulative; it keeps at most 2,048 metric series.
/// @param options Its settings.
/// @return The exporter.
export [[nodiscard]] auto make_otlp_http_json(otlp_options options) -> std::unique_ptr<exporter>;

/// Looks up one setting by name; the host passes one, usually over its environment.
export using environment = std::function<std::optional<std::string>(std::string_view name)>;

/// The exporter settings a host's environment selects.
export struct settings {
  endpoint    endpoint_{};     ///< From `OTEL_EXPORTER_OTLP_ENDPOINT`.
  bool        allow_remote_{}; ///< `CENTURION_OTLP_ALLOW_REMOTE=1`.
  std::string service_name_{}; ///< `OTEL_SERVICE_NAME`, or the host's default.
};

/// Reads the exporter settings: `OTEL_EXPORTER_OTLP_ENDPOINT`, `OTEL_SDK_DISABLED`, `OTEL_SERVICE_NAME` and
/// `CENTURION_OTLP_ALLOW_REMOTE`.
/// @param lookup How to read a setting.
/// @param default_service_name The service name when `OTEL_SERVICE_NAME` is unset or empty.
/// @return Empty when telemetry is off (no endpoint, or `OTEL_SDK_DISABLED=true`); the settings; or why the
/// endpoint was refused.
export [[nodiscard]] auto settings_from(environment const& lookup, std::string_view default_service_name)
    -> std::expected<std::optional<settings>, error>;

/// Reads the settings, and when they select an endpoint starts an OTLP/HTTP JSON pipeline and installs it. A
/// refused endpoint is reported once through @p report and nothing is installed, so no socket is opened.
/// @param lookup How to read a setting.
/// @param default_service_name The service name when `OTEL_SERVICE_NAME` is unset or empty.
/// @param report Where the refusal and the exporter's failures go; empty means stderr.
/// @param options How to batch.
/// @return The installed pipeline, or empty when telemetry is off or refused. Shut it down before exit.
export auto install_from(environment const& lookup, std::string_view default_service_name, diagnostic report = {},
                         batch_options options = {}) -> std::shared_ptr<pipeline>;

/// A lookup over the process environment, for a host to pass to `install_from`.
/// @return The lookup.
export [[nodiscard]] auto process_environment() -> environment;

} // namespace centurion::engine::telemetry
