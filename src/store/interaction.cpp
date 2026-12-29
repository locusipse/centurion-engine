/// @file
/// @brief Implements durable interactions: admission, paging, answers, expiry and recovery.
module;

#include <sqlite3.h>

module centurion.engine.store;

import std;
import centurion.engine.crypto;
import :detail;

namespace centurion::engine::store {

using namespace detail;
using namespace sqlite;

namespace {

// A time limit as a person reads it: whole hours or minutes where it is that, else whole seconds.
auto spoken(std::chrono::milliseconds limit) -> std::string {
  if (limit % std::chrono::hours{1} == std::chrono::milliseconds::zero()) {
    return std::format("{} h", limit / std::chrono::hours{1});
  }
  if (limit % std::chrono::minutes{1} == std::chrono::milliseconds::zero()) {
    return std::format("{} min", limit / std::chrono::minutes{1});
  }
  return std::format("{} s", std::chrono::ceil<std::chrono::seconds>(limit).count());
}

// Fails a run whose start was held and not admitted: it never ran. `held.status_` is the wait it is in, which a pause
// may have made `paused`.
auto fail_unstarted_run(sqlite3* connection, const workflow_run& held, std::string_view code, std::string_view message,
                        std::string_view event_id, timestamp now, std::uint64_t sequence) -> std::expected<void, error> {
  auto const failure = std::format(R"json({{"code":{},"message":{},"retryable":false}})json", json_string_literal(code),
                                   json_string_literal(message));
  statement  update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'failed', error_json = ?2, completed_at = ?3, updated_at = ?3,
    control_generation = control_generation + (control_intent IS NOT NULL),
    control_intent = NULL, control_origin_run_id = NULL, control_requested_at = NULL
WHERE id = ?1 AND status IN ('waiting_user', 'paused')
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, held.id_, "bind unstarted run"); !bound)
    return bound;
  if (auto bound = bind_text(connection, update.get(), 2, failure, "bind unstarted run failure"); !bound)
    return bound;
  if (sqlite3_bind_int64(update.get(), 3, to_milliseconds(now)) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "workflow run changed while its start was settled"));
  return insert_event(connection, {.id_                 = std::string(event_id),
                                   .run_id_             = held.id_,
                                   .sequence_           = sequence,
                                   .event_type_         = "workflow.failed",
                                   .command_key_        = std::nullopt,
                                   .activity_id_        = std::nullopt,
                                   .interaction_id_     = std::nullopt,
                                   .causation_event_id_ = std::nullopt,
                                   .correlation_id_     = held.root_run_id_,
                                   .payload_json_       = std::format(R"json({{"error":{},"schema_version":1}})json", failure),
                                   .created_at_         = now});
}

// The deadline of a run whose start was held moves by the time it was held: waiting for a person is not the run's time.
auto move_deadline(sqlite3* connection, std::string_view run_id, std::chrono::milliseconds held) -> std::expected<void, error> {
  statement update;
  if (auto prepared = update.prepare(
          connection, "UPDATE run_resource_budgets SET run_deadline_at = run_deadline_at + max(0, ?2) WHERE run_id = ?1");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, run_id, "bind admitted run"); !bound)
    return bound;
  if (sqlite3_bind_int64(update.get(), 2, held.count()) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "move the deadline of an admitted run"));
  return {};
}

} // namespace

interaction_repository::interaction_repository(database& target, event_hook hook) noexcept
    : _database(std::addressof(target)), _hook(std::move(hook)) {
}

auto interaction_repository::admit(const interaction_admission& request) -> std::expected<interaction_admission_result, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot admit interaction in a closed database"));
  auto* connection = _database->native_handle();
  if (auto valid = validate_interaction_spec(connection, request.value_); !valid)
    return std::unexpected(std::move(valid.error()));
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin interaction admission"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement existing_query;
  if (auto prepared = existing_query.prepare(
          connection, std::format("SELECT {} FROM interactions WHERE run_id = ?1 AND command_key = ?2", interaction_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, existing_query.get(), 1, request.value_.run_id_, "bind replay interaction run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, existing_query.get(), 2, request.value_.command_key_, "bind replay interaction command");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(existing_query.get()) == SQLITE_ROW) {
    auto existing = read_interaction_row(existing_query.get());
    if (!existing)
      return std::unexpected(std::move(existing.error()));
    if (!same_interaction_command(*existing, request.value_))
      return std::unexpected(error(error_code::conflict, "interaction command replay differs from durable history"));
    if (auto committed = transaction.commit("commit interaction replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return interaction_admission_result{.value_ = std::move(*existing), .replayed_ = true};
  }
  workflow_repository workflows(*_database);
  auto                run = workflows.run(request.value_.run_id_);
  if (!run)
    return std::unexpected(std::move(run.error()));
  if (!*run)
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  if ((**run).status_ != run_status::running || (**run).control_intent_ ||
      (**run).last_event_sequence_ != request.expected_event_sequence_ ||
      (**run).control_generation_ != request.expected_control_generation_ ||
      request.value_.requested_event_sequence_ != request.expected_event_sequence_ + 1U)
    return std::unexpected(error(error_code::conflict, "workflow run changed before interaction admission"));
  if (auto inserted = insert_interaction(connection, request.value_); !inserted)
    return std::unexpected(std::move(inserted.error()));
  if (auto event = append_interaction_event(connection, request.value_, request.event_id_, "interaction.requested",
                                            request.correlation_id_, request.value_.requested_at_,
                                            request.value_.requested_event_sequence_);
      !event)
    return std::unexpected(std::move(event.error()));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'waiting_user', replay_count = replay_count + 1, updated_at = ?1
WHERE id = ?2 AND status = 'running' AND control_intent IS NULL
  AND control_generation = ?3 AND last_event_sequence = ?4
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const auto generation = sqlite_integer(request.expected_control_generation_, "interaction control generation");
  const auto sequence   = sqlite_integer(request.value_.requested_event_sequence_, "interaction event sequence");
  if (!generation || !sequence ||
      sqlite3_bind_int64(update.get(), 1, to_milliseconds(request.value_.requested_at_)) != SQLITE_OK ||
      bind_text(connection, update.get(), 2, request.value_.run_id_, "bind interaction waiting run").has_value() == false ||
      sqlite3_bind_int64(update.get(), 3, *generation) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 4, *sequence) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "workflow run changed during interaction admission"));
  if (auto committed = transaction.commit("commit interaction admission"); !committed)
    return std::unexpected(std::move(committed.error()));
  event_hook hook;
  {
    std::scoped_lock lock(_hook_mutex);
    hook = _hook;
  }
  if (hook)
    hook(request.value_.run_id_, request.value_.requested_event_sequence_);
  return interaction_admission_result{.value_ = request.value_, .replayed_ = false};
}

auto interaction_repository::get(std::string_view id) const -> std::expected<std::optional<interaction>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read interaction from a closed database"));
  return find_interaction(_database->native_handle(), id);
}

auto interaction_repository::page(const interaction_page_request& request) const
    -> std::expected<std::vector<interaction_summary>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot page interactions from a closed database"));
  if (request.principal_.empty() || (request.lineage_ref_ && request.lineage_ref_->empty()) || request.limit_ == 0U ||
      request.limit_ > 101U)
    return std::unexpected(error(error_code::invalid_data, "interaction page request is invalid or exceeds its bound"));
  auto* connection = _database->native_handle();
  if (request.after_) {
    if (!is_canonical_uuid_v7(request.after_->id_))
      return std::unexpected(error(error_code::invalid_data, "interaction page boundary is invalid"));
    statement boundary;
    if (auto prepared = boundary.prepare(connection, R"sql(
SELECT 1
FROM interactions
INNER JOIN run_owners ON run_owners.run_id = interactions.run_id
WHERE interactions.id = ?1 AND interactions.requested_at = ?2
  AND interactions.status = ?3 AND run_owners.lineage_ref IS ?4
  AND run_owners.principal = ?5
  AND EXISTS (
    SELECT 1
    FROM interactions AS next_interaction
    INNER JOIN run_owners AS next_owner
      ON next_owner.run_id = next_interaction.run_id
    WHERE next_interaction.status = ?3
      AND next_owner.lineage_ref IS ?4 AND next_owner.principal = ?5
      AND (
        next_interaction.requested_at > interactions.requested_at
        OR (
          next_interaction.requested_at = interactions.requested_at
          AND next_interaction.id > interactions.id
        )
      )
  )
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, boundary.get(), 1, request.after_->id_, "bind interaction page boundary"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(boundary.get(), 2, to_milliseconds(request.after_->requested_at_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind interaction page boundary time"));
    for (const auto& [index, text, context] : std::array{
             std::tuple{3, interaction_status_name(request.status_), std::string_view("bind interaction page status")},
             std::tuple{5, std::string_view(request.principal_), std::string_view("bind interaction page principal")},
         })
      if (auto bound = bind_text(connection, boundary.get(), index, text, context); !bound)
        return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_optional_text(connection, boundary.get(), 4, request.lineage_ref_, "bind interaction page lineage");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(boundary.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::invalid_data, "interaction page boundary is unavailable"));
  }
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT interactions.id, interactions.run_id, interactions.interaction_version, interactions.interaction_type,
       interactions.status, interactions.prompt, interactions.options_json,
       interactions.response_json, interactions.requested_event_sequence,
       interactions.terminal_event_sequence, interactions.requested_at,
       interactions.resolved_at, interactions.expires_at, interactions.command_key
FROM interactions
INNER JOIN run_owners ON run_owners.run_id = interactions.run_id
WHERE run_owners.lineage_ref IS ?1 AND run_owners.principal = ?2
  AND interactions.status = ?3
  AND (?4 IS NULL OR interactions.requested_at > ?4
       OR (interactions.requested_at = ?4 AND interactions.id > ?5))
ORDER BY interactions.requested_at, interactions.id
LIMIT ?6
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, text, context] : std::array{
           std::tuple{2, std::string_view(request.principal_), std::string_view("bind interaction page principal")},
           std::tuple{3, interaction_status_name(request.status_), std::string_view("bind interaction page status")},
       })
    if (auto bound = bind_text(connection, query.get(), index, text, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, query.get(), 1, request.lineage_ref_, "bind interaction page lineage"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (request.after_) {
    if (sqlite3_bind_int64(query.get(), 4, to_milliseconds(request.after_->requested_at_)) != SQLITE_OK ||
        bind_text(connection, query.get(), 5, request.after_->id_, "bind interaction page after id").has_value() == false)
      return std::unexpected(sqlite_error(connection, "bind interaction page cursor"));
  } else if (sqlite3_bind_null(query.get(), 4) != SQLITE_OK || sqlite3_bind_null(query.get(), 5) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind empty interaction page cursor"));
  }
  if (sqlite3_bind_int64(query.get(), 6, static_cast<std::int64_t>(request.limit_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind interaction page limit"));
  std::vector<interaction_summary> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return result;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read interaction page"));
    auto id          = required_text(query.get(), 0, "interactions.id");
    auto run_id      = required_text(query.get(), 1, "interactions.run_id");
    auto type_text   = required_text(query.get(), 3, "interactions.interaction_type");
    auto status_text = required_text(query.get(), 4, "interactions.status");
    auto prompt      = required_text(query.get(), 5, "interactions.prompt");
    if (!id || !run_id || !type_text || !status_text || !prompt)
      return std::unexpected(error(error_code::sqlite, "interaction summary row is malformed"));
    auto type   = parse_interaction_type(*type_text);
    auto status = parse_interaction_status(*status_text);
    if (!type || !status)
      return std::unexpected(error(error_code::sqlite, "interaction summary enum is invalid"));
    result.push_back(
        {.id_                       = std::move(*id),
         .run_id_                   = std::move(*run_id),
         .interaction_version_      = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 2)),
         .type_                     = *type,
         .status_                   = *status,
         .prompt_                   = std::move(*prompt),
         .options_json_             = optional_text(query.get(), 6),
         .response_json_            = optional_text(query.get(), 7),
         .requested_event_sequence_ = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 8)),
         .terminal_event_sequence_  = sqlite3_column_type(query.get(), 9) == SQLITE_NULL
                                          ? std::optional<std::uint64_t>{}
                                          : std::optional{static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 9))},
         .requested_at_             = from_milliseconds(sqlite3_column_int64(query.get(), 10)),
         .resolved_at_              = sqlite3_column_type(query.get(), 11) == SQLITE_NULL
                                          ? std::optional<timestamp>{}
                                          : std::optional{from_milliseconds(sqlite3_column_int64(query.get(), 11))},
         .expires_at_               = sqlite3_column_type(query.get(), 12) == SQLITE_NULL
                                          ? std::optional<timestamp>{}
                                          : std::optional{from_milliseconds(sqlite3_column_int64(query.get(), 12))},
         .held_start_               = optional_text(query.get(), 13) == held_start_command_key});
  }
}

auto interaction_repository::answer(const interaction_answer_request& request)
    -> std::expected<interaction_answer_result, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot answer interaction in a closed database"));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin interaction answer"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto ledger = admit_engine_request(connection, request.request_, "interaction.answer", request.answered_at_, true, true);
  if (!ledger)
    return std::unexpected(std::move(ledger.error()));
  auto target = authorized_interaction(connection, request.request_.scope_, request.lineage_ref_, request.interaction_id_);
  if (!target)
    return std::unexpected(std::move(target.error()));
  const auto finish_failure = [&](error_code code, std::string message) -> std::expected<interaction_answer_result, error> {
    const auto wire_code = code == error_code::not_found      ? "not_found"
                           : code == error_code::conflict     ? "conflict"
                           : code == error_code::invalid_data ? "invalid_argument"
                                                              : "failed_precondition";
    if (auto failed = fail_engine_request(connection, ledger->row_id_, {.error_code_ = wire_code, .error_message_ = message},
                                          request.answered_at_);
        !failed)
      return std::unexpected(std::move(failed.error()));
    if (auto committed = transaction.commit("commit interaction answer failure"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(error(code, std::move(message)));
  };
  if (!*target && ledger->replay_failure_) {
    if (auto committed = transaction.commit("commit unauthorized interaction answer failure replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(error(error_code::not_found, "interaction does not exist"));
  }
  if (!*target)
    return finish_failure(error_code::not_found, "interaction does not exist");
  if (ledger->replay_failure_) {
    auto failure = std::move(*ledger->replay_failure_);
    if (auto committed = transaction.commit("commit interaction answer failure replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(std::move(failure));
  }
  if (ledger->replay_ref_) {
    if (*ledger->replay_ref_ != (**target).id_)
      return std::unexpected(error(error_code::conflict, "interaction answer replay references another target"));
    if (!ledger->replay_kind_ || !(**target).terminal_event_sequence_)
      return std::unexpected(error(error_code::sqlite, "interaction answer replay outcome is malformed"));
    const bool achieved = *ledger->replay_kind_ == "achieved";
    if (!achieved && *ledger->replay_kind_ != "answered")
      return std::unexpected(error(error_code::sqlite, "interaction answer replay kind is invalid"));
    if (auto committed = transaction.commit("commit interaction answer replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return interaction_answer_result{.value_              = std::move(**target),
                                     .run_event_sequence_ = *(**target).terminal_event_sequence_,
                                     .replayed_           = true,
                                     .achieved_state_     = achieved,
                                     .released_           = !achieved};
  }
  auto hold = read_start_hold(connection, (**target).run_id_);
  if (!hold)
    return std::unexpected(std::move(hold.error()));
  const auto of_start = *hold && (**hold).interaction_id_ == (**target).id_;
  if (of_start && !request.start_decision_)
    return finish_failure(error_code::invalid_state,
                          "held_start\nthis question is about a run's start: the host that asked settles it, or cancel the run");
  if (!of_start && request.start_decision_)
    return finish_failure(error_code::invalid_state, "this question is not about a run's start");
  if (of_start && request.response_json_ != (*request.start_decision_ == start_decision::admit ? "\"approve\"" : "\"reject\""))
    return finish_failure(error_code::invalid_data, "the answer does not say what the decision says");
  if (of_start && *request.start_decision_ == start_decision::refuse && request.failed_event_id_.empty())
    return std::unexpected(error(error_code::invalid_data, "refusing a start needs an identity for the run's failure"));
  if ((**target).status_ == interaction_status::expired || (**target).status_ == interaction_status::cancelled)
    return finish_failure(error_code::invalid_state, "interaction is terminal and cannot be answered");
  if (auto valid = validate_interaction_answer(connection, **target, request.response_json_, request.response_sha256_); !valid)
    return finish_failure(valid.error().code(), std::string(valid.error().message()));
  if ((**target).status_ == interaction_status::answered) {
    if ((**target).response_json_ != request.response_json_ || (**target).response_sha256_ != request.response_sha256_)
      return finish_failure(error_code::conflict, "interaction already has a different answer");
    if (!(**target).terminal_event_sequence_)
      return std::unexpected(error(error_code::sqlite, "answered interaction lacks its event sequence"));
    if (auto completed = complete_engine_request(connection, ledger->row_id_, (**target).id_, "achieved", request.answered_at_);
        !completed)
      return std::unexpected(std::move(completed.error()));
    if (auto committed = transaction.commit("commit achieved interaction answer"); !committed)
      return std::unexpected(std::move(committed.error()));
    return interaction_answer_result{.value_              = std::move(**target),
                                     .run_event_sequence_ = *(**target).terminal_event_sequence_,
                                     .replayed_           = false,
                                     .achieved_state_     = true,
                                     .released_           = false};
  }
  if ((**target).status_ != interaction_status::pending)
    return finish_failure(error_code::invalid_state, "interaction is terminal and cannot be answered");
  workflow_repository workflows(*_database);
  auto                run = workflows.run((**target).run_id_);
  if (!run || !*run)
    return std::unexpected(run ? error(error_code::sqlite, "interaction owning run is missing") : std::move(run.error()));
  if (request.expected_run_sequence_ && *request.expected_run_sequence_ != (**run).last_event_sequence_)
    return finish_failure(error_code::conflict, "workflow run event sequence changed");
  if ((**run).status_ != run_status::waiting_user || (**run).control_intent_)
    return finish_failure(error_code::invalid_state, "interaction owning run is not eligible for answer release");
  if (of_start) {
    // The limit holds even before a scheduler pass has ended the run.
    if ((**target).expires_at_ && *(**target).expires_at_ <= request.answered_at_)
      return finish_failure(error_code::invalid_state, "grant_unanswered\nthe time to answer has passed; nothing was granted");
    const auto settled =
        *request.start_decision_ == start_decision::admit ? start_hold_state::admitted : start_hold_state::refused;
    if (auto moved = settle_start_hold(connection, (**target).run_id_, settled); !moved)
      return std::unexpected(std::move(moved.error()));
  }
  const auto terminal_sequence = (**run).last_event_sequence_ + 1U;
  statement  update_interaction;
  if (auto prepared = update_interaction.prepare(connection, R"sql(
UPDATE interactions
SET status = 'answered', response_json = ?1, response_sha256 = ?2,
    terminal_event_sequence = ?3, resolved_at = ?4
WHERE id = ?5 AND status = 'pending'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update_interaction.get(), 1, request.response_json_, "bind interaction response");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update_interaction.get(), 2, request.response_sha256_, "bind interaction response hash");
      !bound)
    return std::unexpected(std::move(bound.error()));
  const auto sequence = sqlite_integer(terminal_sequence, "interaction answered sequence");
  if (!sequence || sqlite3_bind_int64(update_interaction.get(), 3, *sequence) != SQLITE_OK ||
      sqlite3_bind_int64(update_interaction.get(), 4, to_milliseconds(request.answered_at_)) != SQLITE_OK ||
      bind_text(connection, update_interaction.get(), 5, (**target).id_, "bind answered interaction").has_value() == false ||
      sqlite3_step(update_interaction.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "interaction changed during answer"));
  (**target).status_                  = interaction_status::answered;
  (**target).response_json_           = request.response_json_;
  (**target).response_sha256_         = request.response_sha256_;
  (**target).terminal_event_sequence_ = terminal_sequence;
  (**target).resolved_at_             = request.answered_at_;
  if (auto event = append_interaction_event(connection, **target, request.event_id_, "interaction.answered",
                                            request.correlation_id_, request.answered_at_, terminal_sequence);
      !event)
    return std::unexpected(std::move(event.error()));
  auto run_sequence = terminal_sequence;
  if (of_start && *request.start_decision_ == start_decision::refuse) {
    auto starter = workflows.bundle_starter_of((**target).run_id_);
    if (!starter)
      return std::unexpected(std::move(starter.error()));
    const auto what =
        *starter ? std::format("{}@{}", (**starter).bundle_name_, (**starter).bundle_version_) : std::string{"the run"};
    run_sequence = terminal_sequence + 1U;
    if (auto failed = fail_unstarted_run(connection, **run, "grant_refused",
                                         std::format("the start of {} was refused; nothing was granted", what),
                                         request.failed_event_id_, request.answered_at_, run_sequence);
        !failed)
      return std::unexpected(std::move(failed.error()));
  } else {
    // An admitted start becomes a new run's `pending`; any other answer releases its run's wait.
    statement update_run;
    if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs SET status = ?4, updated_at = ?1
WHERE id = ?2 AND status = 'waiting_user' AND control_intent IS NULL
  AND last_event_sequence = ?3
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.answered_at_)) != SQLITE_OK ||
        bind_text(connection, update_run.get(), 2, (**target).run_id_, "bind interaction released run").has_value() == false ||
        sqlite3_bind_int64(update_run.get(), 3, *sequence) != SQLITE_OK ||
        bind_text(connection, update_run.get(), 4, of_start ? "pending" : "runnable", "bind released status").has_value() ==
            false ||
        sqlite3_step(update_run.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
      return std::unexpected(error(error_code::conflict, "workflow run changed during interaction answer"));
    if (of_start) {
      if (auto moved = move_deadline(connection, (**target).run_id_, request.answered_at_ - (**target).requested_at_); !moved)
        return std::unexpected(std::move(moved.error()));
    }
  }
  if (auto completed = complete_engine_request(connection, ledger->row_id_, (**target).id_, "answered", request.answered_at_);
      !completed)
    return std::unexpected(std::move(completed.error()));
  if (auto committed = transaction.commit("commit interaction answer"); !committed)
    return std::unexpected(std::move(committed.error()));
  event_hook hook;
  {
    std::scoped_lock lock(_hook_mutex);
    hook = _hook;
  }
  if (hook)
    hook((**target).run_id_, run_sequence);
  return interaction_answer_result{.value_              = std::move(**target),
                                   .run_event_sequence_ = terminal_sequence,
                                   .replayed_           = false,
                                   .achieved_state_     = false,
                                   .released_           = true};
}

auto interaction_repository::expire_due(timestamp now, std::size_t limit, interaction_event_factory event_factory)
    -> std::expected<std::vector<interaction>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot expire interactions in a closed database"));
  if (limit == 0U || limit > 100U || !event_factory)
    return std::unexpected(error(error_code::invalid_data, "interaction expiry request is invalid or exceeds its bound"));
  auto*     connection = _database->native_handle();
  statement due;
  if (auto prepared = due.prepare(connection, R"sql(
SELECT id FROM interactions
WHERE status = 'pending' AND expires_at IS NOT NULL AND expires_at <= ?1
ORDER BY expires_at, id
LIMIT ?2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(due.get(), 1, to_milliseconds(now)) != SQLITE_OK ||
      sqlite3_bind_int64(due.get(), 2, static_cast<std::int64_t>(limit)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind due interaction scan"));
  std::vector<std::string> due_ids;
  while (true) {
    const auto step = sqlite3_step(due.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read due interactions"));
    auto id = required_text(due.get(), 0, "interactions.id");
    if (!id)
      return std::unexpected(std::move(id.error()));
    due_ids.push_back(std::move(*id));
  }
  std::vector<interaction> expired;
  for (const auto& id : due_ids) {
    writer_transaction transaction(connection);
    if (auto begun = transaction.begin("begin interaction expiry"); !begun)
      return std::unexpected(std::move(begun.error()));
    auto value = find_interaction(connection, id);
    if (!value)
      return std::unexpected(std::move(value.error()));
    if (!*value || (**value).status_ != interaction_status::pending || !(**value).expires_at_ || *(**value).expires_at_ > now) {
      if (auto committed = transaction.commit("commit skipped interaction expiry"); !committed)
        return std::unexpected(std::move(committed.error()));
      continue;
    }
    workflow_repository workflows(*_database);
    auto                run = workflows.run((**value).run_id_);
    if (!run || !*run)
      return std::unexpected(run ? error(error_code::sqlite, "interaction owning run is missing") : std::move(run.error()));
    const auto paused_by_control = (**run).control_intent_ == run_control_intent::pause && !is_terminal((**run).status_);
    if (!((**run).status_ == run_status::waiting_user && !(**run).control_intent_) && !paused_by_control)
      return std::unexpected(error(error_code::invalid_state, "pending interaction owning run is not recoverable"));
    // An unanswered start fails its run, which never ran; it is never released, paused or not.
    auto hold = read_start_hold(connection, (**value).run_id_);
    if (!hold)
      return std::unexpected(std::move(hold.error()));
    const auto of_start = *hold && (**hold).interaction_id_ == (**value).id_;
    if (of_start) {
      if (auto moved = settle_start_hold(connection, (**value).run_id_, start_hold_state::expired); !moved)
        return std::unexpected(std::move(moved.error()));
    }
    const auto terminal_sequence = (**run).last_event_sequence_ + 1U;
    statement  update;
    if (auto prepared = update.prepare(connection, R"sql(
UPDATE interactions
SET status = 'expired', terminal_event_sequence = ?1, resolved_at = ?2
WHERE id = ?3 AND status = 'pending' AND expires_at IS NOT NULL AND expires_at <= ?2
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    auto sequence = sqlite_integer(terminal_sequence, "expired interaction sequence");
    if (!sequence || sqlite3_bind_int64(update.get(), 1, *sequence) != SQLITE_OK ||
        sqlite3_bind_int64(update.get(), 2, to_milliseconds(now)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind expired interaction values"));
    if (auto bound = bind_text(connection, update.get(), 3, id, "bind expired interaction"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
      return std::unexpected(error(error_code::conflict, "interaction changed during expiry"));
    (**value).status_                  = interaction_status::expired;
    (**value).terminal_event_sequence_ = terminal_sequence;
    (**value).resolved_at_             = now;
    auto event_id                      = event_factory(**value, "interaction.expired");
    if (!event_id)
      return std::unexpected(std::move(event_id.error()));
    if (auto event = append_interaction_event(connection, **value, *event_id, "interaction.expired", (**value).run_id_, now,
                                              terminal_sequence);
        !event)
      return std::unexpected(std::move(event.error()));
    auto run_sequence = terminal_sequence;
    if (of_start) {
      auto starter = workflows.bundle_starter_of((**value).run_id_);
      if (!starter)
        return std::unexpected(std::move(starter.error()));
      const auto what =
          *starter ? std::format("{}@{}", (**starter).bundle_name_, (**starter).bundle_version_) : std::string{"the run"};
      auto failed_id = event_factory(**value, "workflow.failed");
      if (!failed_id)
        return std::unexpected(std::move(failed_id.error()));
      run_sequence = terminal_sequence + 1U;
      if (auto failed =
              fail_unstarted_run(connection, **run, "grant_unanswered",
                                 std::format("nobody answered what the start of {} asked for within {}; nothing was granted",
                                             what, spoken(*(**value).expires_at_ - (**value).requested_at_)),
                                 *failed_id, now, run_sequence);
          !failed)
        return std::unexpected(std::move(failed.error()));
    } else if (!paused_by_control) {
      statement release;
      if (auto prepared = release.prepare(connection, R"sql(
UPDATE workflow_runs SET status = 'runnable', updated_at = ?1
WHERE id = ?2 AND status = 'waiting_user' AND control_intent IS NULL
  AND last_event_sequence = ?3
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (sqlite3_bind_int64(release.get(), 1, to_milliseconds(now)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind expired interaction release time"));
      if (auto bound = bind_text(connection, release.get(), 2, (**value).run_id_, "bind expired interaction run"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_bind_int64(release.get(), 3, *sequence) != SQLITE_OK || sqlite3_step(release.get()) != SQLITE_DONE ||
          sqlite3_changes(connection) != 1)
        return std::unexpected(error(error_code::conflict, "workflow run changed during interaction expiry"));
    }
    if (auto committed = transaction.commit("commit interaction expiry"); !committed)
      return std::unexpected(std::move(committed.error()));
    event_hook hook;
    {
      std::scoped_lock lock(_hook_mutex);
      hook = _hook;
    }
    if (hook)
      hook((**value).run_id_, run_sequence);
    expired.push_back(std::move(**value));
  }
  return expired;
}

auto interaction_repository::next_expiry() const -> std::expected<std::optional<timestamp>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read interaction expiry from a closed database"));
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT min(expires_at) FROM interactions
WHERE status = 'pending' AND expires_at IS NOT NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read the next interaction expiry"));
  if (sqlite3_column_type(query.get(), 0) == SQLITE_NULL)
    return std::optional<timestamp>{};
  return std::optional{from_milliseconds(sqlite3_column_int64(query.get(), 0))};
}

auto interaction_repository::pending_for_recovery(std::size_t limit) const -> std::expected<std::vector<interaction>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot recover interactions from a closed database"));
  if (limit == 0U || limit > 100U)
    return std::unexpected(error(error_code::invalid_data, "interaction recovery limit must be between one and 100"));
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, std::format(R"sql(
SELECT {}
FROM interactions
WHERE status = 'pending'
ORDER BY requested_at, id
LIMIT ?1
)sql",
                                                            interaction_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(query.get(), 1, static_cast<std::int64_t>(limit)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind pending interaction recovery limit"));
  std::vector<interaction> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read pending interaction recovery row"));
    auto value = read_interaction_row(query.get());
    if (!value)
      return std::unexpected(std::move(value.error()));
    result.push_back(std::move(*value));
  }
  for (const auto& value : result) {
    statement lineage;
    if (auto prepared = lineage.prepare(connection, R"sql(
SELECT count(*)
FROM workflow_events
WHERE run_id = ?1 AND sequence = ?2 AND interaction_id = ?3
  AND event_type = 'interaction.requested'
  AND command_key = ?4
  AND json_extract(payload_json, '$.interaction_id') = ?3
  AND json_extract(payload_json, '$.interaction_type') = ?5
  AND json_extract(payload_json, '$.spec_sha256') = ?6
  AND json_extract(payload_json, '$.schema_version') = 1
  AND json_type(payload_json, '$.response_sha256') = 'null'
  AND json_extract(payload_json, '$.expires_at') IS ?7
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, lineage.get(), 1, value.run_id_, "bind recovered interaction run"); !bound)
      return std::unexpected(std::move(bound.error()));
    auto sequence = sqlite_integer(value.requested_event_sequence_, "recovered interaction sequence");
    if (!sequence || sqlite3_bind_int64(lineage.get(), 2, *sequence) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind recovered interaction sequence"));
    if (auto bound = bind_text(connection, lineage.get(), 3, value.id_, "bind recovered interaction id"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, lineage.get(), 4, value.command_key_, "bind recovered interaction command"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound =
            bind_text(connection, lineage.get(), 5, interaction_type_name(value.type_), "bind recovered interaction type");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, lineage.get(), 6, value.spec_sha256_, "bind recovered interaction hash"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (value.expires_at_) {
      if (sqlite3_bind_int64(lineage.get(), 7, to_milliseconds(*value.expires_at_)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind recovered interaction expiry"));
    } else if (sqlite3_bind_null(lineage.get(), 7) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind recovered interaction null expiry"));
    }
    if (sqlite3_step(lineage.get()) != SQLITE_ROW || sqlite3_column_int64(lineage.get(), 0) != 1)
      return std::unexpected(error(error_code::invalid_state, "pending interaction event lineage is inconsistent"));
    workflow_repository workflows(*_database);
    auto                run = workflows.run(value.run_id_);
    if (!run || !*run)
      return std::unexpected(run ? error(error_code::invalid_state, "pending interaction owning run is missing")
                                 : std::move(run.error()));
    const auto waiting = (**run).status_ == run_status::waiting_user && !(**run).control_intent_;
    const auto paused  = (**run).control_intent_ == run_control_intent::pause && !is_terminal((**run).status_);
    if (!waiting && !paused)
      return std::unexpected(error(error_code::invalid_state, "pending interaction owning run projection is inconsistent"));
  }
  return result;
}

auto interaction_repository::clear_event_hook() noexcept -> void {
  std::scoped_lock lock(_hook_mutex);
  _hook = {};
}

} // namespace centurion::engine::store
