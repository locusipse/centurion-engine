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

// One run of a controlled tree, with its depth from the controlled root.
struct control_tree_entry {
  workflow_run run_;
  std::size_t  depth_;
};

// The admission decision for one engine request: a new running row,
// or a replay of a recorded outcome.
struct engine_request_admission {
  std::optional<std::string> replay_ref_;
  std::optional<std::string> replay_kind_;
  std::optional<error>       replay_failure_;
  std::int64_t               row_id_{};
};

// One engine_requests row, as a replay reads it.
struct recorded_request {
  std::int64_t               id_;
  std::string                operation_;
  std::string                operation_digest_;
  std::string                status_;
  std::optional<std::string> outcome_ref_;
  std::optional<std::string> error_code_;
  std::optional<std::string> error_message_;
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
// With telemetry installed, makes the run lifecycle's spans and metrics from @p event, just appended on @p
// connection, and queues them to be emitted once its transaction commits (telemetry.cpp).
auto observe_event(sqlite3* connection, const workflow_event& event) -> void;
// With telemetry installed and @p rows not zero, counts an effect log pruning and logs it, once the transaction commits.
auto observe_pruned(sqlite3* connection, std::int64_t runs, std::int64_t rows, std::int64_t bytes) -> void;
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
auto served_array(const std::vector<served_activity>& served) -> std::string;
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
/// Brings the pools' queue to @p now inside the caller's transaction: forgets expired outside requests, grants the
/// outside callers whose turn it is, marks who waits for a slot and moves the deadlines of the runs that stopped
/// waiting (pool.cpp).
/// @param connection The connection, in a write transaction.
/// @param now The time of the change.
/// @return A JSON array of the ids of the activities a claim must leave waiting, or a store error.
auto settle_pool_queue(sqlite3* connection, timestamp now) -> std::expected<std::string, error>;
/// With telemetry installed, records how long a request waited for its slots, once the open transaction commits.
/// @param connection The connection, in a write transaction.
/// @param position The request's place in the queue.
/// @param holder `activity` or `caller`.
/// @param now The time of the grant.
auto observe_pool_grant(sqlite3* connection, std::int64_t position, std::string_view holder, timestamp now) -> void;
/// Why a call may not use what it names: an unknown pool, fewer than one slot, more than a capacity, or more than
/// its bundle's manifest states.
/// @param connection The connection.
/// @param run_id The run that makes the call.
/// @param retry_policy_json The call's frozen options.
/// @return The reason, nothing when the call may be scheduled, or a store error.
auto pool_use_refusal(sqlite3* connection, std::string_view run_id, std::string_view retry_policy_json)
    -> std::expected<std::optional<std::string>, error>;

auto control_intent_name(run_control_intent intent) noexcept -> std::string_view;
auto interaction_type_name(interaction_type value) noexcept -> std::string_view;
auto parse_interaction_type(std::string_view value) -> std::expected<interaction_type, error>;
auto interaction_status_name(interaction_status value) noexcept -> std::string_view;
auto parse_interaction_status(std::string_view value) -> std::expected<interaction_status, error>;
auto read_interaction_row(sqlite3_stmt* row) -> std::expected<interaction, error>;
auto find_interaction(sqlite3* connection, std::string_view id) -> std::expected<std::optional<interaction>, error>;
/// The hold of a run's start; empty when its start was never held.
auto read_start_hold(sqlite3* connection, std::string_view run_id) -> std::expected<std::optional<start_hold>, error>;
/// Moves the held start of a run to @p state; a `conflict` when it is not held.
auto settle_start_hold(sqlite3* connection, std::string_view run_id, start_hold_state state) -> std::expected<void, error>;
auto json_string_literal(std::string_view value) -> std::string;
auto control_operation_name(run_control_operation operation) noexcept -> std::string_view;
auto load_control_tree(sqlite3* connection, std::string_view root_id) -> std::expected<std::vector<control_tree_entry>, error>;
auto store_control_outcome(sqlite3* connection, std::int64_t ledger_id, run_control_operation operation,
                           const run_control_result& result) -> std::expected<void, error>;
auto replay_control_outcome(database&, sqlite3* connection, std::int64_t ledger_id) -> std::expected<run_control_result, error>;
auto validate_interaction_spec(sqlite3* connection, const interaction& value) -> std::expected<void, error>;
auto insert_interaction(sqlite3* connection, const interaction& value) -> std::expected<void, error>;
auto interaction_event_payload(const interaction& value, std::string_view event_type) -> std::string;
auto append_interaction_event(sqlite3* connection, const interaction& value, std::string_view event_id,
                              std::string_view event_type, std::string_view correlation_id, timestamp created_at,
                              std::uint64_t sequence) -> std::expected<void, error>;
auto same_interaction_command(const interaction& left, const interaction& right) noexcept -> bool;
auto validate_interaction_answer(sqlite3* connection, const interaction& value, std::string_view response_json,
                                 std::string_view response_sha256) -> std::expected<void, error>;
constexpr auto admission_state_name(bundle_admission_state state) noexcept -> std::string_view;
auto           parse_admission_state(std::string_view value) -> std::expected<bundle_admission_state, error>;
constexpr auto is_lowercase_sha256(std::string_view value) noexcept -> bool;
auto           canonical_principals_json(std::vector<std::string> principals) -> std::string;
auto           read_principals(sqlite3* connection, std::string_view canonical) -> std::expected<std::vector<std::string>, error>;
auto           read_bundle_row(sqlite3* connection, sqlite3_stmt* row) -> std::expected<workflow_bundle, error>;
auto           sorted_grants(std::vector<capability_grant> grants) -> std::expected<std::vector<capability_grant>, error>;
auto           insert_grants(sqlite3* connection, std::string_view table, std::string_view owner_column, std::string_view owner,
                             const std::vector<capability_grant>& grants) -> std::expected<void, error>;
auto           read_grants(sqlite3* connection, std::string_view table, std::string_view owner_column, std::string_view owner)
    -> std::expected<std::vector<capability_grant>, error>;
// Keeps a root run's copies of slots' code, and gives a run that another started that run's copies.
auto insert_run_slots(sqlite3* connection, std::string_view run_id, const std::vector<run_slot>& slots, timestamp at)
    -> std::expected<void, error>;
auto copy_run_slots(sqlite3* connection, std::string_view from, std::string_view run_id) -> std::expected<void, error>;
auto valid_effect_settings(effect_settings const& settings) -> std::expected<void, error>;
auto insert_effect_settings(sqlite3* connection, std::string_view run_id, effect_settings const& settings)
    -> std::expected<void, error>;
auto read_effect_settings_row(sqlite3* connection, std::string_view run_id)
    -> std::expected<std::optional<effect_settings>, error>;
auto read_definition_by_id(sqlite3* connection, std::string_view id) -> std::expected<std::optional<workflow_definition>, error>;
auto read_definition_by_name(sqlite3* connection, std::string_view name, std::int64_t version)
    -> std::expected<std::optional<workflow_definition>, error>;
auto insert_bundle_definition(sqlite3* connection, const workflow_definition& definition, std::int64_t version)
    -> std::expected<void, error>;
auto read_bundle_by_selector(sqlite3* connection, std::string_view name, std::int64_t version)
    -> std::expected<std::optional<workflow_bundle>, error>;
auto read_admission_state(sqlite3* connection, std::string_view id)
    -> std::expected<std::optional<bundle_admission_state>, error>;
auto write_admission_state(sqlite3* connection, std::string_view id, bundle_admission_state state, timestamp updated_at)
    -> std::expected<int, error>;
auto valid_request_identity(const request_identity& identity) -> bool;
auto admit_engine_request(sqlite3* connection, const request_identity& identity, std::string_view operation, timestamp created_at,
                          bool preserve_failure_type = false, bool defer_replay_failure = false)
    -> std::expected<engine_request_admission, error>;
auto complete_engine_request(sqlite3* connection, std::int64_t row_id, std::string_view outcome_ref,
                             std::optional<std::string_view> outcome_kind, timestamp completed_at) -> std::expected<void, error>;
auto fail_engine_request(sqlite3* connection, std::int64_t row_id, const request_failure& failure, timestamp completed_at)
    -> std::expected<void, error>;
auto authorized_control_target(sqlite3* connection, const run_control_request& request) -> std::expected<bool, error>;
auto authorized_interaction(sqlite3* connection, std::string_view principal, const std::optional<std::string>& lineage_ref,
                            std::string_view interaction_id) -> std::expected<std::optional<interaction>, error>;
auto same_definition_content(const workflow_definition& left, const workflow_definition& right) -> bool;
auto insert_definition_modules(sqlite3* connection, const workflow_definition& definition) -> std::expected<void, error>;
auto load_definition_modules(sqlite3* connection, workflow_definition& definition) -> std::expected<void, error>;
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
    attempt_ceiling, run_deadline_at, child_ceiling
)
SELECT ?1, json_extract(?2, '$.fingerprint'), 0,
       json_extract(?3, '$.input_bytes'), json_extract(?3, '$.result_bytes'),
       json_extract(?3, '$.evidence_bytes'), json_extract(?3, '$.activity_concurrency'),
       json_extract(?3, '$.attempt_ceiling'),
       (SELECT created_at FROM workflow_runs WHERE id = ?1) + json_extract(?3, '$.run_deadline_ms'),
       -- The default; a configurable ceiling follows the budget's provenance rules.
       64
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
  case run_status::waiting_children:
    return "waiting_children";
  case run_status::waiting_timer:
    return "waiting_timer";
  case run_status::waiting_signal:
    return "waiting_signal";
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
      std::pair{std::string_view{"waiting_timer"}, run_status::waiting_timer},
      std::pair{std::string_view{"waiting_signal"}, run_status::waiting_signal},
      std::pair{std::string_view{"waiting_user"}, run_status::waiting_user},
      std::pair{std::string_view{"paused"}, run_status::paused},
      std::pair{std::string_view{"suspended"}, run_status::suspended},
      std::pair{std::string_view{"completed"}, run_status::completed},
      std::pair{std::string_view{"failed"}, run_status::failed},
      std::pair{std::string_view{"cancelled"}, run_status::cancelled},
      std::pair{std::string_view{"nondeterministic"}, run_status::nondeterministic},
      std::pair{std::string_view{"waiting_children"}, run_status::waiting_children},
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
           to == run_status::waiting_children || to == run_status::waiting_timer || to == run_status::waiting_signal ||
           to == run_status::paused || to == run_status::suspended || is_terminal(to);
  case run_status::waiting_children:
    // Its group resolved (runnable), or, closing, its last owned child ended (completed or failed).
    return to == run_status::runnable || to == run_status::paused || to == run_status::completed || to == run_status::failed ||
           to == run_status::cancelled;
  case run_status::waiting_activity:
    return to == run_status::runnable || to == run_status::paused || to == run_status::suspended || to == run_status::failed ||
           to == run_status::cancelled;
  case run_status::waiting_retry:
  case run_status::waiting_user:
  case run_status::waiting_timer:
  case run_status::waiting_signal:
    return to == run_status::runnable || to == run_status::paused || to == run_status::cancelled;
  case run_status::paused:
    return to == run_status::runnable || to == run_status::waiting_children || to == run_status::waiting_user ||
           to == run_status::waiting_timer || to == run_status::waiting_signal || to == run_status::cancelled;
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

// The index of a run's lease column in @p row, when the query selected it.
auto lease_column(sqlite3_stmt* row, std::string_view name) -> std::optional<int> {
  for (int column = 27; column < sqlite3_column_count(row); ++column) {
    if (auto const* found = sqlite3_column_name(row, column); found != nullptr && name == found) {
      return column;
    }
  }
  return std::nullopt;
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
      // Evaluation lease columns, looked up by name: some queries read a run without them, or put other columns after it.
      .evaluation_owner_ =
          lease_column(row, "evaluation_owner") ? optional_text(row, *lease_column(row, "evaluation_owner")) : std::nullopt,
      .evaluation_lease_expires_at_ = lease_column(row, "evaluation_lease_expires_at")
                                          ? optional_timestamp(*lease_column(row, "evaluation_lease_expires_at"))
                                          : std::nullopt,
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
  observe_event(connection, event);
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
// `[["type","effect"],…]`, for matching (activity_type, effect_class) pairs with json_each.
auto served_array(const std::vector<served_activity>& served) -> std::string {
  std::string encoded("[");
  for (const auto& pair : served) {
    if (encoded.size() > 1U) {
      encoded.push_back(',');
    }
    auto entry = contract_id_array({pair.activity_type_, std::string(effect_name(pair.effect_))});
    entry.pop_back();
    entry += pair.max_running_ ? std::format(",{}]", *pair.max_running_) : std::string(",null]");
    encoded += entry;
  }
  encoded.push_back(']');
  return encoded;
}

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
  AND json_type(?2, '$.attempt_ceiling') = 'integer' AND json_extract(?2, '$.attempt_ceiling') BETWEEN 1 AND 1048576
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
// identity: used by built-in reconciliation and bundle installation.
auto same_definition_content(const workflow_definition& left, const workflow_definition& right) -> bool {
  // The module map is part of a definition's identity: the same entry with a changed module is another
  // definition. Names and digests decide; a digest names exactly one stored source.
  const auto same_modules = std::ranges::equal(left.modules_, right.modules_, [](const auto& one, const auto& other) {
    return one.name_ == other.name_ && one.source_sha256_ == other.source_sha256_;
  });
  return left.name_ == right.name_ && left.version_ == right.version_ && left.source_sha256_ == right.source_sha256_ &&
         left.source_ == right.source_ && left.lua_version_ == right.lua_version_ &&
         left.engine_version_ == right.engine_version_ && left.capabilities_json_ == right.capabilities_json_ &&
         left.default_policy_json_ == right.default_policy_json_ && left.origin_ == right.origin_ && same_modules;
}

// ---------------------------------------------------------------------------
// workflow_definition_modules and lua_module_sources

auto insert_definition_modules(sqlite3* connection, const workflow_definition& definition) -> std::expected<void, error> {
  if (definition.modules_.empty()) {
    return {};
  }
  statement source;
  if (auto prepared = source.prepare(connection, R"sql(
INSERT INTO lua_module_sources (source_sha256, source, created_at) VALUES (?1, ?2, ?3)
ON CONFLICT (source_sha256) DO NOTHING
)sql");
      !prepared) {
    return prepared;
  }
  statement entry;
  if (auto prepared = entry.prepare(connection, R"sql(
INSERT INTO workflow_definition_modules (definition_id, name, source_sha256) VALUES (?1, ?2, ?3)
)sql");
      !prepared) {
    return prepared;
  }
  for (const auto& module : definition.modules_) {
    if (module.source_sha256_ != crypto::sha256_hex(module.source_)) {
      return std::unexpected(error(error_code::invalid_data, std::format("module {} does not match its digest", module.name_)));
    }
    sqlite3_reset(source.get());
    if (auto bound = bind_text(connection, source.get(), 1, module.source_sha256_, "bind module digest"); !bound) {
      return bound;
    }
    if (auto bound = bind_text(connection, source.get(), 2, module.source_, "bind module source"); !bound) {
      return bound;
    }
    if (sqlite3_bind_int64(source.get(), 3, to_milliseconds(definition.created_at_)) != SQLITE_OK ||
        sqlite3_step(source.get()) != SQLITE_DONE) {
      return std::unexpected(constraint_error(connection, "insert module source"));
    }
    sqlite3_reset(entry.get());
    if (auto bound = bind_text(connection, entry.get(), 1, definition.id_, "bind module definition"); !bound) {
      return bound;
    }
    if (auto bound = bind_text(connection, entry.get(), 2, module.name_, "bind module name"); !bound) {
      return bound;
    }
    if (auto bound = bind_text(connection, entry.get(), 3, module.source_sha256_, "bind module map digest"); !bound) {
      return bound;
    }
    if (sqlite3_step(entry.get()) != SQLITE_DONE) {
      return std::unexpected(constraint_error(connection, "insert definition module"));
    }
  }
  return {};
}

auto load_definition_modules(sqlite3* connection, workflow_definition& definition) -> std::expected<void, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT m.name, m.source_sha256, s.source
FROM workflow_definition_modules AS m
JOIN lua_module_sources AS s ON s.source_sha256 = m.source_sha256
WHERE m.definition_id = ?1
ORDER BY m.name
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, definition.id_, "bind module map definition"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  definition.modules_.clear();
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return {};
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read definition modules"));
    }
    auto name   = required_text(query.get(), 0, "workflow_definition_modules.name");
    auto digest = required_text(query.get(), 1, "workflow_definition_modules.source_sha256");
    auto source = required_text(query.get(), 2, "lua_module_sources.source");
    if (!name || !digest || !source) {
      return std::unexpected(error(error_code::invalid_data, "a definition module row is incomplete"));
    }
    definition.modules_.push_back(
        definition_module{.name_ = std::move(*name), .source_sha256_ = std::move(*digest), .source_ = std::move(*source)});
  }
}

// ---------------------------------------------------------------------------
// engine_requests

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
      .id_               = sqlite3_column_int64(query.get(), 0),
      .operation_        = std::move(*operation),
      .operation_digest_ = std::move(*digest),
      .status_           = std::move(*status),
      .outcome_ref_      = optional_text(query.get(), 4),
      .error_code_       = optional_text(query.get(), 5),
      .error_message_    = optional_text(query.get(), 6),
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

// ---------------------------------------------------------------------------
// run control, interactions and bundles (P2c)

constexpr std::string_view interaction_columns =
    "id, run_id, command_key, activity_id, requester_ref, interaction_version, interaction_type, status, prompt, "
    "options_json, spec_json, spec_sha256, response_json, response_sha256, requested_event_sequence, "
    "terminal_event_sequence, requested_at, resolved_at, expires_at";

// ---------------------------------------------------------------------------
// Immutable host-installed workflow bundles and non-console run admission
// (migration 0026).
// ---------------------------------------------------------------------------

constexpr std::string_view bundle_columns =
    "id, bundle_name, bundle_version, qualified_name, definition_id, "
    "input_contract_json, input_contract_sha256, authorized_principals_json, installed_at";

/** The same projection qualified for a join, where `bundle_name` and `bundle_version` are otherwise ambiguous. */
constexpr std::string_view qualified_bundle_columns =
    "workflow_bundles.id, workflow_bundles.bundle_name, workflow_bundles.bundle_version, workflow_bundles.qualified_name, "
    "workflow_bundles.definition_id, workflow_bundles.input_contract_json, workflow_bundles.input_contract_sha256, "
    "workflow_bundles.authorized_principals_json, workflow_bundles.installed_at";

/** The durable spelling of one admission lifecycle state, which is the only vocabulary the schema check admits. */

auto control_intent_name(run_control_intent intent) noexcept -> std::string_view {
  return intent == run_control_intent::pause ? "pause" : "cancel";
}

auto interaction_type_name(interaction_type value) noexcept -> std::string_view {
  switch (value) {
  case interaction_type::question:
    return "question";
  case interaction_type::approval:
    return "approval";
  case interaction_type::choice:
    return "choice";
  }
  std::unreachable();
}

auto parse_interaction_type(std::string_view value) -> std::expected<interaction_type, error> {
  if (value == "question")
    return interaction_type::question;
  if (value == "approval")
    return interaction_type::approval;
  if (value == "choice")
    return interaction_type::choice;
  return std::unexpected(error(error_code::sqlite, "interaction type is invalid"));
}

auto interaction_status_name(interaction_status value) noexcept -> std::string_view {
  switch (value) {
  case interaction_status::pending:
    return "pending";
  case interaction_status::answered:
    return "answered";
  case interaction_status::expired:
    return "expired";
  case interaction_status::cancelled:
    return "cancelled";
  }
  std::unreachable();
}

auto parse_interaction_status(std::string_view value) -> std::expected<interaction_status, error> {
  if (value == "pending")
    return interaction_status::pending;
  if (value == "answered")
    return interaction_status::answered;
  if (value == "expired")
    return interaction_status::expired;
  if (value == "cancelled")
    return interaction_status::cancelled;
  return std::unexpected(error(error_code::sqlite, "interaction status is invalid"));
}

auto read_interaction_row(sqlite3_stmt* row) -> std::expected<interaction, error> {
  auto id          = required_text(row, 0, "interactions.id");
  auto run_id      = required_text(row, 1, "interactions.run_id");
  auto command_key = required_text(row, 2, "interactions.command_key");
  auto type_text   = required_text(row, 6, "interactions.interaction_type");
  auto status_text = required_text(row, 7, "interactions.status");
  auto prompt      = required_text(row, 8, "interactions.prompt");
  auto spec_json   = required_text(row, 10, "interactions.spec_json");
  auto spec_hash   = required_text(row, 11, "interactions.spec_sha256");
  if (!id || !run_id || !command_key || !type_text || !status_text || !prompt || !spec_json || !spec_hash)
    return std::unexpected(error(error_code::sqlite, "interaction row is malformed"));
  auto type   = parse_interaction_type(*type_text);
  auto status = parse_interaction_status(*status_text);
  if (!type || !status)
    return std::unexpected(error(error_code::sqlite, "interaction row has invalid enum state"));
  const auto terminal_sequence = sqlite3_column_type(row, 15) == SQLITE_NULL
                                     ? std::optional<std::uint64_t>{}
                                     : std::optional<std::uint64_t>{static_cast<std::uint64_t>(sqlite3_column_int64(row, 15))};
  const auto resolved_at       = sqlite3_column_type(row, 17) == SQLITE_NULL
                                     ? std::optional<timestamp>{}
                                     : std::optional<timestamp>{from_milliseconds(sqlite3_column_int64(row, 17))};
  const auto expires_at        = sqlite3_column_type(row, 18) == SQLITE_NULL
                                     ? std::optional<timestamp>{}
                                     : std::optional<timestamp>{from_milliseconds(sqlite3_column_int64(row, 18))};
  return interaction{.id_                       = std::move(*id),
                     .run_id_                   = std::move(*run_id),
                     .command_key_              = std::move(*command_key),
                     .activity_id_              = optional_text(row, 3),
                     .requester_ref_            = optional_text(row, 4),
                     .interaction_version_      = static_cast<std::uint64_t>(sqlite3_column_int64(row, 5)),
                     .type_                     = *type,
                     .status_                   = *status,
                     .prompt_                   = std::move(*prompt),
                     .options_json_             = optional_text(row, 9),
                     .spec_json_                = std::move(*spec_json),
                     .spec_sha256_              = std::move(*spec_hash),
                     .response_json_            = optional_text(row, 12),
                     .response_sha256_          = optional_text(row, 13),
                     .requested_event_sequence_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 14)),
                     .terminal_event_sequence_  = terminal_sequence,
                     .requested_at_             = from_milliseconds(sqlite3_column_int64(row, 16)),
                     .resolved_at_              = resolved_at,
                     .expires_at_               = expires_at};
}

constexpr auto start_hold_state_names = std::array<std::string_view, 5>{"held", "admitted", "refused", "expired", "cancelled"};

auto read_start_hold(sqlite3* connection, std::string_view run_id) -> std::expected<std::optional<start_hold>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT interaction_id, state FROM workflow_run_holds WHERE run_id = ?1");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind held run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto const step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<start_hold>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read the hold of a start"));
  }
  auto interaction_id = required_text(query.get(), 0, "workflow_run_holds.interaction_id");
  auto state          = required_text(query.get(), 1, "workflow_run_holds.state");
  if (!interaction_id || !state) {
    return std::unexpected(error(error_code::sqlite, "the hold of a start is malformed"));
  }
  auto const found = std::ranges::find(start_hold_state_names, std::string_view{*state});
  if (found == start_hold_state_names.end()) {
    return std::unexpected(error(error_code::sqlite, "the hold of a start has an unknown state"));
  }
  return start_hold{.interaction_id_ = std::move(*interaction_id),
                    .state_          = static_cast<start_hold_state>(found - start_hold_state_names.begin())};
}

auto settle_start_hold(sqlite3* connection, std::string_view run_id, start_hold_state state) -> std::expected<void, error> {
  statement update;
  if (auto prepared = update.prepare(connection, "UPDATE workflow_run_holds SET state = ?2 WHERE run_id = ?1 AND state = 'held'");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 1, run_id, "bind held run"); !bound) {
    return bound;
  }
  if (auto bound =
          bind_text(connection, update.get(), 2, start_hold_state_names[static_cast<std::size_t>(state)], "bind hold state");
      !bound) {
    return bound;
  }
  if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    return std::unexpected(error(error_code::conflict, "the start is no longer held"));
  }
  return {};
}

auto find_interaction(sqlite3* connection, std::string_view id) -> std::expected<std::optional<interaction>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, std::format("SELECT {} FROM interactions WHERE id = ?1", interaction_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind interaction id"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<interaction>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read interaction"));
  auto value = read_interaction_row(query.get());
  if (!value)
    return std::unexpected(std::move(value.error()));
  return std::optional<interaction>{std::move(*value)};
}

auto json_string_literal(std::string_view value) -> std::string {
  constexpr std::array digits{'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  std::string          result;
  result.reserve(value.size() + 2U);
  result.push_back('"');
  for (const auto character : value) {
    const auto byte = static_cast<unsigned char>(character);
    switch (character) {
    case '"':
      result += "\\\"";
      break;
    case '\\':
      result += "\\\\";
      break;
    case '\b':
      result += "\\b";
      break;
    case '\f':
      result += "\\f";
      break;
    case '\n':
      result += "\\n";
      break;
    case '\r':
      result += "\\r";
      break;
    case '\t':
      result += "\\t";
      break;
    default:
      if (byte < 0x20U) {
        result += "\\u00";
        result.push_back(digits[byte >> 4U]);
        result.push_back(digits[byte & 0x0fU]);
      } else {
        result.push_back(character);
      }
    }
  }
  result.push_back('"');
  return result;
}

auto control_operation_name(run_control_operation operation) noexcept -> std::string_view {
  switch (operation) {
  case run_control_operation::pause:
    return "pause";
  case run_control_operation::resume:
    return "resume";
  case run_control_operation::cancel:
    return "cancel";
  }
  std::unreachable();
}

auto load_control_tree(sqlite3* connection, std::string_view root_id) -> std::expected<std::vector<control_tree_entry>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
WITH RECURSIVE tree(id, depth) AS (
  SELECT id, 0 FROM workflow_runs WHERE id = ?1
  UNION ALL
  SELECT child.id, tree.depth + 1
  FROM workflow_runs AS child
  INNER JOIN tree ON child.parent_run_id = tree.id
)
SELECT run.id, run.definition_id, run.parent_run_id, run.root_run_id,
       run.continued_from_run_id, run.history_generation,
       run.parent_command_key, run.status, run.input_json, run.result_json,
       run.error_json, run.policy_snapshot_json, run.budget_snapshot_json,
       run.auto_resume, run.control_intent, run.control_generation,
       run.control_origin_run_id, run.control_requested_at,
       run.cancellation_generation, run.replay_count, run.resume_count,
       run.last_event_sequence, run.started_at, run.suspended_at,
       run.completed_at, run.created_at, run.updated_at, tree.depth
FROM tree
INNER JOIN workflow_runs AS run ON run.id = tree.id
ORDER BY tree.depth, run.id
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, root_id, "bind controlled tree root"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<control_tree_entry> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return result;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read controlled workflow tree"));
    auto run = read_run_row(query.get());
    if (!run)
      return std::unexpected(std::move(run.error()));
    result.push_back({.run_ = std::move(*run), .depth_ = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 27))});
  }
}

auto store_control_outcome(sqlite3* connection, std::int64_t ledger_id, run_control_operation operation,
                           const run_control_result& result) -> std::expected<void, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO run_control_outcomes (
    engine_request_id, run_id, operation, definition_id, parent_run_id,
    root_run_id, continued_from_run_id, history_generation, parent_command_key,
    run_status, input_json, result_json, error_json, policy_snapshot_json,
    budget_snapshot_json, auto_resume, control_intent, control_generation,
    control_origin_run_id, control_requested_at, cancellation_generation,
    replay_count, resume_count, event_sequence, started_at, suspended_at,
    completed_at, created_at, updated_at, achieved_state, quiesced
) VALUES (
    ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14,
    ?15, ?16, ?17, ?18, ?19, ?20, ?21, ?22, ?23, ?24, ?25, ?26,
    ?27, ?28, ?29, ?30, ?31
)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(insert.get(), 1, ledger_id) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind control outcome ledger"));
  const std::array values{
      std::tuple{2, std::string_view(result.run_.id_), std::string_view("bind control outcome run")},
      std::tuple{3, control_operation_name(operation), std::string_view("bind control outcome operation")},
      std::tuple{4, std::string_view(result.run_.definition_id_), std::string_view("bind control outcome definition")},
      std::tuple{6, std::string_view(result.run_.root_run_id_), std::string_view("bind control outcome root")},
      std::tuple{10, status_name(result.run_.status_), std::string_view("bind control outcome status")},
      std::tuple{11, std::string_view(result.run_.input_json_), std::string_view("bind control outcome input")},
      std::tuple{14, std::string_view(result.run_.policy_snapshot_json_), std::string_view("bind control outcome policy")},
      std::tuple{15, std::string_view(result.run_.budget_snapshot_json_), std::string_view("bind control outcome budget")},
  };
  for (const auto& [index, value, context] : values)
    if (auto bound = bind_text(connection, insert.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  const auto       intent = result.intent_ ? std::optional<std::string>{control_intent_name(*result.intent_)} : std::nullopt;
  const std::array optional_values{
      std::tuple{5, result.run_.parent_run_id_, std::string_view("bind control outcome parent")},
      std::tuple{7, result.run_.continued_from_run_id_, std::string_view("bind control outcome continuation")},
      std::tuple{9, result.run_.parent_command_key_, std::string_view("bind control outcome parent command")},
      std::tuple{12, result.run_.result_json_, std::string_view("bind control outcome result")},
      std::tuple{13, result.run_.error_json_, std::string_view("bind control outcome error")},
      std::tuple{17, intent, std::string_view("bind control outcome intent")},
      std::tuple{19, result.run_.control_origin_run_id_, std::string_view("bind control outcome origin")},
  };
  for (const auto& [index, value, context] : optional_values)
    if (auto bound = bind_optional_text(connection, insert.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  const std::array optional_timestamps{
      std::tuple{20, result.run_.control_requested_at_, std::string_view("bind control outcome requested time")},
      std::tuple{25, result.run_.started_at_, std::string_view("bind control outcome started time")},
      std::tuple{26, result.run_.suspended_at_, std::string_view("bind control outcome suspended time")},
      std::tuple{27, result.run_.completed_at_, std::string_view("bind control outcome completed time")},
  };
  for (const auto& [index, value, context] : optional_timestamps)
    if (auto bound = bind_optional_timestamp(connection, insert.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  const std::array integers{
      std::tuple{8, result.run_.history_generation_, std::string_view("control outcome history generation")},
      std::tuple{18, result.control_generation_, std::string_view("control outcome generation")},
      std::tuple{21, result.cancellation_generation_, std::string_view("control outcome cancellation generation")},
      std::tuple{22, result.run_.replay_count_, std::string_view("control outcome replay count")},
      std::tuple{23, result.run_.resume_count_, std::string_view("control outcome resume count")},
      std::tuple{24, result.run_.last_event_sequence_, std::string_view("control outcome sequence")},
  };
  for (const auto& [index, value, context] : integers) {
    auto converted = sqlite_integer(value, context);
    if (!converted)
      return std::unexpected(std::move(converted.error()));
    if (sqlite3_bind_int64(insert.get(), index, *converted) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, context));
  }
  if (sqlite3_bind_int(insert.get(), 16, result.run_.auto_resume_ ? 1 : 0) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 28, to_milliseconds(result.run_.created_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 29, to_milliseconds(result.run_.updated_at_)) != SQLITE_OK ||
      sqlite3_bind_int(insert.get(), 30, result.achieved_state_ ? 1 : 0) != SQLITE_OK ||
      sqlite3_bind_int(insert.get(), 31, result.quiesced_ ? 1 : 0) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind control outcome values"));
  if (sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert durable control outcome"));
  return {};
}

auto replay_control_outcome(database&, sqlite3* connection, std::int64_t ledger_id) -> std::expected<run_control_result, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT run_id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, run_status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       event_sequence, started_at, suspended_at, completed_at, created_at, updated_at,
       achieved_state, quiesced
FROM run_control_outcomes
WHERE engine_request_id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(query.get(), 1, ledger_id) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind replayed control ledger"));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::sqlite, "durable control outcome is missing"));
  auto snapshot = read_run_row(query.get());
  if (!snapshot)
    return std::unexpected(std::move(snapshot.error()));
  const auto intent = snapshot->control_intent_;
  return run_control_result{.run_                     = std::move(*snapshot),
                            .intent_                  = intent,
                            .control_generation_      = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 15)),
                            .cancellation_generation_ = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 18)),
                            .replayed_                = true,
                            .achieved_state_          = sqlite3_column_int(query.get(), 27) != 0,
                            .quiesced_                = sqlite3_column_int(query.get(), 28) != 0};
}

auto validate_interaction_spec(sqlite3* connection, const interaction& value) -> std::expected<void, error> {
  if (value.interaction_version_ != 1U || value.status_ != interaction_status::pending || value.command_key_.empty() ||
      value.command_key_.size() > 256U || value.prompt_.empty() || value.prompt_.size() > 16U * 1024U ||
      value.spec_json_.empty() || value.spec_json_.size() > 64U * 1024U || !valid_utf8(value.command_key_) ||
      !valid_utf8(value.prompt_) || !valid_utf8(value.spec_json_) || value.spec_sha256_ != crypto::sha256_hex(value.spec_json_) ||
      value.response_json_ || value.response_sha256_ || value.terminal_event_sequence_ || value.resolved_at_) {
    return std::unexpected(error(error_code::invalid_data, "interaction specification is invalid or exceeds its bounds"));
  }
  if ((value.type_ == interaction_type::choice) != value.options_json_.has_value())
    return std::unexpected(error(error_code::invalid_data, "interaction options do not match its type"));
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT json_extract(?1, '$.version'), json_extract(?1, '$.type'),
       json_extract(?1, '$.prompt'), json_type(?1, '$.options'),
       json_extract(?1, '$.options'), json_type(?1, '$.expires_at'),
       json_extract(?1, '$.expires_at'),
       (SELECT count(*) FROM json_each(?1)),
       (SELECT count(*) FROM json_each(?1)
        WHERE key NOT IN ('version', 'type', 'prompt', 'options', 'expires_at')),
       (SELECT count(*) FROM json_each(?1) WHERE key = 'options'),
       (SELECT count(*) FROM json_each(?1) WHERE key = 'expires_at')
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, value.spec_json_, "bind interaction specification"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::invalid_data, "interaction specification must be a JSON object"));
  auto type   = required_text(query.get(), 1, "interaction specification type");
  auto prompt = required_text(query.get(), 2, "interaction specification prompt");
  if (!type || !prompt || sqlite3_column_int64(query.get(), 0) != 1 || *type != interaction_type_name(value.type_) ||
      *prompt != value.prompt_ || sqlite3_column_int64(query.get(), 8) != 0)
    return std::unexpected(error(error_code::invalid_data, "interaction specification fields are invalid"));
  const auto options_count = sqlite3_column_int64(query.get(), 9);
  if (value.options_json_) {
    auto extracted = required_text(query.get(), 4, "interaction specification options");
    if (!extracted || optional_text(query.get(), 3) != "array" || options_count != 1 || *extracted != *value.options_json_)
      return std::unexpected(error(error_code::invalid_data, "interaction choice options are invalid"));
    statement choices;
    if (auto prepared = choices.prepare(connection, R"sql(
SELECT count(*), count(DISTINCT value),
       count(*) FILTER (WHERE type <> 'text' OR length(cast(value AS blob)) NOT BETWEEN 1 AND 1024)
FROM json_each(?1)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, choices.get(), 1, *value.options_json_, "bind interaction choices"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(choices.get()) != SQLITE_ROW || sqlite3_column_int64(choices.get(), 0) < 1 ||
        sqlite3_column_int64(choices.get(), 0) > 64 ||
        sqlite3_column_int64(choices.get(), 0) != sqlite3_column_int64(choices.get(), 1) ||
        sqlite3_column_int64(choices.get(), 2) != 0)
      return std::unexpected(error(error_code::invalid_data, "interaction choices are invalid or exceed their bounds"));
  } else if (options_count != 0) {
    return std::unexpected(error(error_code::invalid_data, "interaction options must be absent"));
  }
  const auto expiry_count = sqlite3_column_int64(query.get(), 10);
  if (value.expires_at_) {
    if (expiry_count != 1 || optional_text(query.get(), 5) != "integer" ||
        sqlite3_column_int64(query.get(), 6) != to_milliseconds(*value.expires_at_))
      return std::unexpected(error(error_code::invalid_data, "interaction expiry is invalid"));
  } else if (expiry_count != 0) {
    return std::unexpected(error(error_code::invalid_data, "interaction expiry must be absent"));
  }
  const auto expected_fields = 3 + (value.options_json_ ? 1 : 0) + (value.expires_at_ ? 1 : 0);
  if (sqlite3_column_int64(query.get(), 7) != expected_fields)
    return std::unexpected(error(error_code::invalid_data, "interaction specification has unexpected fields"));
  return {};
}

auto insert_interaction(sqlite3* connection, const interaction& value) -> std::expected<void, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO interactions (
    id, run_id, command_key, activity_id, requester_ref, interaction_version,
    interaction_type, status, prompt, options_json, spec_json, spec_sha256,
    response_json, response_sha256, requested_event_sequence,
    terminal_event_sequence, requested_at, resolved_at, expires_at
) VALUES (
    ?1, ?2, ?3, ?4, ?5, ?6, ?7, 'pending', ?8, ?9, ?10, ?11,
    NULL, NULL, ?12, NULL, ?13, NULL, ?14
)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array text_values{
      std::tuple{1, std::string_view(value.id_), std::string_view("bind interaction id")},
      std::tuple{2, std::string_view(value.run_id_), std::string_view("bind interaction run")},
      std::tuple{3, std::string_view(value.command_key_), std::string_view("bind interaction command")},
      std::tuple{7, interaction_type_name(value.type_), std::string_view("bind interaction type")},
      std::tuple{8, std::string_view(value.prompt_), std::string_view("bind interaction prompt")},
      std::tuple{10, std::string_view(value.spec_json_), std::string_view("bind interaction specification")},
      std::tuple{11, std::string_view(value.spec_sha256_), std::string_view("bind interaction specification hash")},
  };
  for (const auto& [index, text, context] : text_values)
    if (auto bound = bind_text(connection, insert.get(), index, text, context); !bound)
      return std::unexpected(std::move(bound.error()));
  for (const auto& [index, text, context] : std::array{
           std::tuple{4, value.activity_id_, std::string_view("bind interaction activity")},
           std::tuple{5, value.requester_ref_, std::string_view("bind interaction requester")},
           std::tuple{9, value.options_json_, std::string_view("bind interaction options")},
       })
    if (auto bound = bind_optional_text(connection, insert.get(), index, text, context); !bound)
      return std::unexpected(std::move(bound.error()));
  const auto version  = sqlite_integer(value.interaction_version_, "interaction version");
  const auto sequence = sqlite_integer(value.requested_event_sequence_, "interaction requested sequence");
  if (!version || !sequence)
    return std::unexpected(error(error_code::invalid_data, "interaction integer exceeds SQLite range"));
  if (sqlite3_bind_int64(insert.get(), 6, *version) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 12, *sequence) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 13, to_milliseconds(value.requested_at_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind interaction values"));
  if (value.expires_at_) {
    if (sqlite3_bind_int64(insert.get(), 14, to_milliseconds(*value.expires_at_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind interaction expiry"));
  } else if (sqlite3_bind_null(insert.get(), 14) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind null interaction expiry"));
  }
  if (sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert interaction"));
  return {};
}

auto interaction_event_payload(const interaction& value, std::string_view event_type) -> std::string {
  const auto response = value.response_sha256_ ? std::format("\"{}\"", *value.response_sha256_) : "null";
  const auto expiry   = value.expires_at_ ? std::to_string(to_milliseconds(*value.expires_at_)) : "null";
  return std::format(
      R"json({{"event_type":"{}","expires_at":{},"interaction_id":"{}","interaction_type":"{}","response_sha256":{},"schema_version":1,"spec_sha256":"{}"}})json",
      event_type, expiry, value.id_, interaction_type_name(value.type_), response, value.spec_sha256_);
}

auto append_interaction_event(sqlite3* connection, const interaction& value, std::string_view event_id,
                              std::string_view event_type, std::string_view correlation_id, timestamp created_at,
                              std::uint64_t sequence) -> std::expected<void, error> {
  return insert_event(connection, {.id_                 = std::string(event_id),
                                   .run_id_             = value.run_id_,
                                   .sequence_           = sequence,
                                   .event_type_         = std::string(event_type),
                                   .command_key_        = value.command_key_,
                                   .activity_id_        = value.activity_id_,
                                   .interaction_id_     = value.id_,
                                   .causation_event_id_ = std::nullopt,
                                   .correlation_id_     = std::string(correlation_id),
                                   .payload_json_       = interaction_event_payload(value, event_type),
                                   .created_at_         = created_at});
}

auto same_interaction_command(const interaction& left, const interaction& right) noexcept -> bool {
  return left.run_id_ == right.run_id_ && left.command_key_ == right.command_key_ && left.activity_id_ == right.activity_id_ &&
         left.requester_ref_ == right.requester_ref_ && left.interaction_version_ == right.interaction_version_ &&
         left.type_ == right.type_ && left.prompt_ == right.prompt_ && left.options_json_ == right.options_json_ &&
         left.spec_json_ == right.spec_json_ && left.spec_sha256_ == right.spec_sha256_ &&
         left.requested_event_sequence_ == right.requested_event_sequence_ && left.expires_at_ == right.expires_at_;
}

auto validate_interaction_answer(sqlite3* connection, const interaction& value, std::string_view response_json,
                                 std::string_view response_sha256) -> std::expected<void, error> {
  if (response_json.empty() || response_json.size() > 16U * 1024U || !valid_utf8(response_json) ||
      response_sha256 != crypto::sha256_hex(response_json))
    return std::unexpected(error(error_code::invalid_data, "interaction answer is invalid or exceeds its bounds"));
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT json_type(?1), json_extract(?1, '$')"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, response_json, "bind interaction answer"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW || optional_text(query.get(), 0) != "text")
    return std::unexpected(error(error_code::invalid_data, "interaction answer must be a JSON string"));
  auto decoded = required_text(query.get(), 1, "decoded interaction answer");
  if (!decoded || decoded->empty() || decoded->size() > 16U * 1024U || !valid_utf8(*decoded))
    return std::unexpected(error(error_code::invalid_data, "interaction answer text is invalid or exceeds its bounds"));
  if (value.type_ == interaction_type::approval && *decoded != "approve" && *decoded != "reject")
    return std::unexpected(error(error_code::invalid_data, "interaction approval answer is invalid"));
  if (value.type_ == interaction_type::choice) {
    statement choice;
    if (auto prepared = choice.prepare(connection, "SELECT 1 FROM json_each(?1) WHERE type = 'text' AND value = ?2 LIMIT 1");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, choice.get(), 1, *value.options_json_, "bind answer choices"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, choice.get(), 2, *decoded, "bind decoded choice"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(choice.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::invalid_data, "interaction choice answer is invalid"));
  }
  return {};
}

/** The durable spelling of one admission lifecycle state, which is the only vocabulary the schema check admits. */
constexpr auto admission_state_name(bundle_admission_state state) noexcept -> std::string_view {
  switch (state) {
  case bundle_admission_state::installed:
    return "installed";
  case bundle_admission_state::published:
    return "published";
  case bundle_admission_state::retired:
    return "retired";
  }
  std::unreachable();
}

auto parse_admission_state(std::string_view value) -> std::expected<bundle_admission_state, error> {
  if (value == "installed")
    return bundle_admission_state::installed;
  if (value == "published")
    return bundle_admission_state::published;
  if (value == "retired")
    return bundle_admission_state::retired;
  return std::unexpected(error(error_code::sqlite, "workflow bundle lifecycle row carries an unknown admission state"));
}

constexpr auto is_lowercase_sha256(std::string_view value) noexcept -> bool {
  return value.size() == 64U && std::ranges::all_of(value, [](char character) {
           return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
         });
}

/** Canonicalize an authorized-principal set into the sorted, de-duplicated JSON array frozen on the row. */
auto canonical_principals_json(std::vector<std::string> principals) -> std::string {
  std::ranges::sort(principals);
  const auto duplicates = std::ranges::unique(principals);
  principals.erase(duplicates.begin(), duplicates.end());
  std::string canonical{"["};
  for (std::size_t index = 0; index < principals.size(); ++index) {
    if (index != 0) {
      canonical.push_back(',');
    }
    canonical += json_string_literal(principals[index]);
  }
  canonical.push_back(']');
  return canonical;
}

/** Read a frozen principal array back through SQLite's own JSON reader rather than a hand-rolled parser. */
auto read_principals(sqlite3* connection, std::string_view canonical) -> std::expected<std::vector<std::string>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT value FROM json_each(?1) ORDER BY key"); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, canonical, "bind bundle principals"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<std::string> principals;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      break;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read bundle authorized principals"));
    }
    auto value = required_text(query.get(), 0, "workflow_bundles.authorized_principals_json");
    if (!value) {
      return std::unexpected(std::move(value.error()));
    }
    principals.push_back(std::move(*value));
  }
  return principals;
}

// ---------------------------------------------------------------------------
// run_capability_grants and workflow_bundle_grants

auto sorted_grants(std::vector<capability_grant> grants) -> std::expected<std::vector<capability_grant>, error> {
  std::ranges::sort(grants, {}, &capability_grant::capability_);
  if (auto const twice = std::ranges::adjacent_find(grants, {}, &capability_grant::capability_); twice != grants.end()) {
    return std::unexpected(error(error_code::invalid_data, std::format("capability {} is granted twice", twice->capability_)));
  }
  return grants;
}

// `table` and `owner_column` are fixed names from this file, never caller input.
auto insert_grants(sqlite3* connection, std::string_view table, std::string_view owner_column, std::string_view owner,
                   const std::vector<capability_grant>& grants) -> std::expected<void, error> {
  if (grants.empty()) {
    return {};
  }
  statement insert;
  if (auto prepared = insert.prepare(
          connection, std::format("INSERT INTO {} ({}, capability, limits_json) VALUES (?1, ?2, ?3)", table, owner_column));
      !prepared) {
    return prepared;
  }
  for (auto const& grant : grants) {
    sqlite3_reset(insert.get());
    if (auto bound = bind_text(connection, insert.get(), 1, owner, "bind grant owner"); !bound) {
      return bound;
    }
    if (auto bound = bind_text(connection, insert.get(), 2, grant.capability_, "bind grant capability"); !bound) {
      return bound;
    }
    if (auto bound = bind_text(connection, insert.get(), 3, grant.limits_json_, "bind grant limits"); !bound) {
      return bound;
    }
    if (sqlite3_step(insert.get()) != SQLITE_DONE) {
      return std::unexpected(constraint_error(connection, std::format("insert grant of {}", grant.capability_)));
    }
  }
  return {};
}

auto insert_run_slots(sqlite3* connection, std::string_view run_id, const std::vector<run_slot>& slots, timestamp at)
    -> std::expected<void, error> {
  for (auto const& slot : slots) {
    auto const digest = crypto::sha256_hex(slot.source_);
    statement  source;
    if (auto prepared = source.prepare(connection, "INSERT INTO lua_module_sources (source_sha256, source, created_at) "
                                                   "VALUES (?1, ?2, ?3) ON CONFLICT (source_sha256) DO NOTHING");
        !prepared) {
      return prepared;
    }
    if (auto bound = bind_text(connection, source.get(), 1, digest, "bind slot source digest"); !bound) {
      return bound;
    }
    if (auto bound = bind_text(connection, source.get(), 2, slot.source_, "bind slot source"); !bound) {
      return bound;
    }
    if (sqlite3_bind_int64(source.get(), 3, to_milliseconds(at)) != SQLITE_OK || sqlite3_step(source.get()) != SQLITE_DONE) {
      return std::unexpected(constraint_error(connection, "store a slot's code"));
    }
    statement copy;
    if (auto prepared = copy.prepare(connection, "INSERT INTO workflow_run_slots (run_id, name, surface, source_sha256) "
                                                 "VALUES (?1, ?2, ?3, ?4)");
        !prepared) {
      return prepared;
    }
    for (int  index = 0;
         auto value : {run_id, std::string_view{slot.name_}, std::string_view{slot.surface_}, std::string_view{digest}}) {
      if (auto bound = bind_text(connection, copy.get(), ++index, value, "bind a run's slot"); !bound) {
        return bound;
      }
    }
    if (sqlite3_step(copy.get()) != SQLITE_DONE) {
      return std::unexpected(constraint_error(connection, "keep a run's copy of a slot's code"));
    }
  }
  return {};
}

auto copy_run_slots(sqlite3* connection, std::string_view from, std::string_view run_id) -> std::expected<void, error> {
  statement copy;
  if (auto prepared = copy.prepare(connection, "INSERT INTO workflow_run_slots (run_id, name, surface, source_sha256) "
                                               "SELECT ?2, name, surface, source_sha256 FROM workflow_run_slots "
                                               "WHERE run_id = ?1");
      !prepared) {
    return prepared;
  }
  if (auto bound = bind_text(connection, copy.get(), 1, from, "bind the run copied from"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, copy.get(), 2, run_id, "bind the run copied to"); !bound) {
    return bound;
  }
  if (sqlite3_step(copy.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "pass on a run's copies of slots"));
  }
  return {};
}

auto read_grants(sqlite3* connection, std::string_view table, std::string_view owner_column, std::string_view owner)
    -> std::expected<std::vector<capability_grant>, error> {
  statement query;
  if (auto prepared =
          query.prepare(connection, std::format("SELECT capability, limits_json FROM {} WHERE {} = ?1 ORDER BY capability", table,
                                                owner_column));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, owner, "bind grant owner"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<capability_grant> grants;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return grants;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read grants"));
    }
    auto capability = required_text(query.get(), 0, "grant capability");
    auto limits     = required_text(query.get(), 1, "grant limits_json");
    if (!capability || !limits) {
      return std::unexpected(error(error_code::sqlite, "a grant row is malformed"));
    }
    grants.push_back(capability_grant{.capability_ = std::move(*capability), .limits_json_ = std::move(*limits)});
  }
}

auto read_bundle_row(sqlite3* connection, sqlite3_stmt* row) -> std::expected<workflow_bundle, error> {
  auto id             = required_text(row, 0, "workflow_bundles.id");
  auto name           = required_text(row, 1, "workflow_bundles.bundle_name");
  auto qualified_name = required_text(row, 3, "workflow_bundles.qualified_name");
  auto definition_id  = required_text(row, 4, "workflow_bundles.definition_id");
  auto contract       = required_text(row, 5, "workflow_bundles.input_contract_json");
  auto digest         = required_text(row, 6, "workflow_bundles.input_contract_sha256");
  auto principals     = required_text(row, 7, "workflow_bundles.authorized_principals_json");
  if (!id || !name || !qualified_name || !definition_id || !contract || !digest || !principals) {
    return std::unexpected(error(error_code::sqlite, "workflow bundle row is malformed"));
  }
  auto parsed_principals = read_principals(connection, *principals);
  if (!parsed_principals) {
    return std::unexpected(std::move(parsed_principals.error()));
  }
  auto      manifest = std::string{};
  statement kept;
  if (auto prepared = kept.prepare(connection, "SELECT manifest_json FROM workflow_bundle_manifests WHERE bundle_id = ?1");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, kept.get(), 1, *id, "bind bundle id for its manifest"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto const step = sqlite3_step(kept.get()); step == SQLITE_ROW) {
    manifest = optional_text(kept.get(), 0).value_or(std::string{});
  } else if (step != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "read a workflow bundle's manifest"));
  }
  auto      pools = std::vector<pool_use>{};
  statement stated;
  if (auto prepared =
          stated.prepare(connection, "SELECT pool, slots FROM workflow_bundle_pools WHERE bundle_id = ?1 ORDER BY pool");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, stated.get(), 1, *id, "bind bundle id for its pools"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  while (true) {
    auto const step = sqlite3_step(stated.get());
    if (step == SQLITE_DONE) {
      break;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read a workflow bundle's pools"));
    }
    auto pool = required_text(stated.get(), 0, "workflow_bundle_pools.pool");
    if (!pool) {
      return std::unexpected(std::move(pool.error()));
    }
    pools.push_back({.pool_ = std::move(*pool), .slots_ = static_cast<std::uint32_t>(sqlite3_column_int64(stated.get(), 1))});
  }
  auto grants = read_grants(connection, "workflow_bundle_grants", "bundle_id", *id);
  if (!grants) {
    return std::unexpected(std::move(grants.error()));
  }
  return workflow_bundle{
      .id_ = std::move(*id),
      .identity_ =
          workflow_bundle_identity{
              .name_                  = std::move(*name),
              .version_               = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
              .input_contract_json_   = std::move(*contract),
              .input_contract_sha256_ = std::move(*digest),
              .authorized_principals_ = std::move(*parsed_principals),
              .grants_                = std::move(*grants),
              .pools_                 = std::move(pools),
              .manifest_json_         = std::move(manifest),
          },
      .qualified_name_ = std::move(*qualified_name),
      .definition_id_  = std::move(*definition_id),
      .installed_at_   = from_milliseconds(sqlite3_column_int64(row, 8)),
  };
}

auto read_definition_by_id(sqlite3* connection, std::string_view id) -> std::expected<std::optional<workflow_definition>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, name, version, source, source_sha256, lua_version, engine_version,
       capabilities_json, default_policy_json, origin, created_by_session_id, created_at
FROM workflow_definitions
WHERE id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind bundle definition id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<workflow_definition>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read bundle workflow definition"));
  }
  auto record = read_definition_row(query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  sqlite3_reset(query.get());
  if (auto modules = load_definition_modules(connection, *record); !modules) {
    return std::unexpected(std::move(modules.error()));
  }
  return std::optional<workflow_definition>{std::move(*record)};
}

auto read_definition_by_name(sqlite3* connection, std::string_view name, std::int64_t version)
    -> std::expected<std::optional<workflow_definition>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, name, version, source, source_sha256, lua_version, engine_version,
       capabilities_json, default_policy_json, origin, created_by_session_id, created_at
FROM workflow_definitions
WHERE name = ?1 AND version = ?2
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, name, "bind bundle definition name"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(query.get(), 2, version) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind bundle definition version"));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<workflow_definition>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read bundle workflow definition"));
  }
  auto record = read_definition_row(query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  sqlite3_reset(query.get());
  if (auto modules = load_definition_modules(connection, *record); !modules) {
    return std::unexpected(std::move(modules.error()));
  }
  return std::optional<workflow_definition>{std::move(*record)};
}

auto insert_bundle_definition(sqlite3* connection, const workflow_definition& definition, std::int64_t version)
    -> std::expected<void, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO workflow_definitions (
    id, name, version, source, source_sha256, lua_version, engine_version,
    capabilities_json, default_policy_json, origin, created_by_session_id, created_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)
)sql");
      !prepared) {
    return prepared;
  }
  const std::array bindings{
      std::tuple{1, std::string_view(definition.id_), std::string_view("bind bundle definition id")},
      std::tuple{2, std::string_view(definition.name_), std::string_view("bind bundle definition name")},
      std::tuple{4, std::string_view(definition.source_), std::string_view("bind bundle definition source")},
      std::tuple{5, std::string_view(definition.source_sha256_), std::string_view("bind bundle definition hash")},
      std::tuple{6, std::string_view(definition.lua_version_), std::string_view("bind bundle definition Lua version")},
      std::tuple{7, std::string_view(definition.engine_version_), std::string_view("bind bundle definition engine version")},
      std::tuple{8, std::string_view(definition.capabilities_json_), std::string_view("bind bundle definition capabilities")},
      std::tuple{9, std::string_view(definition.default_policy_json_), std::string_view("bind bundle definition policy")},
      std::tuple{10, origin_name(definition.origin_), std::string_view("bind bundle definition origin")},
  };
  for (const auto& [index, text, context] : bindings) {
    if (auto bound = bind_text(connection, insert.get(), index, text, context); !bound) {
      return bound;
    }
  }
  if (auto bound =
          bind_optional_text(connection, insert.get(), 11, definition.created_by_session_id_, "bind bundle definition author");
      !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(insert.get(), 3, version) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 12, to_milliseconds(definition.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert bundle workflow definition"));
  }
  return insert_definition_modules(connection, definition);
}

/** Resolve one installed bundle by its `name`/`version` selector on an already-open connection. */
auto read_bundle_by_selector(sqlite3* connection, std::string_view name, std::int64_t version)
    -> std::expected<std::optional<workflow_bundle>, error> {
  statement query;
  if (auto prepared =
          query.prepare(connection, std::format("SELECT {} FROM workflow_bundles WHERE bundle_name = ?1 AND bundle_version = ?2",
                                                bundle_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, name, "bind bundle selector name"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(query.get(), 2, version) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind bundle selector version"));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<workflow_bundle>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read workflow bundle by selector"));
  }
  auto record = read_bundle_row(connection, query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<workflow_bundle>{std::move(*record)};
}

/** Read one bundle's mutable lifecycle state on an already-open connection. */
auto read_admission_state(sqlite3* connection, std::string_view id)
    -> std::expected<std::optional<bundle_admission_state>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT admission_state FROM workflow_bundle_lifecycle WHERE bundle_id = ?1");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind bundle lifecycle id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<bundle_admission_state>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read workflow bundle lifecycle state"));
  }
  auto value = required_text(query.get(), 0, "workflow_bundle_lifecycle.admission_state");
  if (!value) {
    return std::unexpected(std::move(value.error()));
  }
  auto parsed = parse_admission_state(*value);
  if (!parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  return std::optional<bundle_admission_state>{*parsed};
}

/** Move one bundle's lifecycle row to @p state, reporting how many rows the update actually changed. */
auto write_admission_state(sqlite3* connection, std::string_view id, bundle_admission_state state, timestamp updated_at)
    -> std::expected<int, error> {
  statement update;
  if (auto prepared = update.prepare(
          connection, "UPDATE workflow_bundle_lifecycle SET admission_state = ?1, updated_at = ?2 WHERE bundle_id = ?3");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 1, admission_state_name(state), "bind bundle lifecycle state"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 3, id, "bind bundle lifecycle id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(updated_at)) != SQLITE_OK ||
      sqlite3_step(update.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "update workflow bundle lifecycle state"));
  }
  return sqlite3_changes(connection);
}

// ---------------------------------------------------------------------------
// engine request admission: the same decisions Centurion's request
// ledger made, keyed by scope and key, with the operation named by the engine.

auto admit_engine_request(sqlite3* connection, const request_identity& identity, std::string_view operation, timestamp created_at,
                          bool preserve_failure_type, bool defer_replay_failure)
    -> std::expected<engine_request_admission, error> {
  if (!valid_request_identity(identity)) {
    return std::unexpected(error(error_code::invalid_data, "request identity is incomplete or malformed"));
  }
  auto existing = find_request(connection, identity);
  if (!existing) {
    return std::unexpected(std::move(existing.error()));
  }
  if (*existing) {
    auto& recorded = **existing;
    if (recorded.operation_ != operation || recorded.operation_digest_ != identity.operation_digest_) {
      return std::unexpected(error(error_code::conflict, "request key was already used for a different operation"));
    }
    if (recorded.status_ == "failed") {
      if (!recorded.error_code_ || !recorded.error_message_) {
        return std::unexpected(error(error_code::sqlite, "recorded request refusal is malformed"));
      }
      if (preserve_failure_type) {
        auto const& code        = *recorded.error_code_;
        auto const  stored_code = code == "not_found"             ? error_code::not_found
                                  : code == "conflict"            ? error_code::conflict
                                  : code == "invalid_argument"    ? error_code::invalid_data
                                  : code == "failed_precondition" ? error_code::invalid_state
                                                                  : error_code::invalid_state;
        if (defer_replay_failure) {
          return engine_request_admission{.replay_ref_     = std::nullopt,
                                          .replay_kind_    = std::nullopt,
                                          .replay_failure_ = error(stored_code, std::move(*recorded.error_message_)),
                                          .row_id_         = recorded.id_};
        }
        return std::unexpected(error(stored_code, std::move(*recorded.error_message_)));
      }
      return std::unexpected(
          error(error_code::invalid_state, std::format("{}\n{}", *recorded.error_code_, *recorded.error_message_)));
    }
    if (recorded.status_ != "completed" || !recorded.outcome_ref_) {
      return std::unexpected(error(error_code::invalid_state, "recorded request outcome is not replayable"));
    }
    statement kind;
    if (auto prepared = kind.prepare(connection, "SELECT outcome_kind FROM engine_requests WHERE id = ?1"); !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (sqlite3_bind_int64(kind.get(), 1, recorded.id_) != SQLITE_OK || sqlite3_step(kind.get()) != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read recorded request outcome kind"));
    }
    return engine_request_admission{.replay_ref_     = std::move(recorded.outcome_ref_),
                                    .replay_kind_    = optional_text(kind.get(), 0),
                                    .replay_failure_ = std::nullopt,
                                    .row_id_         = recorded.id_};
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO engine_requests (scope, request_key, operation, operation_digest, status, created_at)
VALUES (?1, ?2, ?3, ?4, 'running', ?5)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  for (auto const& [index, text] : std::array{
           std::pair{1, std::string_view{identity.scope_}},
           std::pair{2, std::string_view{identity.key_}},
           std::pair{3, operation},
           std::pair{4, std::string_view{identity.operation_digest_}},
       }) {
    if (auto bound = bind_text(connection, insert.get(), index, text, "bind engine request"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(insert.get(), 5, to_milliseconds(created_at)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "admit engine request"));
  }
  return engine_request_admission{.replay_ref_     = std::nullopt,
                                  .replay_kind_    = std::nullopt,
                                  .replay_failure_ = std::nullopt,
                                  .row_id_         = sqlite3_last_insert_rowid(connection)};
}

auto complete_engine_request(sqlite3* connection, std::int64_t row_id, std::string_view outcome_ref,
                             std::optional<std::string_view> outcome_kind, timestamp completed_at) -> std::expected<void, error> {
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE engine_requests
SET status = 'completed', outcome_ref = ?1, outcome_kind = ?2, completed_at = ?3
WHERE id = ?4 AND status = 'running'
)sql");
      !prepared) {
    return prepared;
  }
  if (auto bound = bind_text(connection, update.get(), 1, outcome_ref, "bind request outcome"); !bound) {
    return bound;
  }
  auto const kind_bound = outcome_kind ? sqlite3_bind_text64(update.get(), 2, outcome_kind->data(), outcome_kind->size(),
                                                             SQLITE_TRANSIENT, SQLITE_UTF8)
                                       : sqlite3_bind_null(update.get(), 2);
  if (kind_bound != SQLITE_OK || sqlite3_bind_int64(update.get(), 3, to_milliseconds(completed_at)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 4, row_id) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    return std::unexpected(error(error_code::conflict, "engine request changed before completion"));
  }
  return {};
}

auto fail_engine_request(sqlite3* connection, std::int64_t row_id, const request_failure& failure, timestamp completed_at)
    -> std::expected<void, error> {
  if (failure.error_code_.empty() || failure.error_message_.empty()) {
    return std::unexpected(error(error_code::invalid_data, "a recorded refusal needs a stable code and a message"));
  }
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE engine_requests
SET status = 'failed', error_code = ?1, error_message = ?2, completed_at = ?3
WHERE id = ?4 AND status = 'running'
)sql");
      !prepared) {
    return prepared;
  }
  if (auto bound = bind_text(connection, update.get(), 1, failure.error_code_, "bind request failure code"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, update.get(), 2, failure.error_message_, "bind request failure message"); !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(update.get(), 3, to_milliseconds(completed_at)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 4, row_id) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    return std::unexpected(error(error_code::conflict, "engine request changed before its refusal was recorded"));
  }
  return {};
}

// ---------------------------------------------------------------------------
// run ownership

// One rule for both arms Centurion had: a request that names a
// lineage_ref matches only owner rows with that ref; a request that names
// none matches only rows without one. `IS` compares NULL to NULL, so a
// single predicate expresses both, and neither arm can fall back to the other.
auto authorized_control_target(sqlite3* connection, const run_control_request& request) -> std::expected<bool, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT 1 FROM run_owners
WHERE run_id = ?1 AND principal = ?2 AND lineage_ref IS ?3
LIMIT 1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, request.run_id_, "bind control run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 2, request.request_.scope_, "bind control principal"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, query.get(), 3, request.lineage_ref_, "bind control lineage"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto const step = sqlite3_step(query.get());
  if (step == SQLITE_ROW) {
    return true;
  }
  if (step == SQLITE_DONE) {
    return false;
  }
  return std::unexpected(sqlite_error(connection, "authorize controlled workflow run"));
}

auto authorized_interaction(sqlite3* connection, std::string_view principal, const std::optional<std::string>& lineage_ref,
                            std::string_view interaction_id) -> std::expected<std::optional<interaction>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, std::format(R"sql(
SELECT {}
FROM interactions
WHERE interactions.id = ?1 AND EXISTS (
  SELECT 1 FROM run_owners
  WHERE run_owners.run_id = interactions.run_id
    AND run_owners.principal = ?2 AND run_owners.lineage_ref IS ?3
)
)sql",
                                                            interaction_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, interaction_id, "bind authorized interaction"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 2, principal, "bind interaction principal"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, query.get(), 3, lineage_ref, "bind interaction lineage"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::optional<interaction>{};
  }
  auto value = read_interaction_row(query.get());
  if (!value) {
    return std::unexpected(std::move(value.error()));
  }
  return std::optional<interaction>{std::move(*value)};
}

} // namespace centurion::engine::store::detail
/// @endcond
