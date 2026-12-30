/// @file
/// @brief Implements the workflow repository: definitions, run creation and transitions, history.
module;

#include <sqlite3.h>

module centurion.engine.store;

import std;
import centurion.engine.crypto;
import :detail;

namespace centurion::engine::store {

using namespace detail;
using namespace sqlite;

workflow_repository::workflow_repository(database& target, event_hook hook, definition_lookup_hook definition_hook) noexcept
    : _database(std::addressof(target)), _hook(std::move(hook)), _definition_lookup_hook(std::move(definition_hook)) {
}

auto workflow_repository::insert_definition(const workflow_definition& definition) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot insert a workflow definition into a closed database"));
  }
  auto version = sqlite_integer(definition.version_, "workflow definition version");
  if (!version) {
    return std::unexpected(std::move(version.error()));
  }

  auto*     connection = _database->native_handle();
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

  auto* value = insert.get();
  if (auto bound = bind_text(connection, value, 1, definition.id_, "bind workflow definition id"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 2, definition.name_, "bind workflow definition name"); !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(value, 3, *version) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow definition version"));
  }
  if (auto bound = bind_text(connection, value, 4, definition.source_, "bind workflow definition source"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 5, definition.source_sha256_, "bind workflow definition hash"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 6, definition.lua_version_, "bind workflow definition Lua version"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 7, definition.engine_version_, "bind workflow definition engine version");
      !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 8, definition.capabilities_json_, "bind workflow definition capabilities");
      !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 9, definition.default_policy_json_, "bind workflow definition default policy");
      !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 10, origin_name(definition.origin_), "bind workflow definition origin"); !bound) {
    return bound;
  }
  if (auto bound =
          bind_optional_text(connection, value, 11, definition.created_by_session_id_, "bind workflow definition author session");
      !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(value, 12, to_milliseconds(definition.created_at_)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow definition timestamp"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert workflow definition"));
  }
  return insert_definition_modules(connection, definition);
}

auto workflow_repository::definition_manifest(std::string_view definition_id) const
    -> std::expected<std::optional<std::string>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a bundle's manifest from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT manifest.manifest_json
FROM workflow_bundles AS bundle
INNER JOIN workflow_bundle_manifests AS manifest ON manifest.bundle_id = bundle.id
WHERE bundle.definition_id = ?1
ORDER BY bundle.installed_at, bundle.id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, definition_id, "bind definition id for its manifest"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto const step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<std::string>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read a bundle's manifest"));
  }
  return optional_text(query.get(), 0);
}

auto workflow_repository::started_before_manifests(std::string_view run_id) const -> std::expected<bool, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a run's lineage from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
WITH RECURSIVE lineage (id) AS (
  VALUES (?1)
  UNION
  SELECT source.id
  FROM lineage
  INNER JOIN workflow_runs AS run ON run.id = lineage.id
  INNER JOIN workflow_runs AS source
    ON source.id IN (run.parent_run_id, run.started_by_run_id, run.continued_from_run_id)
)
SELECT EXISTS (SELECT 1 FROM lineage INNER JOIN workflow_runs_before_manifests AS earlier ON earlier.run_id = lineage.id)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind run id for its lineage"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read a run's lineage"));
  }
  return sqlite3_column_int(query.get(), 0) != 0;
}

auto workflow_repository::definition(std::string_view id) const -> std::expected<std::optional<workflow_definition>, error> {
  definition_lookup_hook lookup_hook;
  {
    std::scoped_lock lock(_hook_mutex);
    lookup_hook = _definition_lookup_hook;
  }
  if (lookup_hook) {
    lookup_hook();
  }
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a workflow definition from a closed database"));
  }
  auto*     connection = _database->native_handle();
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
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind workflow definition lookup id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto result = sqlite3_step(query.get());
  if (result == SQLITE_DONE) {
    return std::optional<workflow_definition>{};
  }
  if (result != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read workflow definition"));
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

auto workflow_repository::definitions_page(std::optional<std::string_view> after_id, std::size_t limit) const
    -> std::expected<std::vector<workflow_definition_summary>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot list workflow definitions from a closed database"));
  }
  if (limit == 0U || limit > 101U) {
    return std::unexpected(error(error_code::invalid_data, "workflow definition page limit is invalid"));
  }
  auto sql_limit = sqlite_integer(limit, "workflow definition page limit");
  if (!sql_limit) {
    return std::unexpected(std::move(sql_limit.error()));
  }

  auto*                      connection = _database->native_handle();
  std::optional<std::string> cursor_name;
  std::uint64_t              cursor_version{};
  std::optional<std::string> cursor_id;
  if (after_id) {
    statement boundary;
    if (auto prepared = boundary.prepare(connection, R"sql(
SELECT name, version, id
FROM workflow_definitions
WHERE id = ?1
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, boundary.get(), 1, *after_id, "bind workflow definition page cursor"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    const auto result = sqlite3_step(boundary.get());
    if (result == SQLITE_DONE) {
      return std::unexpected(error(error_code::invalid_data, "workflow definition page cursor is invalid"));
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read workflow definition page cursor"));
    }
    auto name = required_text(boundary.get(), 0, "workflow_definitions.name");
    auto id   = required_text(boundary.get(), 2, "workflow_definitions.id");
    if (!name || !id) {
      return std::unexpected(error(error_code::sqlite, "workflow definition page cursor row is malformed"));
    }
    cursor_name    = std::move(*name);
    cursor_version = static_cast<std::uint64_t>(sqlite3_column_int64(boundary.get(), 1));
    cursor_id      = std::move(*id);
  }

  statement  query;
  const auto sql = after_id ? R"sql(
SELECT id, name, version, source_sha256, lua_version, engine_version, origin, created_at
FROM workflow_definitions
WHERE name > ?1
   OR (name = ?1 AND version > ?2)
   OR (name = ?1 AND version = ?2 AND id > ?3)
ORDER BY name ASC, version ASC, id ASC
LIMIT ?4
)sql"
                            : R"sql(
SELECT id, name, version, source_sha256, lua_version, engine_version, origin, created_at
FROM workflow_definitions
ORDER BY name ASC, version ASC, id ASC
LIMIT ?1
)sql";
  if (auto prepared = query.prepare(connection, sql); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (after_id) {
    auto cursor_version_value = sqlite_integer(cursor_version, "workflow definition page cursor version");
    if (!cursor_version_value) {
      return std::unexpected(std::move(cursor_version_value.error()));
    }
    if (auto bound = bind_text(connection, query.get(), 1, *cursor_name, "bind workflow definition cursor name"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(query.get(), 2, *cursor_version_value) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind workflow definition cursor version"));
    }
    if (auto bound = bind_text(connection, query.get(), 3, *cursor_id, "bind workflow definition cursor id"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(query.get(), 4, *sql_limit) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind workflow definition page limit"));
    }
  } else if (sqlite3_bind_int64(query.get(), 1, *sql_limit) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow definition page limit"));
  }

  std::vector<workflow_definition_summary> records;
  records.reserve(limit);
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      return records;
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "list workflow definitions"));
    }
    auto record = read_definition_summary_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    records.push_back(std::move(*record));
  }
}

auto workflow_repository::_notify(std::string_view run_id, std::uint64_t sequence) const -> void {
  event_hook snap;
  {
    std::scoped_lock lock(_hook_mutex);
    snap = _hook;
  }
  if (snap) {
    snap(run_id, sequence);
  }
}

namespace {

// The question of a held start, its event, the run's wait and its hold, in the transaction that creates the run.
auto insert_start_hold(sqlite3* connection, const new_workflow_run& run, const new_start_hold& hold)
    -> std::expected<void, error> {
  auto const question = interaction{.id_                       = hold.interaction_id_,
                                    .run_id_                   = run.id_,
                                    .command_key_              = std::string{held_start_command_key},
                                    .activity_id_              = std::nullopt,
                                    .requester_ref_            = std::nullopt,
                                    .interaction_version_      = 1U,
                                    .type_                     = interaction_type::approval,
                                    .status_                   = interaction_status::pending,
                                    .prompt_                   = hold.prompt_,
                                    .options_json_             = std::nullopt,
                                    .spec_json_                = hold.spec_json_,
                                    .spec_sha256_              = crypto::sha256_hex(hold.spec_json_),
                                    .response_json_            = std::nullopt,
                                    .response_sha256_          = std::nullopt,
                                    .requested_event_sequence_ = 2U,
                                    .terminal_event_sequence_  = std::nullopt,
                                    .requested_at_             = run.created_at_,
                                    .resolved_at_              = std::nullopt,
                                    .expires_at_               = hold.expires_at_};
  if (auto valid = validate_interaction_spec(connection, question); !valid) {
    return valid;
  }
  if (auto inserted = insert_interaction(connection, question); !inserted) {
    return inserted;
  }
  statement held;
  if (auto prepared =
          held.prepare(connection, "INSERT INTO workflow_run_holds (run_id, interaction_id, state) VALUES (?1, ?2, 'held')");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, held.get(), 1, run.id_, "bind held run"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, held.get(), 2, hold.interaction_id_, "bind held question"); !bound) {
    return bound;
  }
  if (sqlite3_step(held.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert the hold of a start"));
  }
  if (auto event = append_interaction_event(connection, question, hold.event_id_, "interaction.requested", run.correlation_id_,
                                            run.created_at_, 2U);
      !event) {
    return event;
  }
  statement waiting;
  if (auto prepared = waiting.prepare(connection, "UPDATE workflow_runs SET status = 'waiting_user' WHERE id = ?1"); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, waiting.get(), 1, run.id_, "bind waiting held run"); !bound) {
    return bound;
  }
  if (sqlite3_step(waiting.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    return std::unexpected(constraint_error(connection, "hold a run's start"));
  }
  return {};
}

} // namespace

auto workflow_repository::start_hold_of(std::string_view run_id) const -> std::expected<std::optional<start_hold>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a run's hold from a closed database"));
  }
  return read_start_hold(_database->native_handle(), run_id);
}

auto workflow_repository::bundle_starter_of(std::string_view run_id) const
    -> std::expected<std::optional<bundle_starter>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a run's starter from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT admission.principal, bundle.bundle_name, bundle.bundle_version
FROM bundle_run_admissions AS admission
INNER JOIN workflow_bundles AS bundle ON bundle.id = admission.bundle_id
WHERE admission.run_id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind run id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto const step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<bundle_starter>{};
  }
  auto principal =
      step == SQLITE_ROW
          ? required_text(query.get(), 0, "bundle_run_admissions.principal")
          : std::expected<std::string, error>{std::unexpected(sqlite_error(connection, "read a run's bundle starter"))};
  auto name = principal ? required_text(query.get(), 1, "workflow_bundles.bundle_name") : principal;
  if (!principal || !name) {
    return std::unexpected(!principal ? std::move(principal.error()) : std::move(name.error()));
  }
  return bundle_starter{.principal_      = std::move(*principal),
                        .bundle_name_    = std::move(*name),
                        .bundle_version_ = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 2))};
}

auto workflow_repository::create_run(const new_workflow_run& request, std::optional<request_identity> idempotency,
                                     started_payload_factory             payload_factory,
                                     std::optional<request_failure>      deterministic_failure,
                                     std::optional<new_bundle_admission> bundle_admission, std::optional<new_start_hold> hold)
    -> std::expected<workflow_run, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot create a workflow run in a closed database"));
  }
  // A bundle admission is meaningless without the request row it is fenced to
  // and the principal that row records, so refuse the combination before any
  // write rather than committing a run whose admission could not be recorded.
  if (bundle_admission && !idempotency) {
    return std::unexpected(error(error_code::invalid_data, "a bundle admission requires a request identity"));
  }
  if (bundle_admission && bundle_admission->principal_ != idempotency->scope_) {
    return std::unexpected(error(error_code::invalid_data, "a bundle admission must name its request scope"));
  }
  if (idempotency && !valid_request_identity(*idempotency)) {
    return std::unexpected(error(error_code::invalid_data, "request identity is incomplete or malformed"));
  }
  if (deterministic_failure && !idempotency) {
    return std::unexpected(error(error_code::invalid_data, "a recorded refusal requires a request identity"));
  }
  if (!request.slots_.empty() && (request.parent_run_id_ || request.continued_from_run_id_)) {
    return std::unexpected(error(error_code::invalid_data, "a descendant run holds its lineage's copies of slots"));
  }
  if (hold && (request.parent_run_id_ || request.continued_from_run_id_)) {
    return std::unexpected(error(error_code::invalid_data, "only a root run's start can be held"));
  }
  auto history_generation = sqlite_integer(request.history_generation_, "workflow history generation");
  if (!history_generation) {
    return std::unexpected(std::move(history_generation.error()));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin workflow run creation"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  std::string_view const operation = bundle_admission ? "bundle.start" : "run.start";

  // Records a deterministic refusal under the request identity, so a retry
  // replays the same failure, and commits it.
  auto const refuse = [&](std::string_view code, std::string_view message) -> std::expected<workflow_run, error> {
    if (auto recorded = record_failed_request(connection, *idempotency, operation, code, message, request.created_at_);
        !recorded) {
      return std::unexpected(std::move(recorded.error()));
    }
    if (auto committed = transaction.commit("commit request refusal"); !committed) {
      return std::unexpected(std::move(committed.error()));
    }
    return std::unexpected(error(error_code::invalid_state, std::format("{}\n{}", code, message)));
  };

  if (idempotency) {
    auto existing = find_request(connection, *idempotency);
    if (!existing) {
      return std::unexpected(std::move(existing.error()));
    }
    if (*existing) {
      auto const& recorded = **existing;
      if (recorded.operation_ != operation || recorded.operation_digest_ != idempotency->operation_digest_) {
        return std::unexpected(error(error_code::conflict, "request key was already used for a different operation"));
      }
      if (recorded.status_ == "failed") {
        if (!recorded.error_code_ || !recorded.error_message_) {
          return std::unexpected(error(error_code::sqlite, "recorded request refusal is malformed"));
        }
        if (auto committed = transaction.commit("commit request refusal replay"); !committed) {
          return std::unexpected(std::move(committed.error()));
        }
        return std::unexpected(
            error(error_code::invalid_state, std::format("{}\n{}", *recorded.error_code_, *recorded.error_message_)));
      }
      if (recorded.status_ != "completed" || !recorded.outcome_ref_) {
        return std::unexpected(error(error_code::invalid_state, "recorded request outcome is not replayable"));
      }
      auto replayed = initial_run_projection(connection, *recorded.outcome_ref_);
      if (!replayed) {
        return std::unexpected(std::move(replayed.error()));
      }
      if (!*replayed) {
        return std::unexpected(error(error_code::sqlite, "recorded request references a missing workflow run"));
      }
      auto result = std::move(**replayed);
      if (auto committed = transaction.commit("commit request replay"); !committed) {
        return std::unexpected(std::move(committed.error()));
      }
      return result;
    }
    if (deterministic_failure) {
      return refuse(deterministic_failure->error_code_, deterministic_failure->error_message_);
    }
  }

  std::string started_payload = request.started_payload_json_;
  if (idempotency && payload_factory) {
    if (request.definition_id_.empty()) {
      return refuse("invalid_argument", "workflow_definition_id is required");
    }
    auto stored_definition = definition(request.definition_id_);
    if (!stored_definition) {
      return std::unexpected(std::move(stored_definition.error()));
    }
    if (!*stored_definition) {
      return refuse("not_found", "workflow definition does not exist");
    }
    auto payload = payload_factory(**stored_definition);
    if (!payload) {
      return std::unexpected(std::move(payload.error()));
    }
    started_payload = std::move(*payload);
  }

  if (request.parent_run_id_ && request.continued_from_run_id_) {
    return std::unexpected(error(error_code::invalid_data, "a workflow run cannot be both a child and a continuation"));
  }
  if (request.parent_command_key_.has_value() != request.parent_run_id_.has_value()) {
    return std::unexpected(
        error(error_code::invalid_data, "a child workflow run and its parent command key are required together"));
  }

  std::string root_run_id = request.id_;
  auto const& lineage_id  = request.parent_run_id_ ? request.parent_run_id_ : request.continued_from_run_id_;
  if (lineage_id) {
    auto lineage = run(*lineage_id);
    if (!lineage) {
      return std::unexpected(std::move(lineage.error()));
    }
    if (!*lineage) {
      return std::unexpected(error(error_code::not_found, std::format("lineage workflow run {} does not exist", *lineage_id)));
    }
    root_run_id = (**lineage).root_run_id_;
    if (request.root_run_id_ && *request.root_run_id_ != root_run_id) {
      return std::unexpected(error(error_code::invalid_data, "workflow run root does not match its lineage"));
    }
    if (request.continued_from_run_id_ && request.history_generation_ != (**lineage).history_generation_ + 1) {
      return std::unexpected(error(error_code::invalid_data, "continued workflow run has the wrong history generation"));
    }
  } else if (request.root_run_id_ && *request.root_run_id_ != request.id_) {
    return std::unexpected(error(error_code::invalid_data, "a root workflow run must identify itself as its root"));
  }

  std::string      inherited_policy_snapshot;
  std::string      inherited_budget_snapshot;
  std::string_view policy_snapshot = request.policy_snapshot_json_;
  std::string_view budget_snapshot = request.budget_snapshot_json_;
  if (root_run_id != request.id_) {
    auto root = run(root_run_id);
    if (!root) {
      return std::unexpected(std::move(root.error()));
    }
    if (!*root) {
      return std::unexpected(error(error_code::sqlite, "lineage root workflow run does not exist"));
    }
    auto const omitted =
        (policy_snapshot.empty() && budget_snapshot.empty()) || (policy_snapshot == "{}" && budget_snapshot == "{}");
    if (!omitted && (policy_snapshot != (**root).policy_snapshot_json_ || budget_snapshot != (**root).budget_snapshot_json_)) {
      return std::unexpected(error(error_code::invalid_data, "descendant workflow run policy and budget must match its root"));
    }
    inherited_policy_snapshot = (**root).policy_snapshot_json_;
    inherited_budget_snapshot = (**root).budget_snapshot_json_;
    policy_snapshot           = inherited_policy_snapshot;
    budget_snapshot           = inherited_budget_snapshot;
  } else if (((policy_snapshot.empty() && budget_snapshot.empty()) || (policy_snapshot == "{}" && budget_snapshot == "{}"))) {
    auto const defaults = bounded_default_admission_snapshots();
    policy_snapshot     = defaults.first;
    budget_snapshot     = defaults.second;
  }

  // A root run holds what it was started with; a child or a continuation holds at most its lineage's
  // grants, and by default exactly them.
  auto grants = std::vector<capability_grant>{};
  if (lineage_id) {
    auto inherited = read_grants(connection, "run_capability_grants", "run_id", *lineage_id);
    if (!inherited) {
      return std::unexpected(std::move(inherited.error()));
    }
    grants = std::move(*inherited);
    if (request.grants_) {
      for (auto const& grant : *request.grants_) {
        if (!std::ranges::contains(grants, grant)) {
          return std::unexpected(
              error(error_code::invalid_data, std::format("a descendant run can't hold a grant of {} its lineage doesn't hold, "
                                                          "or hold it with other limits",
                                                          grant.capability_)));
        }
      }
      grants = *request.grants_;
    }
  } else if (request.grants_) {
    grants = *request.grants_;
  }
  auto sorted = sorted_grants(std::move(grants));
  if (!sorted) {
    return std::unexpected(std::move(sorted.error()));
  }

  // A root run's effect settings are its own; a descendant's are its lineage's.
  auto effects = request.effects_.value_or(effect_settings{});
  if (lineage_id) {
    auto inherited = read_effect_settings_row(connection, *lineage_id);
    if (!inherited) {
      return std::unexpected(std::move(inherited.error()));
    }
    auto const lineage = inherited->value_or(effect_settings{});
    if (request.effects_ && *request.effects_ != lineage) {
      return std::unexpected(error(error_code::invalid_data, "a descendant run holds its lineage's effect settings"));
    }
    effects = lineage;
  }
  if (auto valid = valid_effect_settings(effects); !valid) {
    return std::unexpected(std::move(valid.error()));
  }

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO workflow_runs (
    id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
    history_generation, parent_command_key, status, input_json,
    policy_snapshot_json, budget_snapshot_json, auto_resume, created_at, updated_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, 'pending', ?8, ?9, ?10, ?11, ?12, ?12)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  auto* value = insert.get();
  for (auto const& [index, text, context] : std::array{
           std::tuple{1, std::string_view{request.id_}, std::string_view{"bind workflow run id"}},
           std::tuple{2, std::string_view{request.definition_id_}, std::string_view{"bind workflow run definition id"}},
           std::tuple{4, std::string_view{root_run_id}, std::string_view{"bind workflow root run id"}},
           std::tuple{8, std::string_view{request.input_json_}, std::string_view{"bind workflow run input"}},
           std::tuple{9, policy_snapshot, std::string_view{"bind workflow run policy"}},
           std::tuple{10, budget_snapshot, std::string_view{"bind workflow run budget"}},
       }) {
    if (auto bound = bind_text(connection, value, index, text, context); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (auto bound = bind_optional_text(connection, value, 3, request.parent_run_id_, "bind workflow parent run id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, value, 5, request.continued_from_run_id_, "bind continued workflow run id");
      !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, value, 7, request.parent_command_key_, "bind parent command key"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(value, 6, *history_generation) != SQLITE_OK ||
      sqlite3_bind_int(value, 11, request.auto_resume_ ? 1 : 0) != SQLITE_OK ||
      sqlite3_bind_int64(value, 12, to_milliseconds(request.created_at_)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow run creation values"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert workflow run"));
  }
  if (auto granted = insert_grants(connection, "run_capability_grants", "run_id", request.id_, *sorted); !granted) {
    return std::unexpected(std::move(granted.error()));
  }
  if (lineage_id) {
    if (auto copied = copy_run_slots(connection, *lineage_id, request.id_); !copied) {
      return std::unexpected(std::move(copied.error()));
    }
  }
  if (auto stored = insert_run_slots(connection, request.id_, request.slots_, request.created_at_); !stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (auto stored = insert_effect_settings(connection, request.id_, effects); !stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (root_run_id == request.id_) {
    if (auto budget = insert_run_resource_budget(connection, request.id_, policy_snapshot, budget_snapshot); !budget) {
      return std::unexpected(std::move(budget.error()));
    }
  }

  auto initial_event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.id_,
      .sequence_           = 1,
      .event_type_         = "workflow.started",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = std::move(started_payload),
      .created_at_         = request.created_at_,
  };
  if (auto event_result = insert_event(connection, initial_event); !event_result) {
    return std::unexpected(std::move(event_result.error()));
  }
  if (idempotency) {
    auto request_row = record_completed_request(connection, *idempotency, operation, request.id_, request.created_at_);
    if (!request_row) {
      return std::unexpected(std::move(request_row.error()));
    }
    if (bundle_admission) {
      // The admission is fenced to the request row just written: its schema
      // trigger re-derives the principal from that row's scope, so an
      // admission can never claim an identity its request was not made
      // under. The owner row is what run control authorizes against:
      // a bundle owner carries no lineage ref.
      statement admission;
      if (auto prepared = admission.prepare(connection, R"sql(
INSERT INTO bundle_run_admissions (run_id, bundle_id, principal, engine_request_id, admitted_at)
VALUES (?1, ?2, ?3, ?4, ?5)
)sql");
          !prepared) {
        return std::unexpected(std::move(prepared.error()));
      }
      statement owner;
      if (auto prepared = owner.prepare(connection, R"sql(
INSERT INTO run_owners (run_id, principal, lineage_kind, lineage_ref, created_at)
VALUES (?1, ?2, 'bundle', NULL, ?3)
)sql");
          !prepared) {
        return std::unexpected(std::move(prepared.error()));
      }
      for (auto const& [target, index, text] : std::array{
               std::tuple{admission.get(), 1, std::string_view{request.id_}},
               std::tuple{admission.get(), 2, std::string_view{bundle_admission->bundle_id_}},
               std::tuple{admission.get(), 3, std::string_view{bundle_admission->principal_}},
               std::tuple{owner.get(), 1, std::string_view{request.id_}},
               std::tuple{owner.get(), 2, std::string_view{bundle_admission->principal_}},
           }) {
        if (auto bound = bind_text(connection, target, index, text, "bind bundle admission"); !bound) {
          return std::unexpected(std::move(bound.error()));
        }
      }
      if (sqlite3_bind_int64(admission.get(), 4, *request_row) != SQLITE_OK ||
          sqlite3_bind_int64(admission.get(), 5, to_milliseconds(request.created_at_)) != SQLITE_OK ||
          sqlite3_step(admission.get()) != SQLITE_DONE) {
        return std::unexpected(constraint_error(connection, "insert bundle run admission"));
      }
      if (sqlite3_bind_int64(owner.get(), 3, to_milliseconds(request.created_at_)) != SQLITE_OK ||
          sqlite3_step(owner.get()) != SQLITE_DONE) {
        return std::unexpected(constraint_error(connection, "insert bundle run owner"));
      }
    }
  }
  if (hold) {
    if (auto held = insert_start_hold(connection, request, *hold); !held) {
      return std::unexpected(std::move(held.error()));
    }
  }
  auto created = run(request.id_);
  if (!created) {
    return std::unexpected(std::move(created.error()));
  }
  if (!*created) {
    return std::unexpected(error(error_code::sqlite, "created workflow run cannot be read back"));
  }
  auto       result = std::move(**created);
  bool const nested = transaction.nested();
  if (auto committed = transaction.commit("commit workflow run creation"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  // Inside a caller's transaction nothing is durable yet, so the hook is not
  // called; the caller signals after its own commit.
  if (!nested) {
    // Load a snapshot of the hook under the mutex so that clear_event_hook()
    // on another thread cannot race with this read. The invocation happens
    // outside the mutex to keep it non-blocking for the caller.
    event_hook snap;
    {
      std::scoped_lock lock(_hook_mutex);
      snap = _hook;
    }
    if (snap) {
      snap(request.id_, result.last_event_sequence_);
    }
  }
  return result;
}

auto workflow_repository::reconcile_builtin(const workflow_definition& definition)
    -> std::expected<builtin_reconciliation, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot reconcile a built-in in a closed database"));
  }
  writer_transaction transaction(_database->native_handle());
  if (auto begun = transaction.begin("begin built-in reconciliation"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto stored = this->definition(definition.id_);
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  auto outcome = builtin_reconciliation::unchanged;
  if (!*stored) {
    if (auto inserted = insert_definition(definition); !inserted) {
      return std::unexpected(std::move(inserted.error()));
    }
    outcome = builtin_reconciliation::inserted;
  } else if (!same_definition_content(**stored, definition)) {
    return std::unexpected(
        error(error_code::conflict, std::format("built-in definition {} ({} v{}) differs from the stored, frozen one",
                                                definition.id_, definition.name_, definition.version_)));
  }
  if (auto committed = transaction.commit("commit built-in reconciliation"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return outcome;
}

auto workflow_repository::transition_run(const run_transition& request) -> std::expected<workflow_run, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot transition a workflow run in a closed database"));
  }
  if (!transition_allowed(request.expected_status_, request.target_status_)) {
    return std::unexpected(error(error_code::invalid_state,
                                 std::format("workflow run cannot transition from {} to {}",
                                             status_name(request.expected_status_), status_name(request.target_status_))));
  }
  if (request.target_status_ == run_status::completed && !request.result_json_) {
    return std::unexpected(error(error_code::invalid_data, "a completed workflow run requires result JSON"));
  }
  if ((request.target_status_ == run_status::failed || request.target_status_ == run_status::nondeterministic) &&
      !request.error_json_) {
    return std::unexpected(error(error_code::invalid_data, "a failed workflow run requires error JSON"));
  }
  if (request.target_status_ != run_status::completed && request.result_json_) {
    return std::unexpected(error(error_code::invalid_data, "only a completed workflow run can store result JSON"));
  }
  if (request.target_status_ == run_status::completed && request.error_json_) {
    return std::unexpected(error(error_code::invalid_data, "a completed workflow run cannot store error JSON"));
  }
  if (!is_terminal(request.target_status_) && request.target_status_ != run_status::suspended && request.error_json_) {
    return std::unexpected(error(error_code::invalid_data, "only a suspended or terminal workflow run can store error JSON"));
  }
  auto expected_sequence = sqlite_integer(request.expected_sequence_, "expected workflow event sequence");
  if (!expected_sequence) {
    return std::unexpected(std::move(expected_sequence.error()));
  }

  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin workflow run transition"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = run(request.run_id_);
  if (!current) {
    rollback(connection);
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, std::format("workflow run {} does not exist", request.run_id_)));
  }
  const auto replaces_pause_with_cancel = (**current).control_intent_ == run_control_intent::pause &&
                                          request.expected_status_ == run_status::paused &&
                                          request.target_status_ == run_status::cancelled;
  if ((**current).control_intent_ && !replaces_pause_with_cancel) {
    rollback(connection);
    return std::unexpected(error(error_code::invalid_state, "workflow control intent prevents ordinary transition"));
  }
  if ((**current).status_ != request.expected_status_ || (**current).last_event_sequence_ != request.expected_sequence_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run state or event sequence changed"));
  }

  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = ?1,
    result_json = ?2,
    error_json = ?3,
    control_intent = CASE WHEN ?1 = 'paused' THEN 'pause' WHEN ?1 = 'cancelled' THEN 'cancel' ELSE control_intent END,
    control_generation = control_generation + CASE WHEN ?1 IN ('paused', 'cancelled') THEN 1 ELSE 0 END,
    control_origin_run_id = CASE WHEN ?1 IN ('paused', 'cancelled') THEN id ELSE control_origin_run_id END,
    control_requested_at = CASE WHEN ?1 IN ('paused', 'cancelled') THEN ?4 ELSE control_requested_at END,
    cancellation_generation = cancellation_generation + CASE WHEN ?1 = 'cancelled' THEN 1 ELSE 0 END,
    resume_count = resume_count + CASE WHEN ?6 = 'suspended' AND ?1 = 'runnable' THEN 1 ELSE 0 END,
    replay_count = replay_count + ?8,
    started_at = CASE WHEN ?1 = 'running' THEN COALESCE(started_at, ?4) ELSE started_at END,
    suspended_at = CASE WHEN ?1 = 'suspended' THEN ?4 ELSE suspended_at END,
    completed_at = CASE WHEN ?1 IN ('completed', 'failed', 'cancelled', 'nondeterministic') THEN ?4 ELSE completed_at END,
    updated_at = ?4,
    evaluation_owner = CASE WHEN ?1 = 'running' THEN ?9 ELSE evaluation_owner END,
    evaluation_lease_expires_at = CASE WHEN ?1 = 'running' THEN ?10 ELSE evaluation_lease_expires_at END
WHERE id = ?5 AND status = ?6 AND last_event_sequence = ?7
  AND (control_intent IS NULL OR (?6 = 'paused' AND control_intent = 'pause' AND ?1 = 'cancelled'))
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  auto* value = update.get();
  if (auto bound = bind_text(connection, value, 1, status_name(request.target_status_), "bind target workflow status"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, value, 2, request.result_json_, "bind workflow result"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, value, 3, request.error_json_, "bind workflow error"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(value, 4, to_milliseconds(request.created_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind workflow transition timestamp"));
  }
  if (auto bound = bind_text(connection, value, 5, request.run_id_, "bind transitioned workflow run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, value, 6, status_name(request.expected_status_), "bind expected workflow status");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  const auto lease_bound =
      request.evaluation_lease_
          ? sqlite3_bind_text(value, 9, request.evaluation_lease_->owner_.c_str(),
                              static_cast<int>(request.evaluation_lease_->owner_.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
                sqlite3_bind_int64(value, 10, to_milliseconds(request.evaluation_lease_->expires_at_)) == SQLITE_OK
          : sqlite3_bind_null(value, 9) == SQLITE_OK && sqlite3_bind_null(value, 10) == SQLITE_OK;
  if (!lease_bound || sqlite3_bind_int64(value, 7, *expected_sequence) != SQLITE_OK ||
      sqlite3_bind_int(value, 8, request.record_replay_ ? 1 : 0) != SQLITE_OK || sqlite3_step(value) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "update workflow run projection");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run state or event sequence changed"));
  }

  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.run_id_,
      .sequence_           = request.expected_sequence_ + 1,
      .event_type_         = request.event_type_,
      .command_key_        = request.command_key_,
      .activity_id_        = request.activity_id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = request.causation_event_id_,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.payload_json_,
      .created_at_         = request.created_at_,
  };
  if (auto event_result = insert_event(connection, event); !event_result) {
    auto failure = std::move(event_result.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit workflow run transition"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  {
    event_hook snap;
    {
      std::scoped_lock lock(_hook_mutex);
      snap = _hook;
    }
    if (snap) {
      snap(request.run_id_, request.expected_sequence_ + 1U);
    }
  }

  auto updated = run(request.run_id_);
  if (!updated) {
    return std::unexpected(std::move(updated.error()));
  }
  if (!*updated) {
    return std::unexpected(error(error_code::sqlite, "transitioned workflow run cannot be read back"));
  }
  return std::move(**updated);
}

auto workflow_repository::append_run_event(const run_event_append& request) -> std::expected<workflow_run, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot append a workflow event in a closed database"));
  }
  if (is_terminal(request.expected_status_)) {
    return std::unexpected(error(error_code::invalid_state, "a terminal workflow run cannot be appended to"));
  }
  if (request.event_type_.empty()) {
    return std::unexpected(error(error_code::invalid_data, "an appended workflow event requires an event type"));
  }
  auto expected_sequence = sqlite_integer(request.expected_sequence_, "expected workflow event sequence");
  if (!expected_sequence) {
    return std::unexpected(std::move(expected_sequence.error()));
  }

  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin workflow event append"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = run(request.run_id_);
  if (!current) {
    rollback(connection);
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, std::format("workflow run {} does not exist", request.run_id_)));
  }
  // Refused rather than merged: a run whose control intent is set is mid-way through a pause or a
  // cancel, and an append that slipped past it would record a decision against a run that is about
  // to stop meaning it. `transition_run` refuses on the same grounds.
  if ((**current).control_intent_) {
    rollback(connection);
    return std::unexpected(error(error_code::invalid_state, "workflow control intent prevents appending an event"));
  }
  if ((**current).status_ != request.expected_status_ || (**current).last_event_sequence_ != request.expected_sequence_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run state or event sequence changed"));
  }

  // No projection UPDATE: `workflow_events_advance_run_sequence` moves `last_event_sequence` as part
  // of the insert, and `workflow_events_require_next_sequence` refuses the insert outright if this
  // caller's sequence is not the next one. The optimistic check above is therefore belt *and*
  // braces, and the braces are the schema's.
  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.run_id_,
      .sequence_           = request.expected_sequence_ + 1,
      .event_type_         = request.event_type_,
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.payload_json_,
      .created_at_         = request.created_at_,
  };
  if (auto event_result = insert_event(connection, event); !event_result) {
    auto failure = std::move(event_result.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit workflow event append"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  {
    event_hook snap;
    {
      std::scoped_lock lock(_hook_mutex);
      snap = _hook;
    }
    if (snap) {
      snap(request.run_id_, request.expected_sequence_ + 1U);
    }
  }

  auto updated = run(request.run_id_);
  if (!updated) {
    return std::unexpected(std::move(updated.error()));
  }
  if (!*updated) {
    return std::unexpected(error(error_code::sqlite, "appended workflow run cannot be read back"));
  }
  return std::move(**updated);
}

auto workflow_repository::grants(std::string_view run_id) const -> std::expected<std::vector<capability_grant>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read grants from a closed database"));
  }
  return read_grants(_database->native_handle(), "run_capability_grants", "run_id", run_id);
}

auto workflow_repository::run_slots(std::string_view run_id) const -> std::expected<std::vector<run_slot>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read slots from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT s.name, m.source, s.surface, s.source_sha256
FROM workflow_run_slots s
LEFT JOIN lua_module_sources m ON m.source_sha256 = s.source_sha256
WHERE s.run_id = ?1
ORDER BY s.name
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind run id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto found = std::vector<run_slot>{};
  while (true) {
    auto const step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return found;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read a run's slots"));
    }
    auto const source = optional_text(query.get(), 1);
    if (!source || crypto::sha256_hex(*source) != optional_text(query.get(), 3).value_or(std::string{})) {
      return std::unexpected(error(error_code::conflict, "a run's copy of a slot's code is missing or changed"));
    }
    found.push_back(run_slot{.name_    = optional_text(query.get(), 0).value_or(std::string{}),
                             .source_  = *source,
                             .surface_ = optional_text(query.get(), 2).value_or(std::string{})});
  }
}

auto workflow_repository::bundle_activities(std::string_view run_id) const -> std::expected<std::vector<bundle_activity>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a bundle's activities from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT json_extract(e.value, '$.name'), json_extract(e.value, '$.module'), json_extract(e.value, '$.surface')
FROM workflow_runs r
INNER JOIN workflow_bundles b ON b.definition_id = r.definition_id
INNER JOIN workflow_bundle_manifests m ON m.bundle_id = b.id
INNER JOIN json_each(m.manifest_json, '$.activities') e
WHERE r.id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind run id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto found = std::vector<bundle_activity>{};
  while (true) {
    auto const step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return found;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read the activities of a run's bundle"));
    }
    found.push_back(bundle_activity{.name_    = optional_text(query.get(), 0).value_or(std::string{}),
                                    .module_  = optional_text(query.get(), 1).value_or(std::string{}),
                                    .surface_ = optional_text(query.get(), 2).value_or(std::string{})});
  }
}

auto workflow_repository::usable_slots(std::string_view run_id) const -> std::expected<std::vector<usable_slot>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read slots from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  // The run's own manifest is the one of the bundle that installed its definition.
  if (auto prepared = query.prepare(connection, R"sql(
SELECT s.name, l.source, s.surface, json_extract(e.value, '$.input'), json_extract(e.value, '$.output'),
       s.source_sha256
FROM workflow_run_slots s
LEFT JOIN lua_module_sources l ON l.source_sha256 = s.source_sha256
INNER JOIN workflow_runs r ON r.id = s.run_id
INNER JOIN workflow_bundles b ON b.definition_id = r.definition_id
INNER JOIN workflow_bundle_manifests m ON m.bundle_id = b.id
INNER JOIN json_each(m.manifest_json, '$.slots') e ON json_extract(e.value, '$.name') = s.name
WHERE s.run_id = ?1
GROUP BY s.name
ORDER BY s.name
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind run id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto found = std::vector<usable_slot>{};
  while (true) {
    auto const step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return found;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read the slots a run can call"));
    }
    auto const source = optional_text(query.get(), 1);
    auto const fault  = !source || crypto::sha256_hex(*source) != optional_text(query.get(), 5).value_or(std::string{});
    found.push_back(usable_slot{.code_ = run_slot{.name_    = optional_text(query.get(), 0).value_or(std::string{}),
                                                  .source_  = source.value_or(std::string{}),
                                                  .surface_ = optional_text(query.get(), 2).value_or(std::string{})},
                                .input_contract_json_  = optional_text(query.get(), 3).value_or(std::string{}),
                                .output_contract_json_ = optional_text(query.get(), 4).value_or(std::string{}),
                                .fault_                = fault});
  }
}

auto workflow_repository::started_by(std::string_view run_id) const -> std::expected<std::optional<std::string>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a run's starter from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT started_by_run_id FROM workflow_runs WHERE id = ?1"); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind run id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto const step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<std::string>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read a run's starter"));
  }
  return optional_text(query.get(), 0);
}

auto workflow_repository::run(std::string_view id) const -> std::expected<std::optional<workflow_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a workflow run from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       last_event_sequence, started_at, suspended_at,
       completed_at, created_at, updated_at, evaluation_owner, evaluation_lease_expires_at
FROM workflow_runs
WHERE id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind workflow run lookup id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto result = sqlite3_step(query.get());
  if (result == SQLITE_DONE) {
    return std::optional<workflow_run>{};
  }
  if (result != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read workflow run"));
  }
  auto record = read_run_row(query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<workflow_run>{std::move(*record)};
}

auto workflow_repository::non_terminal_runs() const -> std::expected<std::vector<workflow_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot scan workflow runs in a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       last_event_sequence, started_at, suspended_at,
       completed_at, created_at, updated_at, evaluation_owner, evaluation_lease_expires_at
FROM workflow_runs
WHERE status NOT IN ('completed', 'failed', 'cancelled', 'nondeterministic')
ORDER BY created_at, id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  std::vector<workflow_run> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return result;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "scan non-terminal workflow runs"));
    }
    auto record = read_run_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    result.push_back(std::move(*record));
  }
}

auto workflow_repository::runs_page(std::optional<std::string_view> before_id, std::size_t limit) const
    -> std::expected<std::vector<workflow_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot page workflow runs in a closed database"));
  }
  if (limit == 0U || limit > 1000U) {
    return std::unexpected(error(error_code::invalid_data, "workflow run page limit must be from 1 through 1000"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       last_event_sequence, started_at, suspended_at,
       completed_at, created_at, updated_at, evaluation_owner, evaluation_lease_expires_at
FROM workflow_runs
WHERE ?1 IS NULL
   OR (created_at, id) < ((SELECT created_at FROM workflow_runs WHERE id = ?1), ?1)
ORDER BY created_at DESC, id DESC
LIMIT ?2
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  auto const cursor = before_id ? std::optional<std::string>{std::string{*before_id}} : std::nullopt;
  if (auto bound = bind_optional_text(connection, query.get(), 1, cursor, "bind run page cursor"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(query.get(), 2, static_cast<std::int64_t>(limit)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind run page limit"));
  }
  std::vector<workflow_run> result;
  while (true) {
    auto const step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return result;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "page workflow runs"));
    }
    auto record = read_run_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    result.push_back(std::move(*record));
  }
}

auto workflow_repository::owned_runs_page(std::string_view principal, run_filter const& filter,
                                          std::optional<std::string_view> before_id, std::size_t limit) const
    -> std::expected<std::vector<workflow_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot page workflow runs in a closed database"));
  }
  if (limit == 0U || limit > 1000U) {
    return std::unexpected(error(error_code::invalid_data, "workflow run page limit must be from 1 through 1000"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       last_event_sequence, started_at, suspended_at,
       completed_at, created_at, updated_at, evaluation_owner, evaluation_lease_expires_at
FROM workflow_runs
WHERE EXISTS (SELECT 1 FROM run_owners WHERE run_owners.run_id = workflow_runs.id AND run_owners.principal = ?3)
  AND (?4 = 0 OR status NOT IN ('completed', 'failed', 'cancelled', 'nondeterministic'))
  AND (?5 IS NULL OR status = ?5)
  AND (?1 IS NULL
   OR (created_at, id) < ((SELECT created_at FROM workflow_runs WHERE id = ?1), ?1))
ORDER BY created_at DESC, id DESC
LIMIT ?2
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  auto const cursor = before_id ? std::optional<std::string>{std::string{*before_id}} : std::nullopt;
  if (auto bound = bind_optional_text(connection, query.get(), 1, cursor, "bind run page cursor"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(query.get(), 2, static_cast<std::int64_t>(limit)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind run page limit"));
  }
  if (auto bound = bind_text(connection, query.get(), 3, principal, "bind run page principal"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int(query.get(), 4, filter.live_only_ ? 1 : 0) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind run page filter"));
  }
  auto const status = filter.status_ ? std::optional<std::string>{std::string{status_name(*filter.status_)}} : std::nullopt;
  if (auto bound = bind_optional_text(connection, query.get(), 5, status, "bind run page status"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<workflow_run> result;
  while (true) {
    auto const step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return result;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "page owned workflow runs"));
    }
    auto record = read_run_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    result.push_back(std::move(*record));
  }
}
auto workflow_repository::renew_evaluation_lease(std::string_view run_id, std::string_view owner, timestamp now,
                                                 timestamp expires_at) -> std::expected<bool, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot renew an evaluation lease in a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement renew;
  // One statement, so it commits on its own. An expired lease isn't renewed: once it has expired, another
  // process may already be taking the run back on what it read.
  if (auto prepared = renew.prepare(connection, R"sql(
UPDATE workflow_runs
SET evaluation_lease_expires_at = ?4
WHERE id = ?1 AND status = 'running' AND evaluation_owner = ?2 AND evaluation_lease_expires_at > ?3
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, renew.get(), 1, run_id, "bind renewed run id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, renew.get(), 2, owner, "bind evaluation lease owner"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(renew.get(), 3, to_milliseconds(now)) != SQLITE_OK ||
      sqlite3_bind_int64(renew.get(), 4, to_milliseconds(expires_at)) != SQLITE_OK || sqlite3_step(renew.get()) != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "renew evaluation lease"));
  }
  return sqlite3_changes(connection) == 1;
}

auto workflow_repository::expired_evaluations(timestamp now) const -> std::expected<std::vector<workflow_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot scan evaluation leases in a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       last_event_sequence, started_at, suspended_at,
       completed_at, created_at, updated_at, evaluation_owner, evaluation_lease_expires_at
FROM workflow_runs
WHERE status = 'running' AND control_intent IS NULL
  AND evaluation_lease_expires_at IS NOT NULL AND evaluation_lease_expires_at <= ?1
ORDER BY created_at, id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(query.get(), 1, to_milliseconds(now)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind evaluation lease time"));
  }
  std::vector<workflow_run> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return result;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "scan expired evaluation leases"));
    }
    auto record = read_run_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    result.push_back(std::move(*record));
  }
}

auto workflow_repository::next_evaluation_lease_expiry(timestamp now) const -> std::expected<std::optional<timestamp>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read evaluation leases in a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT min(evaluation_lease_expires_at) FROM workflow_runs
WHERE status = 'running' AND control_intent IS NULL AND evaluation_lease_expires_at > ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(query.get(), 1, to_milliseconds(now)) != SQLITE_OK || sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read the next evaluation lease expiry"));
  }
  if (sqlite3_column_type(query.get(), 0) == SQLITE_NULL) {
    return std::optional<timestamp>{};
  }
  return std::optional{from_milliseconds(sqlite3_column_int64(query.get(), 0))};
}

auto workflow_repository::runnable_runs() const -> std::expected<std::vector<workflow_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot scan runnable workflow runs in a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       last_event_sequence, started_at, suspended_at,
       completed_at, created_at, updated_at, evaluation_owner, evaluation_lease_expires_at
FROM workflow_runs
WHERE status = 'runnable' AND control_intent IS NULL
ORDER BY created_at, id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  std::vector<workflow_run> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return result;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "scan runnable workflow runs"));
    }
    auto record = read_run_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    result.push_back(std::move(*record));
  }
}

auto workflow_repository::events(std::string_view run_id, std::uint64_t after_sequence) const
    -> std::expected<std::vector<workflow_event>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read workflow events from a closed database"));
  }
  auto sequence = sqlite_integer(after_sequence, "workflow event cursor");
  if (!sequence) {
    return std::unexpected(std::move(sequence.error()));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, run_id, sequence, event_type, command_key, activity_id,
       interaction_id, causation_event_id, correlation_id, payload_json, created_at
FROM workflow_events
WHERE run_id = ?1 AND sequence > ?2
ORDER BY sequence
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind workflow event run id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(query.get(), 2, *sequence) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow event cursor"));
  }

  std::vector<workflow_event> records;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read workflow events"));
    }
    auto record = read_event_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    records.push_back(std::move(*record));
  }
  return records;
}

auto workflow_repository::clear_event_hook() noexcept -> void {
  std::scoped_lock lock(_hook_mutex);
  _hook = {};
}

} // namespace centurion::engine::store
