/// @file
/// @brief The run lifecycle's spans and metrics (ADR-0104): made from each workflow event as `insert_event` appends it,
/// and emitted only after the transaction that holds it commits.
///
/// This is the one commit point for every step of a run: every workflow event goes through `insert_event`, and
/// `sqlite::after_commit` holds what is made from it until the outermost transaction commits, or drops it on a
/// rollback. Workflow evaluation, which replays history, appends nothing and so emits nothing; a committed event is
/// never appended again, so a restart cannot emit a step twice. A span closed by an event has the id
/// `span_id_of(run, sequence)`; a run's own span, which its steps and its children name as their parent before it
/// closes, has `span_id_of(run, 0)`. A trace is a root run: its id is the root run's id.
module;

#include <sqlite3.h>

module centurion.engine.store;

import std;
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
SELECT t.id, t.ordinal, t.started_at, t.completed_at, t.status, a.activity_type, c.qualified_name, c.contract_version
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
  auto const completed = sqlite3_column_type(query.get(), 3) == SQLITE_NULL
                             ? std::optional<timestamp>{}
                             : std::optional<timestamp>{from_milliseconds(sqlite3_column_int64(query.get(), 3))};
  auto const version   = sqlite3_column_type(query.get(), 7) == SQLITE_NULL
                             ? std::optional<std::int64_t>{}
                             : std::optional<std::int64_t>{sqlite3_column_int64(query.get(), 7)};
  return attempt_facts{.attempt_id_       = std::move(*id),
                       .ordinal_          = sqlite3_column_int64(query.get(), 1),
                       .started_at_       = from_milliseconds(sqlite3_column_int64(query.get(), 2)),
                       .completed_at_     = completed,
                       .status_           = std::move(*status),
                       .activity_type_    = std::move(*type),
                       .contract_         = text_at(query.get(), 6),
                       .contract_version_ = version};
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

// What one event's commit emits.
struct signals {
  std::vector<telemetry::span>         spans_;
  std::vector<telemetry::metric_point> metrics_;
};

auto run_span(sqlite3* connection, workflow_event const& event, run_facts const& run) -> telemetry::span {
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
                          integer("events", static_cast<std::int64_t>(event.sequence_))},
      .links_          = {},
  };
  // A child run's span is a child of its parent's (ADR-0015), in the root run's trace.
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
  auto const contract = attempt->contract_.value_or(attempt->activity_type_);
  auto       item     = telemetry::span{
      .trace_id_       = telemetry::trace_id_of(run.root_run_id_),
      .span_id_        = telemetry::span_id_of(event.run_id_, event.sequence_),
      .parent_span_id_ = telemetry::span_id_of(event.run_id_, 0),
      .name_           = "activity.attempt",
      .kind_           = telemetry::span_kind::internal,
      .start_          = attempt->started_at_,
      .end_            = event.created_at_,
      .status_         = attempt->status_ == "completed" ? telemetry::span_status::ok : telemetry::span_status::error,
      .attributes_     = {text("run_id", event.run_id_), text("activity_id", *event.activity_id_),
                          text("attempt_id", attempt->attempt_id_), integer("attempt", attempt->ordinal_),
                          text("activity_type", attempt->activity_type_), text("contract", contract),
                          text("outcome", event.event_type_)},
      .links_          = {},
  };
  if (attempt->contract_version_) {
    item.attributes_.push_back(integer("contract_version", *attempt->contract_version_));
  }
  out.spans_.push_back(std::move(item));
  out.metrics_.push_back(histogram("engine.activity.duration", "ms",
                                   milliseconds_between(attempt->started_at_, event.created_at_),
                                   {text("contract", contract), text("outcome", attempt->status_)}, event.created_at_));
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
  if (event.event_type_ == "workflow.running") {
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
    out.metrics_.push_back(histogram("engine.evaluation.duration", "ms",
                                     milliseconds_between(prior->created_at_, event.created_at_),
                                     {text("definition", run->definition_)}, event.created_at_));
    out.metrics_.push_back(histogram("engine.evaluation.events_replayed", "{event}", static_cast<double>(replayed),
                                     {text("definition", run->definition_)}, event.created_at_));
  }
  if (std::ranges::contains(attempt_event_types, event.event_type_)) {
    observe_attempt(connection, event, *run, out);
  }
  if (std::ranges::contains(terminal_event_types, event.event_type_)) {
    out.spans_.push_back(run_span(connection, event, *run));
  }
  return out;
}

} // namespace

auto observe_event(sqlite3* connection, workflow_event const& event) -> void {
  if (!telemetry::installed()) {
    return;
  }
  auto made = observe(connection, event);
  if (made.spans_.empty() && made.metrics_.empty()) {
    return;
  }
  sqlite::after_commit(connection, [made = std::move(made)]() mutable {
    for (auto& item : made.spans_) {
      telemetry::emit(std::move(item));
    }
    for (auto& item : made.metrics_) {
      telemetry::emit(std::move(item));
    }
  });
}

} // namespace centurion::engine::store::detail
/// @endcond
