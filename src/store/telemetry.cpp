/// @file
/// @brief The run lifecycle's spans and metrics: made from each workflow event as `insert_event` appends it,
/// and emitted only after the transaction that holds it commits.
///
/// This is the one commit point for every step of a run: every workflow event goes through `insert_event`, and
/// `sqlite::after_commit` holds what is made from it until the outermost transaction commits, or drops it on a
/// rollback. Workflow evaluation, which replays history, appends nothing and so emits nothing; a committed event is
/// never appended again, so a restart cannot emit a step twice. A span closed by an event has the id
/// `span_id_of(run, sequence)`; a run's own span, which its steps and its children name as their parent before it
/// closes, has `span_id_of(run, 0)`, and an activity attempt's span, which a consumer's own spans name as their parent
/// while the attempt runs, has `span_id_of(attempt_id, 0)`. A trace is a root run: its id is the root run's id.
module;

#include <sqlite3.h>

module centurion.engine.store;

import std;
import centurion.engine.log;
import centurion.engine.telemetry;
import :detail;

/// @cond internal
namespace centurion::engine::store::detail {

namespace {

namespace telemetry = centurion::engine::telemetry;

// The workflow worker's liveness journal (`workflow::liveness_journal_event_type`): a record an evaluation appends
// before its outcome, so it does not close the evaluation.
constexpr std::string_view liveness_event_type = "liveness.decided";

constexpr std::array terminal_event_types{
    std::string_view{"workflow.completed"},
    std::string_view{"workflow.failed"},
    std::string_view{"workflow.cancelled"},
    std::string_view{"workflow.nondeterministic"},
};

// The events that end an activity attempt: its result, its failure (retried, parked or final) or its cancellation.
constexpr std::array attempt_event_types{
    std::string_view{"activity.completed"},       std::string_view{"activity.failed"},
    std::string_view{"activity.retry_scheduled"}, std::string_view{"activity.reconciliation_required"},
    std::string_view{"activity.cancelled"},
};

// What the spans of a run need to know about it.
struct run_facts {
  std::string                root_run_id_;
  std::optional<std::string> parent_run_id_;
  std::optional<std::string> started_by_run_id_;
  std::string                definition_;
  timestamp                  created_at_;
};

// A run's latest event before the one being appended, not counting liveness journal records.
struct prior_event {
  std::uint64_t sequence_;
  std::string   event_type_;
  timestamp     created_at_;
};

// An activity's latest attempt and its contract.
struct attempt_facts {
  std::string                 attempt_id_;
  std::int64_t                ordinal_;
  timestamp                   started_at_;
  std::optional<timestamp>    completed_at_;
  std::string                 status_;
  std::string                 activity_type_;
  std::optional<std::string>  contract_;
  std::optional<std::int64_t> contract_version_;
  std::optional<std::string>  error_class_;
  std::optional<timestamp>    retry_after_at_;
  timestamp                   activity_created_at_;
  std::optional<timestamp>    ready_at_; // when the attempt before this one left the activity ready to claim again
};

auto text_at(sqlite3_stmt* row, int column) -> std::optional<std::string> {
  auto const* value = sqlite3_column_text(row, column);
  if (value == nullptr) {
    return std::nullopt;
  }
  return std::string(reinterpret_cast<char const*>(value), static_cast<std::size_t>(sqlite3_column_bytes(row, column)));
}

auto read_run_facts(sqlite3* connection, std::string_view run_id) -> std::optional<run_facts> {
  statement query;
  if (!query.prepare(connection, R"sql(
SELECT r.root_run_id, r.parent_run_id, r.started_by_run_id, d.name, r.created_at
FROM workflow_runs r JOIN workflow_definitions d ON d.id = r.definition_id
WHERE r.id = ?1
)sql") ||
      !bind_text(connection, query.get(), 1, run_id, "bind telemetry run id") || sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::nullopt;
  }
  auto root       = text_at(query.get(), 0);
  auto definition = text_at(query.get(), 3);
  if (!root || !definition) {
    return std::nullopt;
  }
  return run_facts{.root_run_id_       = std::move(*root),
                   .parent_run_id_     = text_at(query.get(), 1),
                   .started_by_run_id_ = text_at(query.get(), 2),
                   .definition_        = std::move(*definition),
                   .created_at_        = from_milliseconds(sqlite3_column_int64(query.get(), 4))};
}

auto read_prior_event(sqlite3* connection, std::string_view run_id, std::uint64_t sequence) -> std::optional<prior_event> {
  statement query;
  if (!query.prepare(connection, R"sql(
SELECT sequence, event_type, created_at FROM workflow_events
WHERE run_id = ?1 AND sequence < ?2 AND event_type <> ?3
ORDER BY sequence DESC LIMIT 1
)sql") ||
      !bind_text(connection, query.get(), 1, run_id, "bind telemetry run id") ||
      sqlite3_bind_int64(query.get(), 2, static_cast<std::int64_t>(sequence)) != SQLITE_OK ||
      !bind_text(connection, query.get(), 3, liveness_event_type, "bind liveness type") ||
      sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::nullopt;
  }
  auto type = text_at(query.get(), 1);
  if (!type) {
    return std::nullopt;
  }
  return prior_event{.sequence_   = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 0)),
                     .event_type_ = std::move(*type),
                     .created_at_ = from_milliseconds(sqlite3_column_int64(query.get(), 2))};
}

auto read_attempt_facts(sqlite3* connection, std::string_view activity_id) -> std::optional<attempt_facts> {
  statement query;
  if (!query.prepare(connection, R"sql(
SELECT t.id, t.ordinal, t.started_at, t.completed_at, t.status, a.activity_type, c.qualified_name, c.contract_version,
       t.error_class, t.retry_after_at, a.created_at,
       (SELECT coalesce(p.retry_after_at, p.completed_at) FROM activity_attempts p
        WHERE p.activity_id = t.activity_id AND p.ordinal = t.ordinal - 1)
FROM activity_attempts t
JOIN activities a ON a.id = t.activity_id
LEFT JOIN activity_contracts c ON c.id = a.contract_id
WHERE t.activity_id = ?1
ORDER BY t.ordinal DESC LIMIT 1
)sql") ||
      !bind_text(connection, query.get(), 1, activity_id, "bind telemetry activity id") ||
      sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::nullopt;
  }
  auto id     = text_at(query.get(), 0);
  auto status = text_at(query.get(), 4);
  auto type   = text_at(query.get(), 5);
  if (!id || !status || !type) {
    return std::nullopt;
  }
  auto const completed     = sqlite3_column_type(query.get(), 3) == SQLITE_NULL
                                 ? std::optional<timestamp>{}
                                 : std::optional<timestamp>{from_milliseconds(sqlite3_column_int64(query.get(), 3))};
  auto const version       = sqlite3_column_type(query.get(), 7) == SQLITE_NULL
                                 ? std::optional<std::int64_t>{}
                                 : std::optional<std::int64_t>{sqlite3_column_int64(query.get(), 7)};
  auto const optional_time = [&](int column) {
    return sqlite3_column_type(query.get(), column) == SQLITE_NULL
               ? std::optional<timestamp>{}
               : std::optional<timestamp>{from_milliseconds(sqlite3_column_int64(query.get(), column))};
  };
  return attempt_facts{.attempt_id_          = std::move(*id),
                       .ordinal_             = sqlite3_column_int64(query.get(), 1),
                       .started_at_          = from_milliseconds(sqlite3_column_int64(query.get(), 2)),
                       .completed_at_        = completed,
                       .status_              = std::move(*status),
                       .activity_type_       = std::move(*type),
                       .contract_            = text_at(query.get(), 6),
                       .contract_version_    = version,
                       .error_class_         = text_at(query.get(), 8),
                       .retry_after_at_      = optional_time(9),
                       .activity_created_at_ = from_milliseconds(sqlite3_column_int64(query.get(), 10)),
                       .ready_at_            = optional_time(11)};
}

auto milliseconds_between(timestamp from, timestamp to) -> double {
  return static_cast<double>((to - from).count());
}

auto histogram(std::string name, std::string unit, double value, telemetry::attributes attributes, timestamp at)
    -> telemetry::metric_point {
  return telemetry::metric_point{.name_       = std::move(name),
                                 .unit_       = std::move(unit),
                                 .instrument_ = telemetry::instrument::histogram,
                                 .value_      = value,
                                 .attributes_ = std::move(attributes),
                                 .time_       = at};
}

auto text(std::string key, std::string value) -> telemetry::attribute {
  return telemetry::attribute{.key_ = std::move(key), .value_ = std::move(value)};
}

auto integer(std::string key, std::int64_t value) -> telemetry::attribute {
  return telemetry::attribute{.key_ = std::move(key), .value_ = value};
}

auto boolean(std::string key, bool value) -> telemetry::attribute {
  return telemetry::attribute{.key_ = std::move(key), .value_ = value};
}

auto counter(std::string name, std::string unit, telemetry::attributes attributes, timestamp at) -> telemetry::metric_point {
  return telemetry::metric_point{.name_       = std::move(name),
                                 .unit_       = std::move(unit),
                                 .instrument_ = telemetry::instrument::counter,
                                 .value_      = 1.0,
                                 .attributes_ = std::move(attributes),
                                 .time_       = at};
}

// What one event's commit emits.
struct signals {
  std::vector<telemetry::span>         spans_;
  std::vector<telemetry::metric_point> metrics_;
  std::vector<telemetry::log_record>   logs_;
};

// Reads one value of a JSON document by SQLite's `json_extract`, as text; empty when the path is absent or not text.
auto json_text(sqlite3* connection, std::string_view document, std::string_view path) -> std::optional<std::string> {
  statement query;
  if (!query.prepare(connection, "SELECT CASE WHEN json_valid(?1) THEN json_extract(?1, ?2) END") ||
      !bind_text(connection, query.get(), 1, document, "bind telemetry json") ||
      !bind_text(connection, query.get(), 2, path, "bind telemetry json path") || sqlite3_step(query.get()) != SQLITE_ROW ||
      sqlite3_column_type(query.get(), 0) != SQLITE_TEXT) {
    return std::nullopt;
  }
  return text_at(query.get(), 0);
}

auto count_one(sqlite3* connection, std::string_view sql, std::string_view run_id) -> std::int64_t {
  statement query;
  if (!query.prepare(connection, sql) || !bind_text(connection, query.get(), 1, run_id, "bind telemetry run id") ||
      sqlite3_step(query.get()) != SQLITE_ROW) {
    return 0;
  }
  return sqlite3_column_int64(query.get(), 0);
}

// The name of an outcome without its event family: `workflow.failed` is `failed`.
auto outcome_name(std::string_view event_type) -> std::string {
  auto const dot = event_type.find('.');
  return std::string{dot == std::string_view::npos ? event_type : event_type.substr(dot + 1)};
}

auto log_of(telemetry::severity level, std::string body, std::string_view component, telemetry::attributes fields,
            log::trace_context const& trace, timestamp at) -> telemetry::log_record {
  auto item = telemetry::log_record{.time_       = at,
                                    .severity_   = level,
                                    .body_       = std::move(body),
                                    .attributes_ = {text("component", std::string{component})},
                                    .trace_id_   = trace.trace_id_,
                                    .span_id_    = trace.span_id_};
  item.attributes_.insert(item.attributes_.end(), std::make_move_iterator(fields.begin()), std::make_move_iterator(fields.end()));
  return item;
}

// The failure code a terminal event records: the failure's own code, never its message.
auto failure_code(sqlite3* connection, workflow_event const& event) -> std::optional<std::string> {
  if (event.event_type_ == "workflow.completed") {
    return std::nullopt;
  }
  if (event.event_type_ == "workflow.nondeterministic") {
    return "nondeterministic";
  }
  if (event.event_type_ == "workflow.cancelled") {
    return "cancelled";
  }
  auto code = json_text(connection, event.payload_json_, "$.error.code");
  return code.value_or("workflow_failed");
}

// The signals a run received, as the events of its span: the name of each and when it arrived, the first 64.
auto signal_events(sqlite3* connection, std::string_view run_id) -> std::vector<telemetry::span_event> {
  auto      out = std::vector<telemetry::span_event>{};
  statement query;
  if (!query.prepare(connection, R"sql(
SELECT created_at, json_extract(payload_json, '$.name') FROM workflow_events
WHERE run_id = ?1 AND event_type = 'signal.received' ORDER BY sequence LIMIT 64
)sql") ||
      !bind_text(connection, query.get(), 1, run_id, "bind telemetry run id")) {
    return out;
  }
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    out.push_back(telemetry::span_event{.time_       = from_milliseconds(sqlite3_column_int64(query.get(), 0)),
                                        .name_       = "signal.received",
                                        .attributes_ = {text("signal", text_at(query.get(), 1).value_or(std::string{}))}});
  }
  return out;
}

// The runs a run started: its owned children and the runs it started detached.
constexpr std::string_view children_sql = "SELECT count(*) FROM workflow_runs WHERE parent_run_id = ?1 OR started_by_run_id = ?1";

auto run_span(sqlite3* connection, workflow_event const& event, run_facts const& run, std::optional<std::string> const& code,
              std::int64_t children) -> telemetry::span {
  auto item = telemetry::span{
      .trace_id_       = telemetry::trace_id_of(run.root_run_id_),
      .span_id_        = telemetry::span_id_of(event.run_id_, 0),
      .parent_span_id_ = std::nullopt,
      .name_           = "run",
      .kind_           = telemetry::span_kind::internal,
      .start_          = run.created_at_,
      .end_            = event.created_at_,
      .status_         = event.event_type_ == "workflow.completed" ? telemetry::span_status::ok : telemetry::span_status::error,
      .attributes_     = {text("run_id", event.run_id_), text("definition", run.definition_), text("outcome", event.event_type_),
                          integer("events", static_cast<std::int64_t>(event.sequence_)), integer("children", children)},
      .links_          = {},
  };
  if (code) {
    item.attributes_.push_back(text("error_code", *code));
  }
  item.events_ = signal_events(connection, event.run_id_);
  // A child run's span is a child of its parent's, in the root run's trace.
  if (run.parent_run_id_) {
    item.parent_span_id_ = telemetry::span_id_of(*run.parent_run_id_, 0);
    item.attributes_.push_back(text("parent_run_id", *run.parent_run_id_));
  }
  // A detached run starts a trace of its own, linked to the run that started it.
  if (run.started_by_run_id_) {
    if (auto const starter = read_run_facts(connection, *run.started_by_run_id_)) {
      item.links_.push_back(telemetry::span_link{.trace_id_   = telemetry::trace_id_of(starter->root_run_id_),
                                                 .span_id_    = telemetry::span_id_of(*run.started_by_run_id_, 0),
                                                 .attributes_ = {text("relation", "started_by")}});
    }
  }
  return item;
}

// A run's identifying fields for a log record.
auto run_fields(workflow_event const& event, run_facts const& run) -> telemetry::attributes {
  auto fields = telemetry::attributes{text("run_id", event.run_id_), text("root_run_id", run.root_run_id_)};
  if (run.parent_run_id_) {
    fields.push_back(text("parent_run_id", *run.parent_run_id_));
  }
  fields.push_back(text("definition", run.definition_));
  return fields;
}

auto observe_run_start(workflow_event const& event, run_facts const& run, signals& out) -> void {
  out.logs_.push_back(log_of(telemetry::severity::info, "run started", "engine.run", run_fields(event, run),
                             telemetry::run_trace(run.root_run_id_, event.run_id_), event.created_at_));
}

auto observe_run_end(sqlite3* connection, workflow_event const& event, run_facts const& run, signals& out) -> void {
  auto const code     = failure_code(connection, event);
  auto const children = count_one(connection, children_sql, event.run_id_);
  auto const outcome  = outcome_name(event.event_type_);
  auto const elapsed  = milliseconds_between(run.created_at_, event.created_at_);
  auto const labels   = [&] { return telemetry::attributes{text("definition", run.definition_), text("outcome", outcome)}; };
  out.spans_.push_back(run_span(connection, event, run, code, children));
  out.metrics_.push_back(counter("engine.run.completed", "{run}", labels(), event.created_at_));
  out.metrics_.push_back(histogram("engine.run.duration", "ms", elapsed,
                                   {text("definition", run.definition_), text("outcome", outcome)}, event.created_at_));
  auto fields = run_fields(event, run);
  fields.push_back(text("outcome", outcome));
  if (code) {
    fields.push_back(text("error_code", *code));
  }
  fields.push_back(integer("duration_ms", static_cast<std::int64_t>(elapsed)));
  fields.push_back(integer("events", static_cast<std::int64_t>(event.sequence_)));
  fields.push_back(integer("children", children));
  out.logs_.push_back(log_of(event.event_type_ == "workflow.completed" ? telemetry::severity::info : telemetry::severity::warn,
                             "run ended", "engine.run", std::move(fields), telemetry::run_trace(run.root_run_id_, event.run_id_),
                             event.created_at_));
}

auto observe_signal(sqlite3* connection, workflow_event const& event, run_facts const& run, signals& out) -> void {
  out.metrics_.push_back(counter("engine.signal.received", "{signal}", {text("definition", run.definition_)}, event.created_at_));
  auto fields = run_fields(event, run);
  fields.push_back(text("signal", json_text(connection, event.payload_json_, "$.name").value_or(std::string{})));
  out.logs_.push_back(log_of(telemetry::severity::info, "signal received", "engine.run", std::move(fields),
                             telemetry::run_trace(run.root_run_id_, event.run_id_), event.created_at_));
}

auto observe_attempt(sqlite3* connection, workflow_event const& event, run_facts const& run, signals& out) -> void {
  if (!event.activity_id_) {
    return;
  }
  auto const attempt = read_attempt_facts(connection, *event.activity_id_);
  // Only the attempt this event ends: one that ended earlier (a cancellation while waiting to retry) was closed by its
  // own event, and an activity cancelled before any claim has no attempt.
  if (!attempt || attempt->status_ == "running" || attempt->completed_at_ != event.created_at_) {
    return;
  }
  auto const contract  = attempt->contract_.value_or(attempt->activity_type_);
  auto const completed = attempt->status_ == "completed";
  auto const retrying  = event.event_type_ == "activity.retry_scheduled";
  auto const final     = !completed && !retrying;
  auto const code      = attempt->error_class_ ? std::optional{*attempt->error_class_} : std::optional<std::string>{};
  auto const retry_in  = retrying && attempt->retry_after_at_
                             ? std::optional{static_cast<std::int64_t>(std::max(
                                   (*attempt->retry_after_at_ - event.created_at_).count(), std::chrono::milliseconds::rep{0}))}
                             : std::optional<std::int64_t>{};
  auto       item      = telemetry::span{
      .trace_id_ = telemetry::trace_id_of(run.root_run_id_),
      // The attempt's id, so a consumer's spans for work done during the attempt can name it as their parent.
      .span_id_        = telemetry::span_id_of(attempt->attempt_id_, 0),
      .parent_span_id_ = telemetry::span_id_of(event.run_id_, 0),
      .name_           = "activity.attempt",
      .kind_           = telemetry::span_kind::internal,
      .start_          = attempt->started_at_,
      .end_            = event.created_at_,
      .status_         = completed ? telemetry::span_status::ok : telemetry::span_status::error,
      .attributes_     = {text("run_id", event.run_id_), text("activity_id", *event.activity_id_),
                          text("attempt_id", attempt->attempt_id_), integer("attempt", attempt->ordinal_),
                          text("activity_type", attempt->activity_type_), text("contract", contract),
                          text("outcome", event.event_type_)},
      .links_          = {},
  };
  if (attempt->contract_version_) {
    item.attributes_.push_back(integer("contract_version", *attempt->contract_version_));
  }
  if (code) {
    item.attributes_.push_back(text("error_code", *code));
  }
  if (!completed) {
    item.attributes_.push_back(boolean("final", final));
  }
  if (retry_in) {
    item.attributes_.push_back(integer("retry_in_ms", *retry_in));
  }
  out.spans_.push_back(std::move(item));
  out.metrics_.push_back(histogram("engine.activity.duration", "ms",
                                   milliseconds_between(attempt->started_at_, event.created_at_),
                                   {text("contract", contract), text("outcome", attempt->status_)}, event.created_at_));
  // From when the attempt could be claimed (the activity's creation, or the previous attempt's retry time) to its claim.
  auto const ready = attempt->ready_at_.value_or(attempt->activity_created_at_);
  out.metrics_.push_back(histogram("engine.activity.pickup_delay", "ms",
                                   std::max(milliseconds_between(ready, attempt->started_at_), 0.0), {text("contract", contract)},
                                   event.created_at_));
  if (retrying) {
    out.metrics_.push_back(counter("engine.activity.retries", "{retry}",
                                   {text("contract", contract), text("error_code", code.value_or("unknown"))},
                                   event.created_at_));
  }
  if (!completed && event.event_type_ != "activity.cancelled") {
    auto fields = telemetry::attributes{text("run_id", event.run_id_), text("activity_id", *event.activity_id_),
                                        text("attempt_id", attempt->attempt_id_), integer("attempt", attempt->ordinal_),
                                        text("contract", contract)};
    if (code) {
      fields.push_back(text("error_code", *code));
    }
    if (retry_in) {
      fields.push_back(integer("retry_in_ms", *retry_in));
    }
    fields.push_back(boolean("final", final));
    out.logs_.push_back(log_of(final ? telemetry::severity::error : telemetry::severity::warn, "activity attempt failed",
                               "engine.activity", std::move(fields), telemetry::run_trace(run.root_run_id_, event.run_id_),
                               event.created_at_));
  }
}

auto observe(sqlite3* connection, workflow_event const& event) -> signals {
  auto out = signals{};
  if (event.event_type_ == liveness_event_type) {
    return out;
  }
  auto const run = read_run_facts(connection, event.run_id_);
  if (!run) {
    return out;
  }
  auto const prior = read_prior_event(connection, event.run_id_, event.sequence_);
  if (event.event_type_ == "workflow.started") {
    observe_run_start(event, *run, out);
  } else if (event.event_type_ == "workflow.running") {
    // Picked up: how long the run waited since the event that made it runnable.
    if (prior) {
      out.metrics_.push_back(histogram("engine.run.pickup_delay", "ms",
                                       milliseconds_between(prior->created_at_, event.created_at_),
                                       {text("definition", run->definition_)}, event.created_at_));
    }
  } else if (prior && prior->event_type_ == "workflow.running") {
    // The first event after a dispatch ends that evaluation: its outcome, or whatever took the run back.
    auto const replayed = static_cast<std::int64_t>(prior->sequence_ - 1U);
    out.spans_.push_back(telemetry::span{
        .trace_id_       = telemetry::trace_id_of(run->root_run_id_),
        .span_id_        = telemetry::span_id_of(event.run_id_, event.sequence_),
        .parent_span_id_ = telemetry::span_id_of(event.run_id_, 0),
        .name_           = "evaluation",
        .kind_           = telemetry::span_kind::internal,
        .start_          = prior->created_at_,
        .end_            = event.created_at_,
        .status_         = telemetry::span_status::unset,
        .attributes_ = {text("run_id", event.run_id_), text("definition", run->definition_), integer("events_replayed", replayed),
                        text("outcome", event.event_type_)},
        .links_      = {},
    });
    auto const& definition = run->definition_;
    out.metrics_.push_back(histogram("engine.evaluation.duration", "ms",
                                     milliseconds_between(prior->created_at_, event.created_at_),
                                     {text("definition", definition)}, event.created_at_));
    out.metrics_.push_back(histogram("engine.evaluation.events_replayed", "{event}", static_cast<double>(replayed),
                                     {text("definition", definition)}, event.created_at_));
  }
  if (event.event_type_ == "signal.received") {
    observe_signal(connection, event, *run, out);
  }
  if (event.event_type_ == "timer.fired") {
    out.metrics_.push_back(counter("engine.timer.fired", "{timer}", {text("definition", run->definition_)}, event.created_at_));
  }
  if (std::ranges::contains(attempt_event_types, event.event_type_)) {
    observe_attempt(connection, event, *run, out);
  }
  if (std::ranges::contains(terminal_event_types, event.event_type_)) {
    observe_run_end(connection, event, *run, out);
  }
  return out;
}

// A string attribute's value, or none.
auto log_text(telemetry::attributes const& attributes, std::string_view key) -> std::optional<std::string> {
  for (auto const& attribute : attributes) {
    if (attribute.key_ == key) {
      if (auto const* value = std::get_if<std::string>(&attribute.value_)) {
        return *value;
      }
    }
  }
  return std::nullopt;
}

// A label whose values come from workflows or consumers is bounded as the signals leave, once their transaction has
// committed: a rolled-back transaction admits no value, so it uses no slot of a label's budget. A metric point's
// `definition`, `contract` and `error_code` are guarded under the metric's name; an error code that only a span or a
// log record carries is guarded under the name of the signal it belongs to, `engine.run` or `engine.activity`.
auto guard_attributes(std::string_view metric, telemetry::attributes& attributes, std::span<std::string_view const> keys)
    -> void {
  for (auto& attribute : attributes) {
    auto* held = std::get_if<std::string>(&attribute.value_);
    if (held != nullptr && std::ranges::contains(keys, attribute.key_)) {
      *held = telemetry::bounded_label(metric, attribute.key_, *held);
    }
  }
}

auto guard_labels(signals& made) -> void {
  constexpr std::array metric_labels{std::string_view{"definition"}, std::string_view{"contract"},
                                     std::string_view{"error_code"}};
  constexpr std::array code_label{std::string_view{"error_code"}};
  for (auto& item : made.spans_) {
    guard_attributes(item.name_ == "run" ? "engine.run" : "engine.activity", item.attributes_, code_label);
  }
  for (auto& item : made.metrics_) {
    guard_attributes(item.name_, item.attributes_, metric_labels);
  }
  for (auto& item : made.logs_) {
    auto const component = log_text(item.attributes_, "component");
    guard_attributes(component.value_or("engine.run"), item.attributes_, code_label);
  }
}

} // namespace

auto observe_pruned(sqlite3* connection, std::int64_t runs, std::int64_t rows, std::int64_t bytes) -> void {
  if (rows == 0 || !telemetry::installed()) {
    return;
  }
  auto const at = std::chrono::system_clock::now();
  sqlite::after_commit(connection, [=] {
    telemetry::emit(telemetry::metric_point{.name_       = "engine.effects.pruned",
                                            .unit_       = "{row}",
                                            .instrument_ = telemetry::instrument::counter,
                                            .value_      = static_cast<double>(rows),
                                            .attributes_ = {},
                                            .time_       = at});
    telemetry::emit(telemetry::log_record{.time_       = at,
                                          .severity_   = telemetry::severity::info,
                                          .body_       = "effects pruned",
                                          .attributes_ = {text("component", "engine.effects"), integer("runs", runs),
                                                          integer("rows", rows), integer("bytes", bytes)},
                                          .trace_id_   = std::nullopt,
                                          .span_id_    = std::nullopt});
  });
}

auto observe_event(sqlite3* connection, workflow_event const& event) -> void {
  if (!telemetry::installed()) {
    return;
  }
  auto made = observe(connection, event);
  if (made.spans_.empty() && made.metrics_.empty() && made.logs_.empty()) {
    return;
  }
  sqlite::after_commit(connection, [made = std::move(made)]() mutable {
    guard_labels(made);
    for (auto& item : made.spans_) {
      telemetry::emit(std::move(item));
    }
    for (auto& item : made.metrics_) {
      telemetry::emit(std::move(item));
    }
    for (auto& item : made.logs_) {
      telemetry::emit(std::move(item));
    }
  });
}

} // namespace centurion::engine::store::detail
/// @endcond
