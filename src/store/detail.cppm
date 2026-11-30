/// @file
/// @brief Helpers shared by the store's implementation units: row readers, codecs, validation and history appends.
///
/// An internal partition: the store's implementation units import it; consumers never see it. Moved from the
/// anonymous namespace of Centurion's `store.cpp` (b98cb4aa).
module;

#include <sqlite3.h>

module centurion.engine.store:detail;

import std;
import centurion.engine.crypto;
import :api;

/// @cond internal
namespace centurion::engine::store::detail {

using namespace centurion::engine::store::sqlite;

// One engine_requests row, as a replay reads it (ADR-0002).
struct recorded_request {
  std::int64_t               id;
  std::string                operation;
  std::string                operation_digest;
  std::string                status;
  std::optional<std::string> outcome_ref;
  std::optional<std::string> error_code;
  std::optional<std::string> error_message;
};

auto insert_run_resource_budget(sqlite3* connection, std::string_view root_run_id, std::string_view policy_snapshot,
                                std::string_view budget_snapshot) -> std::expected<void, error>;
auto origin_name(workflow_origin origin) noexcept -> std::string_view;
auto parse_origin(std::string_view value) -> std::expected<workflow_origin, error>;
auto status_name(run_status status) noexcept -> std::string_view;
auto parse_status(std::string_view value) -> std::expected<run_status, error>;
auto parse_control_intent(std::string_view value) -> std::expected<run_control_intent, error>;
auto is_terminal(run_status status) noexcept -> bool;
auto transition_allowed(run_status from, run_status to) noexcept -> bool;
auto read_definition_row(sqlite3_stmt* row) -> std::expected<workflow_definition, error>;
auto read_definition_summary_row(sqlite3_stmt* row) -> std::expected<workflow_definition_summary, error>;
auto read_run_row(sqlite3_stmt* row) -> std::expected<workflow_run, error>;
auto initial_run_projection(sqlite3* connection, std::string_view id) -> std::expected<std::optional<workflow_run>, error>;
auto read_event_row(sqlite3_stmt* row) -> std::expected<workflow_event, error>;
auto insert_event(sqlite3* connection, const workflow_event& event) -> std::expected<void, error>;
auto effect_name(activity_effect effect) noexcept -> std::string_view;
auto parse_effect(std::string_view value) -> std::expected<activity_effect, error>;
auto activity_status_name(activity_status status) noexcept -> std::string_view;
auto parse_activity_status(std::string_view value) -> std::expected<activity_status, error>;
auto parse_dispatch(std::string_view value) -> std::expected<dispatch_state, error>;
auto dispatch_name(dispatch_state state) noexcept -> std::string_view;
auto parse_attempt_status(std::string_view value) -> std::expected<attempt_status, error>;
auto parse_timer_status(std::string_view value) -> std::expected<timer_status, error>;
auto read_activity_row(sqlite3_stmt* row) -> std::expected<activity, error>;
auto read_contract_row(sqlite3_stmt* row) -> std::expected<activity_contract, error>;
auto contract_id_array(const std::vector<std::string>& identifiers) -> std::string;
auto read_attempt_row(sqlite3_stmt* row) -> std::expected<activity_attempt, error>;
auto read_timer_row(sqlite3_stmt* row) -> std::expected<durable_timer, error>;
auto validate_contract(const activity_contract_identity& identity) -> std::expected<void, error>;
auto effect_record_kind_name(effect_record_kind kind) noexcept -> std::string_view;
auto parse_effect_record_kind(std::string_view value) -> std::expected<effect_record_kind, error>;
auto effect_record_disposition_name(effect_record_disposition disposition) noexcept -> std::string_view;
auto parse_effect_record_disposition(std::string_view value) -> std::expected<effect_record_disposition, error>;
auto read_effect_record_row(sqlite3_stmt* row) -> std::expected<activity_effect_record, error>;
auto read_effect_records(sqlite3* connection, sqlite3_stmt* query, std::string_view context)
    -> std::expected<std::vector<activity_effect_record>, error>;
auto validate_effect_record(const publish_effect_record_request& request) -> std::expected<void, error>;
auto valid_bounded_json(sqlite3* connection, std::string_view value, std::size_t maximum_bytes, std::string_view field)
    -> std::expected<void, error>;
auto validate_canonical_json(sqlite3* connection, std::string_view value, std::size_t maximum_bytes,
                             std::string_view required_type, std::string_view field) -> std::expected<void, error>;
auto bounded_default_admission_snapshots() -> std::pair<std::string_view, std::string_view>;
auto validate_admission_snapshots(sqlite3* connection, std::string_view policy_snapshot, std::string_view budget_snapshot)
    -> std::expected<void, error>;
auto validate_canonical_json_value(sqlite3* connection, std::string_view value, std::size_t maximum_bytes, std::string_view field)
    -> std::expected<void, error>;

auto valid_request_identity(const request_identity& identity) -> bool;
auto same_definition_content(const workflow_definition& left, const workflow_definition& right) -> bool;
auto find_request(sqlite3* connection, const request_identity& identity) -> std::expected<std::optional<recorded_request>, error>;
auto record_completed_request(sqlite3* connection, const request_identity& identity, std::string_view operation,
                              std::string_view outcome_ref, timestamp at) -> std::expected<std::int64_t, error>;
auto record_failed_request(sqlite3* connection, const request_identity& identity, std::string_view operation,
                           std::string_view code, std::string_view message, timestamp at) -> std::expected<std::int64_t, error>;

constexpr std::string_view contract_columns = R"sql(
SELECT id, contract_namespace, contract_name, contract_version, qualified_name,
       input_schema_digest, result_schema_digest, result_nullable, effect_class,
       required_capabilities_json, max_concurrent_attempts, recorded_at
FROM activity_contracts
)sql";

constexpr std::string_view effect_record_columns = R"sql(
SELECT id, activity_id, attempt_id, operation_key, record_kind, content_json,
       content_sha256, cancellation_generation, lease_generation, disposition,
       staged_object_key, published_at, terminal, process_pid,
       process_start_token, process_group
FROM activity_effect_records
)sql";

auto insert_run_resource_budget(sqlite3* connection, std::string_view root_run_id, std::string_view policy_snapshot,
                                std::string_view budget_snapshot) -> std::expected<void, error> {
  if (auto valid = validate_admission_snapshots(connection, policy_snapshot, budget_snapshot); !valid)
    return valid;
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO run_resource_budgets (
    run_id, policy_fingerprint, legacy_unbounded, input_bytes_ceiling,
    result_bytes_ceiling, evidence_bytes_ceiling, activity_concurrency_ceiling,
    attempt_ceiling, run_deadline_at
)
SELECT ?1, json_extract(?2, '$.fingerprint'), 0,
       json_extract(?3, '$.input_bytes'), json_extract(?3, '$.result_bytes'),
       json_extract(?3, '$.evidence_bytes'), json_extract(?3, '$.activity_concurrency'),
       json_extract(?3, '$.attempt_ceiling'),
       (SELECT created_at FROM workflow_runs WHERE id = ?1) + json_extract(?3, '$.run_deadline_ms')
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, insert.get(), 1, root_run_id, "bind resource budget root run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, insert.get(), 2, policy_snapshot, "bind resource budget policy"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, insert.get(), 3, budget_snapshot, "bind resource budget snapshot"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(insert.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::invalid_data, "resource budget must be a complete non-negative canonical document"));
  return {};
}

auto origin_name(workflow_origin origin) noexcept -> std::string_view {
  switch (origin) {
  case workflow_origin::builtin:
    return "builtin";
  case workflow_origin::file:
    return "file";
  case workflow_origin::generated:
    return "generated";
  case workflow_origin::imported:
    return "imported";
  }
  std::unreachable();
}

auto parse_origin(std::string_view value) -> std::expected<workflow_origin, error> {
  if (value == "builtin") {
    return workflow_origin::builtin;
  }
  if (value == "file") {
    return workflow_origin::file;
  }
  if (value == "generated") {
    return workflow_origin::generated;
  }
  if (value == "imported") {
    return workflow_origin::imported;
  }
  return std::unexpected(error(error_code::sqlite, std::format("unknown workflow origin {}", value)));
}

auto status_name(run_status status) noexcept -> std::string_view {
  switch (status) {
  case run_status::pending:
    return "pending";
  case run_status::runnable:
    return "runnable";
  case run_status::running:
    return "running";
  case run_status::waiting_activity:
    return "waiting_activity";
  case run_status::waiting_retry:
    return "waiting_retry";
  case run_status::waiting_user:
    return "waiting_user";
  case run_status::paused:
    return "paused";
  case run_status::suspended:
    return "suspended";
  case run_status::completed:
    return "completed";
  case run_status::failed:
    return "failed";
  case run_status::cancelled:
    return "cancelled";
  case run_status::nondeterministic:
    return "nondeterministic";
  }
  std::unreachable();
}

auto parse_status(std::string_view value) -> std::expected<run_status, error> {
  constexpr std::array values{
      std::pair{std::string_view{"pending"}, run_status::pending},
      std::pair{std::string_view{"runnable"}, run_status::runnable},
      std::pair{std::string_view{"running"}, run_status::running},
      std::pair{std::string_view{"waiting_activity"}, run_status::waiting_activity},
      std::pair{std::string_view{"waiting_retry"}, run_status::waiting_retry},
      std::pair{std::string_view{"waiting_user"}, run_status::waiting_user},
      std::pair{std::string_view{"paused"}, run_status::paused},
      std::pair{std::string_view{"suspended"}, run_status::suspended},
      std::pair{std::string_view{"completed"}, run_status::completed},
      std::pair{std::string_view{"failed"}, run_status::failed},
      std::pair{std::string_view{"cancelled"}, run_status::cancelled},
      std::pair{std::string_view{"nondeterministic"}, run_status::nondeterministic},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown workflow run status {}", value)));
  }
  return found->second;
}

auto parse_control_intent(std::string_view value) -> std::expected<run_control_intent, error> {
  if (value == "pause")
    return run_control_intent::pause;
  if (value == "cancel")
    return run_control_intent::cancel;
  return std::unexpected(error(error_code::sqlite, std::format("unknown workflow run control intent {}", value)));
}

auto is_terminal(run_status status) noexcept -> bool {
  return status == run_status::completed || status == run_status::failed || status == run_status::cancelled ||
         status == run_status::nondeterministic;
}

auto transition_allowed(run_status from, run_status to) noexcept -> bool {
  if (is_terminal(from) || from == to || to == run_status::pending) {
    return false;
  }
  switch (from) {
  case run_status::pending:
    return to == run_status::runnable || to == run_status::cancelled;
  case run_status::runnable:
    return to == run_status::running || to == run_status::paused || to == run_status::cancelled;
  case run_status::running:
    return to == run_status::waiting_activity || to == run_status::waiting_retry || to == run_status::waiting_user ||
           to == run_status::paused || to == run_status::suspended || is_terminal(to);
  case run_status::waiting_activity:
    return to == run_status::runnable || to == run_status::paused || to == run_status::suspended || to == run_status::failed ||
           to == run_status::cancelled;
  case run_status::waiting_retry:
  case run_status::waiting_user:
    return to == run_status::runnable || to == run_status::paused || to == run_status::cancelled;
  case run_status::paused:
    return to == run_status::runnable || to == run_status::cancelled;
  case run_status::suspended:
    return to == run_status::runnable || to == run_status::failed || to == run_status::cancelled;
  case run_status::completed:
  case run_status::failed:
  case run_status::cancelled:
  case run_status::nondeterministic:
    return false;
  }
  std::unreachable();
}

auto read_definition_row(sqlite3_stmt* row) -> std::expected<workflow_definition, error> {
  auto id                  = required_text(row, 0, "workflow_definitions.id");
  auto name                = required_text(row, 1, "workflow_definitions.name");
  auto source              = required_text(row, 3, "workflow_definitions.source");
  auto source_sha256       = required_text(row, 4, "workflow_definitions.source_sha256");
  auto lua_version         = required_text(row, 5, "workflow_definitions.lua_version");
  auto engine_version      = required_text(row, 6, "workflow_definitions.engine_version");
  auto capabilities_json   = required_text(row, 7, "workflow_definitions.capabilities_json");
  auto default_policy_json = required_text(row, 8, "workflow_definitions.default_policy_json");
  auto origin              = required_text(row, 9, "workflow_definitions.origin");
  if (!id || !name || !source || !source_sha256 || !lua_version || !engine_version || !capabilities_json ||
      !default_policy_json || !origin) {
    return std::unexpected(error(error_code::sqlite, "workflow definition row is malformed"));
  }
  auto parsed_origin = parse_origin(*origin);
  if (!parsed_origin) {
    return std::unexpected(std::move(parsed_origin.error()));
  }
  return workflow_definition{
      .id_                    = std::move(*id),
      .name_                  = std::move(*name),
      .version_               = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .source_                = std::move(*source),
      .source_sha256_         = std::move(*source_sha256),
      .lua_version_           = std::move(*lua_version),
      .engine_version_        = std::move(*engine_version),
      .capabilities_json_     = std::move(*capabilities_json),
      .default_policy_json_   = std::move(*default_policy_json),
      .origin_                = *parsed_origin,
      .created_by_session_id_ = optional_text(row, 10),
      .created_at_            = from_milliseconds(sqlite3_column_int64(row, 11)),
  };
}

auto read_definition_summary_row(sqlite3_stmt* row) -> std::expected<workflow_definition_summary, error> {
  auto id             = required_text(row, 0, "workflow_definitions.id");
  auto name           = required_text(row, 1, "workflow_definitions.name");
  auto source_sha256  = required_text(row, 3, "workflow_definitions.source_sha256");
  auto lua_version    = required_text(row, 4, "workflow_definitions.lua_version");
  auto engine_version = required_text(row, 5, "workflow_definitions.engine_version");
  auto origin         = required_text(row, 6, "workflow_definitions.origin");
  if (!id || !name || !source_sha256 || !lua_version || !engine_version || !origin) {
    return std::unexpected(error(error_code::sqlite, "workflow definition summary row is malformed"));
  }
  auto parsed_origin = parse_origin(*origin);
  if (!parsed_origin) {
    return std::unexpected(std::move(parsed_origin.error()));
  }
  return workflow_definition_summary{
      .id_             = std::move(*id),
      .name_           = std::move(*name),
      .version_        = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .source_sha256_  = std::move(*source_sha256),
      .lua_version_    = std::move(*lua_version),
      .engine_version_ = std::move(*engine_version),
      .origin_         = *parsed_origin,
      .created_at_     = from_milliseconds(sqlite3_column_int64(row, 7)),
  };
}

auto read_run_row(sqlite3_stmt* row) -> std::expected<workflow_run, error> {
  auto id                   = required_text(row, 0, "workflow_runs.id");
  auto definition_id        = required_text(row, 1, "workflow_runs.definition_id");
  auto root_run_id          = required_text(row, 3, "workflow_runs.root_run_id");
  auto status               = required_text(row, 7, "workflow_runs.status");
  auto input_json           = required_text(row, 8, "workflow_runs.input_json");
  auto policy_snapshot_json = required_text(row, 11, "workflow_runs.policy_snapshot_json");
  auto budget_snapshot_json = required_text(row, 12, "workflow_runs.budget_snapshot_json");
  if (!id || !definition_id || !root_run_id || !status || !input_json || !policy_snapshot_json || !budget_snapshot_json) {
    return std::unexpected(error(error_code::sqlite, "workflow run row is malformed"));
  }
  auto parsed_status = parse_status(*status);
  if (!parsed_status) {
    return std::unexpected(std::move(parsed_status.error()));
  }
  const auto optional_timestamp = [row](int column) -> std::optional<timestamp> {
    return sqlite3_column_type(row, column) == SQLITE_NULL ? std::nullopt
                                                           : std::optional{from_milliseconds(sqlite3_column_int64(row, column))};
  };
  std::optional<run_control_intent> control_intent;
  if (auto value = optional_text(row, 14)) {
    auto parsed = parse_control_intent(*value);
    if (!parsed)
      return std::unexpected(std::move(parsed.error()));
    control_intent = *parsed;
  }
  return workflow_run{
      .id_                      = std::move(*id),
      .definition_id_           = std::move(*definition_id),
      .parent_run_id_           = optional_text(row, 2),
      .root_run_id_             = std::move(*root_run_id),
      .continued_from_run_id_   = optional_text(row, 4),
      .history_generation_      = static_cast<std::uint64_t>(sqlite3_column_int64(row, 5)),
      .parent_command_key_      = optional_text(row, 6),
      .status_                  = *parsed_status,
      .input_json_              = std::move(*input_json),
      .result_json_             = optional_text(row, 9),
      .error_json_              = optional_text(row, 10),
      .policy_snapshot_json_    = std::move(*policy_snapshot_json),
      .budget_snapshot_json_    = std::move(*budget_snapshot_json),
      .auto_resume_             = sqlite3_column_int(row, 13) != 0,
      .control_intent_          = control_intent,
      .control_generation_      = static_cast<std::uint64_t>(sqlite3_column_int64(row, 15)),
      .control_origin_run_id_   = optional_text(row, 16),
      .control_requested_at_    = optional_timestamp(17),
      .cancellation_generation_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 18)),
      .replay_count_            = static_cast<std::uint64_t>(sqlite3_column_int64(row, 19)),
      .resume_count_            = static_cast<std::uint64_t>(sqlite3_column_int64(row, 20)),
      .last_event_sequence_     = static_cast<std::uint64_t>(sqlite3_column_int64(row, 21)),
      .started_at_              = optional_timestamp(22),
      .suspended_at_            = optional_timestamp(23),
      .completed_at_            = optional_timestamp(24),
      .created_at_              = from_milliseconds(sqlite3_column_int64(row, 25)),
      .updated_at_              = from_milliseconds(sqlite3_column_int64(row, 26)),
  };
}

auto initial_run_projection(sqlite3* connection, std::string_view id) -> std::expected<std::optional<workflow_run>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, 'pending', input_json, NULL,
       NULL, policy_snapshot_json, budget_snapshot_json, auto_resume,
       NULL, 0, NULL, NULL, 0, 0, 0, 1, NULL, NULL, NULL, created_at, created_at
FROM workflow_runs
WHERE id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind initial workflow run lookup id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto result = sqlite3_step(query.get());
  if (result == SQLITE_DONE) {
    return std::optional<workflow_run>{};
  }
  if (result != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read initial workflow run projection"));
  }
  auto record = read_run_row(query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<workflow_run>{std::move(*record)};
}

auto read_event_row(sqlite3_stmt* row) -> std::expected<workflow_event, error> {
  auto id             = required_text(row, 0, "workflow_events.id");
  auto run_id         = required_text(row, 1, "workflow_events.run_id");
  auto event_type     = required_text(row, 3, "workflow_events.event_type");
  auto correlation_id = required_text(row, 8, "workflow_events.correlation_id");
  auto payload_json   = required_text(row, 9, "workflow_events.payload_json");
  if (!id || !run_id || !event_type || !correlation_id || !payload_json) {
    return std::unexpected(error(error_code::sqlite, "workflow event row is malformed"));
  }
  return workflow_event{
      .id_                 = std::move(*id),
      .run_id_             = std::move(*run_id),
      .sequence_           = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .event_type_         = std::move(*event_type),
      .command_key_        = optional_text(row, 4),
      .activity_id_        = optional_text(row, 5),
      .interaction_id_     = optional_text(row, 6),
      .causation_event_id_ = optional_text(row, 7),
      .correlation_id_     = std::move(*correlation_id),
      .payload_json_       = std::move(*payload_json),
      .created_at_         = from_milliseconds(sqlite3_column_int64(row, 10)),
  };
}

auto insert_event(sqlite3* connection, const workflow_event& event) -> std::expected<void, error> {
  auto sequence = sqlite_integer(event.sequence_, "workflow event sequence");
  if (!sequence) {
    return std::unexpected(std::move(sequence.error()));
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO workflow_events (
    id, run_id, sequence, event_type, command_key, activity_id, interaction_id,
    causation_event_id, correlation_id, payload_json, created_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)
)sql");
      !prepared) {
    return prepared;
  }
  auto* value = insert.get();
  if (auto bound = bind_text(connection, value, 1, event.id_, "bind workflow event id"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 2, event.run_id_, "bind workflow event run id"); !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(value, 3, *sequence) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow event sequence"));
  }
  if (auto bound = bind_text(connection, value, 4, event.event_type_, "bind workflow event type"); !bound) {
    return bound;
  }
  if (auto bound = bind_optional_text(connection, value, 5, event.command_key_, "bind workflow event command key"); !bound) {
    return bound;
  }
  if (auto bound = bind_optional_text(connection, value, 6, event.activity_id_, "bind workflow event activity id"); !bound) {
    return bound;
  }
  if (auto bound = bind_optional_text(connection, value, 7, event.interaction_id_, "bind workflow event interaction id");
      !bound) {
    return bound;
  }
  if (auto bound = bind_optional_text(connection, value, 8, event.causation_event_id_, "bind workflow event causation id");
      !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 9, event.correlation_id_, "bind workflow event correlation id"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 10, event.payload_json_, "bind workflow event payload"); !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(value, 11, to_milliseconds(event.created_at_)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow event timestamp"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert workflow event"));
  }
  return {};
}

auto effect_name(activity_effect effect) noexcept -> std::string_view {
  switch (effect) {
  case activity_effect::pure:
    return "pure";
  case activity_effect::idempotent:
    return "idempotent";
  case activity_effect::reconcilable:
    return "reconcilable";
  case activity_effect::at_most_once:
    return "at_most_once";
  case activity_effect::unsafe:
    return "unsafe";
  }
  std::unreachable();
}

auto parse_effect(std::string_view value) -> std::expected<activity_effect, error> {
  constexpr std::array values{
      std::pair{std::string_view{"pure"}, activity_effect::pure},
      std::pair{std::string_view{"idempotent"}, activity_effect::idempotent},
      std::pair{std::string_view{"reconcilable"}, activity_effect::reconcilable},
      std::pair{std::string_view{"at_most_once"}, activity_effect::at_most_once},
      std::pair{std::string_view{"unsafe"}, activity_effect::unsafe},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown activity effect class {}", value)));
  }
  return found->second;
}

auto activity_status_name(activity_status status) noexcept -> std::string_view {
  switch (status) {
  case activity_status::pending:
    return "pending";
  case activity_status::running:
    return "running";
  case activity_status::waiting_retry:
    return "waiting_retry";
  case activity_status::waiting_user:
    return "waiting_user";
  case activity_status::completed:
    return "completed";
  case activity_status::failed:
    return "failed";
  case activity_status::cancelled:
    return "cancelled";
  case activity_status::abandoned:
    return "abandoned";
  case activity_status::reconciliation_required:
    return "reconciliation_required";
  }
  std::unreachable();
}

auto parse_activity_status(std::string_view value) -> std::expected<activity_status, error> {
  constexpr std::array values{
      std::pair{std::string_view{"pending"}, activity_status::pending},
      std::pair{std::string_view{"running"}, activity_status::running},
      std::pair{std::string_view{"waiting_retry"}, activity_status::waiting_retry},
      std::pair{std::string_view{"waiting_user"}, activity_status::waiting_user},
      std::pair{std::string_view{"completed"}, activity_status::completed},
      std::pair{std::string_view{"failed"}, activity_status::failed},
      std::pair{std::string_view{"cancelled"}, activity_status::cancelled},
      std::pair{std::string_view{"abandoned"}, activity_status::abandoned},
      std::pair{std::string_view{"reconciliation_required"}, activity_status::reconciliation_required},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown activity status {}", value)));
  }
  return found->second;
}

auto parse_dispatch(std::string_view value) -> std::expected<dispatch_state, error> {
  constexpr std::array values{
      std::pair{std::string_view{"not_dispatched"}, dispatch_state::not_dispatched},
      std::pair{std::string_view{"dispatched"}, dispatch_state::dispatched},
      std::pair{std::string_view{"acknowledged"}, dispatch_state::acknowledged},
      std::pair{std::string_view{"ambiguous"}, dispatch_state::ambiguous},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown activity dispatch state {}", value)));
  }
  return found->second;
}

auto dispatch_name(dispatch_state state) noexcept -> std::string_view {
  switch (state) {
  case dispatch_state::not_dispatched:
    return "not_dispatched";
  case dispatch_state::dispatched:
    return "dispatched";
  case dispatch_state::acknowledged:
    return "acknowledged";
  case dispatch_state::ambiguous:
    return "ambiguous";
  }
  std::unreachable();
}

auto parse_attempt_status(std::string_view value) -> std::expected<attempt_status, error> {
  constexpr std::array values{
      std::pair{std::string_view{"running"}, attempt_status::running},
      std::pair{std::string_view{"completed"}, attempt_status::completed},
      std::pair{std::string_view{"failed"}, attempt_status::failed},
      std::pair{std::string_view{"cancelled"}, attempt_status::cancelled},
      std::pair{std::string_view{"abandoned"}, attempt_status::abandoned},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown activity attempt status {}", value)));
  }
  return found->second;
}

auto parse_timer_status(std::string_view value) -> std::expected<timer_status, error> {
  if (value == "pending") {
    return timer_status::pending;
  }
  if (value == "fired") {
    return timer_status::fired;
  }
  if (value == "cancelled") {
    return timer_status::cancelled;
  }
  return std::unexpected(error(error_code::sqlite, std::format("unknown durable timer status {}", value)));
}

auto read_activity_row(sqlite3_stmt* row) -> std::expected<activity, error> {
  auto id                         = required_text(row, 0, "activities.id");
  auto run_id                     = required_text(row, 1, "activities.run_id");
  auto command_key                = required_text(row, 2, "activities.command_key");
  auto activity_type              = required_text(row, 3, "activities.activity_type");
  auto effect                     = required_text(row, 4, "activities.effect_class");
  auto reconciliation_policy_json = required_text(row, 6, "activities.reconciliation_policy_json");
  auto late_result_policy_json    = required_text(row, 7, "activities.late_result_policy_json");
  auto status                     = required_text(row, 8, "activities.status");
  auto input_json                 = required_text(row, 9, "activities.input_json");
  auto input_sha256               = required_text(row, 10, "activities.input_sha256");
  auto retry_policy_json          = required_text(row, 13, "activities.retry_policy_json");
  if (!id || !run_id || !command_key || !activity_type || !effect || !reconciliation_policy_json || !late_result_policy_json ||
      !status || !input_json || !input_sha256 || !retry_policy_json) {
    return std::unexpected(error(error_code::sqlite, "activity row is malformed"));
  }
  auto parsed_effect = parse_effect(*effect);
  auto parsed_status = parse_activity_status(*status);
  if (!parsed_effect) {
    return std::unexpected(std::move(parsed_effect.error()));
  }
  if (!parsed_status) {
    return std::unexpected(std::move(parsed_status.error()));
  }
  return activity{
      .id_                         = std::move(*id),
      .run_id_                     = std::move(*run_id),
      .command_key_                = std::move(*command_key),
      .activity_type_              = std::move(*activity_type),
      .effect_                     = *parsed_effect,
      .idempotency_key_            = optional_text(row, 5),
      .reconciliation_policy_json_ = std::move(*reconciliation_policy_json),
      .late_result_policy_json_    = std::move(*late_result_policy_json),
      .status_                     = *parsed_status,
      .input_json_                 = std::move(*input_json),
      .input_sha256_               = std::move(*input_sha256),
      .result_json_                = optional_text(row, 11),
      .error_json_                 = optional_text(row, 12),
      .retry_policy_json_          = std::move(*retry_policy_json),
      .timeout_at_                 = column_timestamp(row, 14),
      .next_attempt_at_            = column_timestamp(row, 15),
      .lease_owner_                = optional_text(row, 16),
      .lease_expires_at_           = column_timestamp(row, 17),
      .heartbeat_at_               = column_timestamp(row, 18),
      .lease_generation_           = static_cast<std::uint64_t>(sqlite3_column_int64(row, 19)),
      .cancellation_generation_    = static_cast<std::uint64_t>(sqlite3_column_int64(row, 20)),
      .attempt_count_              = static_cast<std::uint64_t>(sqlite3_column_int64(row, 21)),
      .created_at_                 = from_milliseconds(sqlite3_column_int64(row, 22)),
      .started_at_                 = column_timestamp(row, 23),
      .completed_at_               = column_timestamp(row, 24),
      .contract_id_                = optional_text(row, 25),
  };
}

auto read_contract_row(sqlite3_stmt* row) -> std::expected<activity_contract, error> {
  auto id                         = required_text(row, 0, "activity_contracts.id");
  auto contract_namespace         = required_text(row, 1, "activity_contracts.contract_namespace");
  auto contract_name              = required_text(row, 2, "activity_contracts.contract_name");
  auto qualified_name             = required_text(row, 4, "activity_contracts.qualified_name");
  auto input_schema_digest        = required_text(row, 5, "activity_contracts.input_schema_digest");
  auto result_schema_digest       = required_text(row, 6, "activity_contracts.result_schema_digest");
  auto effect                     = required_text(row, 8, "activity_contracts.effect_class");
  auto required_capabilities_json = required_text(row, 9, "activity_contracts.required_capabilities_json");
  if (!id || !contract_namespace || !contract_name || !qualified_name || !input_schema_digest || !result_schema_digest ||
      !effect || !required_capabilities_json) {
    return std::unexpected(error(error_code::sqlite, "activity contract row is malformed"));
  }
  auto parsed_effect = parse_effect(*effect);
  if (!parsed_effect) {
    return std::unexpected(std::move(parsed_effect.error()));
  }
  return activity_contract{
      .id_ = std::move(*id),
      .identity_ =
          activity_contract_identity{
              .namespace_                  = std::move(*contract_namespace),
              .name_                       = std::move(*contract_name),
              .version_                    = static_cast<std::uint32_t>(sqlite3_column_int64(row, 3)),
              .qualified_name_             = std::move(*qualified_name),
              .input_schema_digest_        = std::move(*input_schema_digest),
              .result_schema_digest_       = std::move(*result_schema_digest),
              .result_nullable_            = sqlite3_column_int64(row, 7) != 0,
              .effect_                     = *parsed_effect,
              .required_capabilities_json_ = std::move(*required_capabilities_json),
              .max_concurrent_attempts_    = static_cast<std::size_t>(sqlite3_column_int64(row, 10)),
          },
      .recorded_at_ = from_milliseconds(sqlite3_column_int64(row, 11)),
  };
}

// Contract identifiers are bound as one JSON array so a variable-length
// admission filter never becomes concatenated SQL.
auto contract_id_array(const std::vector<std::string>& identifiers) -> std::string {
  std::string encoded("[");
  for (const auto& identifier : identifiers) {
    if (encoded.size() > 1U) {
      encoded.push_back(',');
    }
    encoded.push_back('"');
    for (const auto character : identifier) {
      if (character == '"' || character == '\\') {
        encoded.push_back('\\');
        encoded.push_back(character);
      } else if (static_cast<unsigned char>(character) < 0x20U) {
        encoded += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(character)));
      } else {
        encoded.push_back(character);
      }
    }
    encoded.push_back('"');
  }
  encoded.push_back(']');
  return encoded;
}

auto read_attempt_row(sqlite3_stmt* row) -> std::expected<activity_attempt, error> {
  auto id          = required_text(row, 0, "activity_attempts.id");
  auto activity_id = required_text(row, 1, "activity_attempts.activity_id");
  auto worker_id   = required_text(row, 3, "activity_attempts.worker_id");
  auto dispatch    = required_text(row, 5, "activity_attempts.dispatch_state");
  auto status      = required_text(row, 6, "activity_attempts.status");
  if (!id || !activity_id || !worker_id || !dispatch || !status) {
    return std::unexpected(error(error_code::sqlite, "activity attempt row is malformed"));
  }
  auto parsed_dispatch = parse_dispatch(*dispatch);
  auto parsed_status   = parse_attempt_status(*status);
  if (!parsed_dispatch) {
    return std::unexpected(std::move(parsed_dispatch.error()));
  }
  if (!parsed_status) {
    return std::unexpected(std::move(parsed_status.error()));
  }
  return activity_attempt{
      .id_               = std::move(*id),
      .activity_id_      = std::move(*activity_id),
      .ordinal_          = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .worker_id_        = std::move(*worker_id),
      .lease_generation_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 4)),
      .dispatch_         = *parsed_dispatch,
      .status_           = *parsed_status,
      .error_class_      = optional_text(row, 7),
      .error_message_    = optional_text(row, 8),
      .retry_after_at_   = column_timestamp(row, 9),
      .started_at_       = from_milliseconds(sqlite3_column_int64(row, 10)),
      .heartbeat_at_     = column_timestamp(row, 11),
      .completed_at_     = column_timestamp(row, 12),
  };
}

auto read_timer_row(sqlite3_stmt* row) -> std::expected<durable_timer, error> {
  auto id          = required_text(row, 0, "durable_timers.id");
  auto activity_id = required_text(row, 1, "durable_timers.activity_id");
  auto status      = required_text(row, 3, "durable_timers.status");
  if (!id || !activity_id || !status) {
    return std::unexpected(error(error_code::sqlite, "durable timer row is malformed"));
  }
  auto parsed_status = parse_timer_status(*status);
  if (!parsed_status) {
    return std::unexpected(std::move(parsed_status.error()));
  }
  return durable_timer{
      .id_          = std::move(*id),
      .activity_id_ = std::move(*activity_id),
      .fire_at_     = from_milliseconds(sqlite3_column_int64(row, 2)),
      .status_      = *parsed_status,
      .created_at_  = from_milliseconds(sqlite3_column_int64(row, 4)),
      .fired_at_    = column_timestamp(row, 5),
  };
}

auto validate_contract(const activity_contract_identity& identity) -> std::expected<void, error> {
  if (identity.namespace_.empty() || identity.name_.empty() || identity.version_ == 0U || identity.input_schema_digest_.empty() ||
      identity.result_schema_digest_.empty() || identity.required_capabilities_json_.empty() ||
      identity.max_concurrent_attempts_ == 0U) {
    return std::unexpected(error(error_code::invalid_data,
                                 "an activity contract requires a namespace, name, version, schema digests, "
                                 "capabilities, and a positive concurrency ceiling"));
  }
  if (identity.qualified_name_ != std::format("{}.{}@{}", identity.namespace_, identity.name_, identity.version_)) {
    return std::unexpected(error(error_code::invalid_data, "an activity contract qualified name must be namespace.name@version"));
  }
  return {};
}

auto effect_record_kind_name(effect_record_kind kind) noexcept -> std::string_view {
  switch (kind) {
  case effect_record_kind::intent:
    return "intent";
  case effect_record_kind::checkpoint:
    return "checkpoint";
  case effect_record_kind::evidence:
    return "evidence";
  }
  return "evidence";
}

auto parse_effect_record_kind(std::string_view value) -> std::expected<effect_record_kind, error> {
  if (value == "intent") {
    return effect_record_kind::intent;
  }
  if (value == "checkpoint") {
    return effect_record_kind::checkpoint;
  }
  if (value == "evidence") {
    return effect_record_kind::evidence;
  }
  return std::unexpected(error(error_code::sqlite, "unknown effect record kind"));
}

auto effect_record_disposition_name(effect_record_disposition disposition) noexcept -> std::string_view {
  return disposition == effect_record_disposition::admitted ? "admitted" : "documentary";
}

auto parse_effect_record_disposition(std::string_view value) -> std::expected<effect_record_disposition, error> {
  if (value == "admitted") {
    return effect_record_disposition::admitted;
  }
  if (value == "documentary") {
    return effect_record_disposition::documentary;
  }
  return std::unexpected(error(error_code::sqlite, "unknown effect record disposition"));
}

auto read_effect_record_row(sqlite3_stmt* row) -> std::expected<activity_effect_record, error> {
  auto id            = required_text(row, 0, "activity_effect_records.id");
  auto activity_id   = required_text(row, 1, "activity_effect_records.activity_id");
  auto attempt_id    = required_text(row, 2, "activity_effect_records.attempt_id");
  auto operation_key = required_text(row, 3, "activity_effect_records.operation_key");
  auto kind_text     = required_text(row, 4, "activity_effect_records.record_kind");
  auto content       = required_text(row, 5, "activity_effect_records.content_json");
  auto digest        = required_text(row, 6, "activity_effect_records.content_sha256");
  auto disposition   = required_text(row, 9, "activity_effect_records.disposition");
  if (!id || !activity_id || !attempt_id || !operation_key || !kind_text || !content || !digest || !disposition) {
    return std::unexpected(error(error_code::sqlite, "activity effect record row is malformed"));
  }
  auto kind = parse_effect_record_kind(*kind_text);
  if (!kind) {
    return std::unexpected(std::move(kind.error()));
  }
  auto parsed_disposition = parse_effect_record_disposition(*disposition);
  if (!parsed_disposition) {
    return std::unexpected(std::move(parsed_disposition.error()));
  }
  // The schema keeps the three process columns null together or non-null together, so one
  // non-null component is enough to conclude a complete identity was recorded.
  std::optional<effect_process_identity> process_identity;
  if (sqlite3_column_type(row, 13) != SQLITE_NULL) {
    auto start_token = required_text(row, 14, "activity_effect_records.process_start_token");
    auto group       = required_text(row, 15, "activity_effect_records.process_group");
    if (!start_token || !group) {
      return std::unexpected(error(error_code::sqlite, "activity effect record process identity is incomplete"));
    }
    process_identity = effect_process_identity{
        .pid_           = sqlite3_column_int64(row, 13),
        .start_token_   = std::move(*start_token),
        .process_group_ = std::move(*group),
    };
  }
  return activity_effect_record{
      .id_                      = std::move(*id),
      .activity_id_             = std::move(*activity_id),
      .attempt_id_              = std::move(*attempt_id),
      .operation_key_           = std::move(*operation_key),
      .kind_                    = *kind,
      .content_json_            = std::move(*content),
      .content_sha256_          = std::move(*digest),
      .cancellation_generation_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 7)),
      .lease_generation_        = static_cast<std::uint64_t>(sqlite3_column_int64(row, 8)),
      .disposition_             = *parsed_disposition,
      .terminal_                = sqlite3_column_int64(row, 12) != 0,
      .process_identity_        = process_identity,
      .staged_object_key_       = optional_text(row, 10),
      .published_at_            = from_milliseconds(sqlite3_column_int64(row, 11)),
  };
}

auto read_effect_records(sqlite3* connection, sqlite3_stmt* query, std::string_view context)
    -> std::expected<std::vector<activity_effect_record>, error> {
  std::vector<activity_effect_record> records;
  while (true) {
    const auto stepped = sqlite3_step(query);
    if (stepped == SQLITE_DONE) {
      break;
    }
    if (stepped != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, context));
    }
    auto record = read_effect_record_row(query);
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    records.push_back(std::move(*record));
  }
  return records;
}

auto validate_effect_record(const publish_effect_record_request& request) -> std::expected<void, error> {
  if (request.id_.empty() || request.activity_id_.empty() || request.attempt_id_.empty() || request.operation_key_.empty() ||
      request.content_json_.empty()) {
    return std::unexpected(error(error_code::invalid_data,
                                 "an effect record requires an identifier, activity, attempt, operation key, and content"));
  }
  if (request.staged_object_key_ && request.staged_object_key_->empty()) {
    return std::unexpected(error(error_code::invalid_data, "an effect record staging reference cannot be empty"));
  }
  if (request.content_sha256_ != crypto::sha256_hex(request.content_json_)) {
    return std::unexpected(error(error_code::invalid_data, "an effect record digest must match its canonical content"));
  }
  if (request.terminal_ && request.kind_ != effect_record_kind::evidence) {
    return std::unexpected(error(error_code::invalid_data, "only an evidence record can prove a final outcome"));
  }
  if (request.process_identity_) {
    if (request.kind_ != effect_record_kind::checkpoint) {
      return std::unexpected(error(error_code::invalid_data, "only a checkpoint record can carry process identity"));
    }
    if (request.process_identity_->pid_ <= 0 || request.process_identity_->start_token_.empty() ||
        request.process_identity_->process_group_.empty()) {
      return std::unexpected(error(error_code::invalid_data,
                                   "process identity requires a positive pid, a start token, and a process group, because "
                                   "a pid alone cannot distinguish a reused identifier from the original process"));
    }
  }
  return {};
}

auto valid_bounded_json(sqlite3* connection, std::string_view value, std::size_t maximum_bytes, std::string_view field)
    -> std::expected<void, error> {
  if (value.empty() || value.size() > maximum_bytes || !valid_utf8(value))
    return std::unexpected(error(error_code::invalid_data, std::format("{} is invalid or out of bounds", field)));
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT json_valid(?1)"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, value, "bind JSON validation input"); !bound)
    return bound;
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "validate JSON input"));
  if (sqlite3_column_int(query.get(), 0) == 0)
    return std::unexpected(error(error_code::invalid_data, std::format("{} is not valid JSON", field)));
  return {};
}

auto validate_canonical_json(sqlite3* connection, std::string_view value, std::size_t maximum_bytes,
                             std::string_view required_type, std::string_view field) -> std::expected<void, error> {
  if (auto valid = valid_bounded_json(connection, value, maximum_bytes, field); !valid)
    return valid;
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT json(?1), json_type(?1)"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, value, "bind canonical JSON validation"); !bound)
    return bound;
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "validate canonical JSON"));
  auto canonical = required_text(query.get(), 0, "canonical JSON");
  auto type      = required_text(query.get(), 1, "canonical JSON type");
  if (!canonical || !type)
    return std::unexpected(error(error_code::sqlite, "canonical JSON validation returned malformed data"));
  if (*canonical != value || *type != required_type)
    return std::unexpected(error(error_code::invalid_data, std::format("{} is not canonical {} JSON", field, required_type)));
  return {};
}

/** Validate the complete, mutually-bound documents produced by runtime policy resolution. */
auto bounded_default_admission_snapshots() -> std::pair<std::string_view, std::string_view> {
  // This is the only legacy compatibility path: a root request that supplied
  // neither document is resolved to the compiled bounded policy. A partial or
  // non-empty forged request still reaches the strict validator below.
  return {
      R"json({"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json",
      R"json({"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000})json",
  };
}

auto validate_admission_snapshots(sqlite3* connection, std::string_view policy_snapshot, std::string_view budget_snapshot)
    -> std::expected<void, error> {
  if (auto valid = validate_canonical_json(connection, policy_snapshot, 16U * 1024U, "object", "run admission policy"); !valid)
    return valid;
  if (auto valid = validate_canonical_json(connection, budget_snapshot, 16U * 1024U, "object", "run admission budget"); !valid)
    return valid;

  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT json_extract(?1, '$.fingerprint'),
       json_extract(?1, '$.startup_timeout_ms'), json_extract(?1, '$.idle_grace_ms'),
       json_extract(?1, '$.graceful_shutdown_ms'), json_extract(?1, '$.force_stop_grace_ms'),
       json_extract(?2, '$.input_bytes'), json_extract(?2, '$.result_bytes'),
       json_extract(?2, '$.evidence_bytes'), json_extract(?2, '$.activity_concurrency'),
       json_extract(?2, '$.attempt_ceiling'), json_extract(?2, '$.run_deadline_ms')
WHERE json_extract(?1, '$.version') = 1
  AND (SELECT count(*) FROM json_each(?1)) = 7
  AND json_type(?1, '$.fingerprint') = 'text'
  AND length(json_extract(?1, '$.fingerprint')) = 64
  AND json_extract(?1, '$.fingerprint') NOT GLOB '*[^0-9a-f]*'
  AND json_type(?1, '$.startup_timeout_ms') = 'integer' AND json_extract(?1, '$.startup_timeout_ms') BETWEEN 1 AND 86400000
  AND json_type(?1, '$.idle_grace_ms') = 'integer' AND json_extract(?1, '$.idle_grace_ms') BETWEEN 0 AND 86400000
  AND json_type(?1, '$.graceful_shutdown_ms') = 'integer' AND json_extract(?1, '$.graceful_shutdown_ms') BETWEEN 1 AND 86400000
  AND json_type(?1, '$.force_stop_grace_ms') = 'integer' AND json_extract(?1, '$.force_stop_grace_ms') BETWEEN 1 AND 86400000
  AND json_type(?1, '$.provenance') = 'object'
  AND (SELECT count(*) FROM json_each(?1, '$.provenance')) = 11
  AND NOT EXISTS (SELECT 1 FROM json_each(?1, '$.provenance')
                  WHERE key NOT IN ('startup_timeout', 'idle_grace', 'graceful_shutdown', 'force_stop_grace',
                                    'input_bytes', 'result_bytes', 'evidence_bytes', 'activity_concurrency',
                                    'attempt_ceiling', 'run_deadline', 'token_limit')
                     OR type <> 'text' OR value NOT IN ('defaults', 'profile', 'invocation'))
  AND (SELECT count(*) FROM json_each(?2)) = 6
  AND json_type(?2, '$.input_bytes') = 'integer' AND json_extract(?2, '$.input_bytes') BETWEEN 1 AND 1073741824
  AND json_type(?2, '$.result_bytes') = 'integer' AND json_extract(?2, '$.result_bytes') BETWEEN 1 AND 1073741824
  AND json_type(?2, '$.evidence_bytes') = 'integer' AND json_extract(?2, '$.evidence_bytes') BETWEEN 1 AND 1073741824
  AND json_type(?2, '$.activity_concurrency') = 'integer' AND json_extract(?2, '$.activity_concurrency') BETWEEN 1 AND 65536
  AND json_type(?2, '$.attempt_ceiling') = 'integer' AND json_extract(?2, '$.attempt_ceiling') BETWEEN 1 AND 65536
  AND json_type(?2, '$.run_deadline_ms') = 'integer' AND json_extract(?2, '$.run_deadline_ms') BETWEEN 1 AND 86400000
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, policy_snapshot, "bind run admission policy validation"); !bound)
    return bound;
  if (auto bound = bind_text(connection, query.get(), 2, budget_snapshot, "bind run admission budget validation"); !bound)
    return bound;
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(
        error(error_code::invalid_data, "run admission policy and budget must be complete canonical documents"));
  auto fingerprint = required_text(query.get(), 0, "run admission policy fingerprint");
  if (!fingerprint)
    return std::unexpected(std::move(fingerprint.error()));
  std::string                                 canonical;
  constexpr std::array<std::string_view, 11U> keys{"startup_timeout", "idle_grace",   "graceful_shutdown", "force_stop_grace",
                                                   "input_bytes",     "result_bytes", "evidence_bytes",    "activity_concurrency",
                                                   "attempt_ceiling", "run_deadline", "token_limit"};
  for (int column = 1; column != 11; ++column)
    std::format_to(std::back_inserter(canonical), "{}={};", keys[static_cast<std::size_t>(column - 1)],
                   sqlite3_column_int64(query.get(), column));
  std::format_to(std::back_inserter(canonical), "{}=none;", keys.back());
  if (*fingerprint != crypto::sha256_hex(canonical))
    return std::unexpected(error(error_code::invalid_data, "run admission fingerprint does not bind policy and budget"));
  return {};
}

auto validate_canonical_json_value(sqlite3* connection, std::string_view value, std::size_t maximum_bytes, std::string_view field)
    -> std::expected<void, error> {
  if (auto valid = valid_bounded_json(connection, value, maximum_bytes, field); !valid)
    return valid;
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT json(?1)"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, value, "bind canonical JSON value validation"); !bound)
    return bound;
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "validate canonical JSON value"));
  auto canonical = required_text(query.get(), 0, "canonical JSON value");
  if (!canonical)
    return std::unexpected(error(error_code::sqlite, "canonical JSON value validation returned malformed data"));
  if (*canonical != value)
    return std::unexpected(error(error_code::invalid_data, std::format("{} is not canonical JSON", field)));
  return {};
}

// Compares two definitions on everything frozen about them except their minted
// identity: used by built-in reconciliation (ADR-0006) and bundle installation.
auto same_definition_content(const workflow_definition& left, const workflow_definition& right) -> bool {
  return left.name_ == right.name_ && left.version_ == right.version_ && left.source_sha256_ == right.source_sha256_ &&
         left.source_ == right.source_ && left.lua_version_ == right.lua_version_ &&
         left.engine_version_ == right.engine_version_ && left.capabilities_json_ == right.capabilities_json_ &&
         left.default_policy_json_ == right.default_policy_json_ && left.origin_ == right.origin_;
}

// ---------------------------------------------------------------------------
// engine_requests (ADR-0002)

auto valid_request_identity(const request_identity& identity) -> bool {
  return !identity.scope_.empty() && identity.scope_.size() <= 512U && !identity.key_.empty() && identity.key_.size() <= 256U &&
         identity.operation_digest_.size() == 64U && std::ranges::all_of(identity.operation_digest_, is_lower_hex);
}

auto find_request(sqlite3* connection, const request_identity& identity)
    -> std::expected<std::optional<recorded_request>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, operation, operation_digest, status, outcome_ref, error_code, error_message
FROM engine_requests WHERE scope = ?1 AND request_key = ?2
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, identity.scope_, "bind request scope"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 2, identity.key_, "bind request key"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto const step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<recorded_request>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read engine request"));
  }
  auto operation = required_text(query.get(), 1, "engine_requests.operation");
  auto digest    = required_text(query.get(), 2, "engine_requests.operation_digest");
  auto status    = required_text(query.get(), 3, "engine_requests.status");
  if (!operation || !digest || !status) {
    return std::unexpected(error(error_code::sqlite, "engine request row is malformed"));
  }
  return std::optional<recorded_request>{recorded_request{
      .id               = sqlite3_column_int64(query.get(), 0),
      .operation        = std::move(*operation),
      .operation_digest = std::move(*digest),
      .status           = std::move(*status),
      .outcome_ref      = optional_text(query.get(), 4),
      .error_code       = optional_text(query.get(), 5),
      .error_message    = optional_text(query.get(), 6),
  }};
}

namespace {

auto insert_request(sqlite3* connection, const request_identity& identity, std::string_view operation, std::string_view status,
                    std::optional<std::string_view>                              outcome_ref,
                    std::optional<std::pair<std::string_view, std::string_view>> failure, timestamp at)
    -> std::expected<std::int64_t, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO engine_requests (scope, request_key, operation, operation_digest, status, outcome_ref, error_code,
                             error_message, created_at, completed_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?9)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  auto*                                                                value = insert.get();
  std::array<std::pair<int, std::optional<std::string_view>>, 8> const texts{{
      {1, identity.scope_},
      {2, identity.key_},
      {3, operation},
      {4, identity.operation_digest_},
      {5, status},
      {6, outcome_ref},
      {7, failure ? std::optional{failure->first} : std::nullopt},
      {8, failure ? std::optional{failure->second} : std::nullopt},
  }};
  for (auto const& [index, text] : texts) {
    auto const bound = text ? sqlite3_bind_text64(value, index, text->data(), text->size(), SQLITE_TRANSIENT, SQLITE_UTF8)
                            : sqlite3_bind_null(value, index);
    if (bound != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind engine request"));
    }
  }
  if (sqlite3_bind_int64(value, 9, to_milliseconds(at)) != SQLITE_OK || sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "record engine request"));
  }
  return sqlite3_last_insert_rowid(connection);
}

} // namespace

auto record_completed_request(sqlite3* connection, const request_identity& identity, std::string_view operation,
                              std::string_view outcome_ref, timestamp at) -> std::expected<std::int64_t, error> {
  return insert_request(connection, identity, operation, "completed", outcome_ref, std::nullopt, at);
}

auto record_failed_request(sqlite3* connection, const request_identity& identity, std::string_view operation,
                           std::string_view code, std::string_view message, timestamp at) -> std::expected<std::int64_t, error> {
  if (code.empty() || message.empty()) {
    return std::unexpected(error(error_code::invalid_data, "a recorded refusal needs a stable code and a message"));
  }
  return insert_request(connection, identity, operation, "failed", std::nullopt, std::pair{code, message}, at);
}

} // namespace centurion::engine::store::detail
/// @endcond
