/// @file
/// @brief Implements run control: pause, resume and cancel with safe quiescence, authorized by run owners.
module;

#include <sqlite3.h>

module centurion.engine.store;

import std;
import centurion.engine.crypto;
import :detail;

namespace centurion::engine::store {

using namespace detail;
using namespace sqlite;

run_control_repository::run_control_repository(database& target, event_hook hook) noexcept
    : _database(std::addressof(target)), _hook(std::move(hook)) {
}

auto run_control_repository::control(const run_control_request& request) -> std::expected<run_control_result, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot control a workflow run in a closed database"));
  // `lineage_ref_` may be empty: that is a direct owner's control (a bundle
  // admission), authorized by an owner row without a lineage ref (ADR-0003).
  if (!request.event_factory_ || request.run_id_.empty() || request.reason_.size() > 1024U)
    return std::unexpected(error(error_code::invalid_data, "run control request is incomplete or exceeds its bounds"));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin run control"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto ledger = admit_engine_request(connection, request.request_, "run.control", request.requested_at_, true);
  if (!ledger)
    return std::unexpected(std::move(ledger.error()));
  if (ledger->replay_ref_) {
    auto replay = replay_control_outcome(*_database, connection, ledger->row_id_);
    if (!replay)
      return std::unexpected(std::move(replay.error()));
    if (auto committed = transaction.commit("commit run control replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return replay;
  }
  const auto finish_failure = [&](error_code code, std::string message) -> std::expected<run_control_result, error> {
    const auto wire_code = code == error_code::not_found      ? "not_found"
                           : code == error_code::conflict     ? "conflict"
                           : code == error_code::invalid_data ? "invalid_argument"
                                                              : "failed_precondition";
    if (auto failed = fail_engine_request(connection, ledger->row_id_, {.error_code_ = wire_code, .error_message_ = message},
                                          request.requested_at_);
        !failed)
      return std::unexpected(std::move(failed.error()));
    if (auto committed = transaction.commit("commit run control failure"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(error(code, std::move(message)));
  };
  auto authorized = authorized_control_target(connection, request);
  if (!authorized)
    return std::unexpected(std::move(authorized.error()));
  if (!*authorized)
    return finish_failure(error_code::not_found, "workflow run does not exist");
  auto tree = load_control_tree(connection, request.run_id_);
  if (!tree)
    return std::unexpected(std::move(tree.error()));
  if (tree->empty())
    return finish_failure(error_code::not_found, "workflow run does not exist");
  auto& root = tree->front().run_;
  if (root.last_event_sequence_ != request.expected_event_sequence_)
    return finish_failure(error_code::conflict, "workflow run event sequence changed");

  const auto direct_lineage        = root.control_generation_ > 0U && root.control_origin_run_id_ == root.id_;
  const auto lineage_event_matches = [&](std::string_view event_type) -> std::expected<bool, error> {
    statement latest;
    if (auto prepared = latest.prepare(connection, R"sql(
SELECT json_extract(payload_json, '$.control_origin_run_id'),
       json_extract(payload_json, '$.control_generation')
FROM workflow_events
WHERE run_id = ?1 AND event_type = ?2
ORDER BY sequence DESC LIMIT 1
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, latest.get(), 1, root.id_, "bind achieved control run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, latest.get(), 2, event_type, "bind achieved control event"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(latest.get()) != SQLITE_ROW)
      return false;
    return optional_text(latest.get(), 0) == root.id_ &&
           static_cast<std::uint64_t>(sqlite3_column_int64(latest.get(), 1)) == root.control_generation_;
  };
  bool achieved = false;
  if (direct_lineage && request.operation_ == run_control_operation::pause && root.status_ == run_status::paused &&
      root.control_intent_ == run_control_intent::pause) {
    auto matches = lineage_event_matches("workflow.paused");
    if (!matches)
      return std::unexpected(std::move(matches.error()));
    achieved = *matches;
  } else if (direct_lineage && request.operation_ == run_control_operation::cancel && root.status_ == run_status::cancelled &&
             root.control_intent_ == run_control_intent::cancel) {
    auto matches = lineage_event_matches("workflow.cancel_requested");
    if (!matches)
      return std::unexpected(std::move(matches.error()));
    achieved = *matches;
  }
  bool resume_achieved = false;
  if (request.operation_ == run_control_operation::resume &&
      (root.status_ == run_status::runnable || root.status_ == run_status::waiting_activity ||
       root.status_ == run_status::waiting_children || root.status_ == run_status::waiting_user ||
       root.status_ == run_status::waiting_timer || root.status_ == run_status::waiting_signal) &&
      !root.control_intent_) {
    statement latest;
    if (auto prepared = latest.prepare(connection, R"sql(
SELECT event_type,
       json_extract(payload_json, '$.control_origin_run_id'),
       json_extract(payload_json, '$.control_generation')
FROM workflow_events WHERE run_id = ?1 ORDER BY sequence DESC LIMIT 1
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, latest.get(), 1, root.id_, "bind achieved resume run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(latest.get()) == SQLITE_ROW) {
      auto       event_type = required_text(latest.get(), 0, "workflow_events.event_type");
      const auto origin     = optional_text(latest.get(), 1);
      const auto generation = static_cast<std::uint64_t>(sqlite3_column_int64(latest.get(), 2));
      resume_achieved =
          event_type && *event_type == "workflow.resumed" && origin == root.id_ && generation == root.control_generation_;
    }
  }
  std::map<std::string, std::uint64_t> high_watermarks;
  const auto append = [&](workflow_run& run, std::string_view event_type, std::optional<std::string_view> event_activity_id,
                          std::optional<std::string_view> payload_entity_id) -> std::expected<void, error> {
    auto values =
        request.event_factory_(run.id_, event_type, payload_entity_id, run.control_generation_, run.cancellation_generation_);
    if (!values)
      return std::unexpected(std::move(values.error()));
    auto event = workflow_event{.id_          = std::move(values->id_),
                                .run_id_      = run.id_,
                                .sequence_    = run.last_event_sequence_ + 1U,
                                .event_type_  = std::string(event_type),
                                .command_key_ = std::nullopt,
                                .activity_id_ = event_activity_id ? std::optional<std::string>{*event_activity_id} : std::nullopt,
                                .interaction_id_     = std::nullopt,
                                .causation_event_id_ = std::nullopt,
                                .correlation_id_     = request.correlation_id_,
                                .payload_json_       = std::move(values->payload_json_),
                                .created_at_         = request.requested_at_};
    if (auto inserted = insert_event(connection, event); !inserted)
      return inserted;
    run.last_event_sequence_ = event.sequence_;
    high_watermarks[run.id_] = event.sequence_;
    return {};
  };

  bool achieved_state = achieved || resume_achieved;
  if (!achieved_state && is_terminal(root.status_))
    return finish_failure(error_code::invalid_state, "workflow run state is incompatible with control");

  if (!achieved_state && request.operation_ == run_control_operation::pause) {
    constexpr std::array allowed{run_status::pending,          run_status::runnable,         run_status::running,
                                 run_status::waiting_activity, run_status::waiting_retry,    run_status::waiting_user,
                                 run_status::suspended,        run_status::waiting_children, run_status::waiting_timer,
                                 run_status::waiting_signal};
    if (!std::ranges::contains(allowed, root.status_) || root.control_intent_)
      return finish_failure(error_code::invalid_state, "workflow run cannot accept pause intent");
    std::set<std::string> blocked;
    for (auto& entry : *tree) {
      auto& run = entry.run_;
      if ((run.parent_run_id_ && blocked.contains(*run.parent_run_id_)) || is_terminal(run.status_) || run.control_intent_) {
        blocked.insert(run.id_);
        continue;
      }
      statement update;
      if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET control_intent = 'pause', control_generation = control_generation + 1,
    control_origin_run_id = ?1, control_requested_at = ?2, updated_at = ?2
WHERE id = ?3 AND control_intent IS NULL
  AND status NOT IN ('completed', 'failed', 'cancelled', 'nondeterministic')
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, update.get(), 1, root.id_, "bind pause origin"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind pause time"));
      if (auto bound = bind_text(connection, update.get(), 3, run.id_, "bind paused-intent run"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
        return std::unexpected(error(error_code::conflict, "workflow tree changed during pause admission"));
      run.control_intent_ = run_control_intent::pause;
      run.control_generation_ += 1U;
      run.control_origin_run_id_ = root.id_;
      run.control_requested_at_  = request.requested_at_;
      run.updated_at_            = request.requested_at_;
      if (auto inserted = append(run, "workflow.pause_requested", std::nullopt, std::nullopt); !inserted)
        return std::unexpected(std::move(inserted.error()));
    }
  } else if (!achieved_state && request.operation_ == run_control_operation::resume) {
    if (root.status_ != run_status::paused || root.control_intent_ != run_control_intent::pause ||
        root.control_origin_run_id_ != root.id_)
      return finish_failure(error_code::invalid_state, "workflow run is not safely paused by this control lineage");
    statement unresolved;
    if (auto prepared = unresolved.prepare(connection, R"sql(
SELECT 1
FROM activities
INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
WHERE workflow_runs.control_intent = 'pause'
  AND workflow_runs.control_origin_run_id = ?1
  AND (workflow_runs.status <> 'paused' OR activities.status = 'reconciliation_required')
LIMIT 1
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, unresolved.get(), 1, root.id_, "bind resume origin"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(unresolved.get()) == SQLITE_ROW)
      return finish_failure(error_code::invalid_state, "workflow pause lineage has unresolved reconciliation");
    for (auto iterator = tree->rbegin(); iterator != tree->rend(); ++iterator) {
      auto& run = iterator->run_;
      if (run.control_intent_ != run_control_intent::pause || run.control_origin_run_id_ != root.id_)
        continue;
      if (run.status_ != run_status::paused)
        return finish_failure(error_code::invalid_state, "workflow pause lineage is not safely quiesced");
      // A pause can settle while an activity is scheduled but not yet claimed (nothing runs, so it is safe).
      // Such a run goes back to waiting on that activity; made runnable, its next evaluation would find the
      // activity unfinished and fail the run. Likewise a run with an open child group, or one closing while its
      // owned children end, goes back to waiting on them (ADR-0015), and one with a pending interaction goes back
      // to waiting on its answer: a runnable run with a pending interaction is an inconsistent pair.
      statement outstanding;
      if (auto prepared = outstanding.prepare(connection, R"sql(
SELECT EXISTS (
  SELECT 1 FROM activities
  WHERE run_id = ?1 AND status IN ('pending', 'running', 'waiting_retry', 'waiting_user')
),
EXISTS (
  SELECT 1 FROM workflow_child_groups WHERE parent_run_id = ?1 AND status = 'open'
) OR EXISTS (
  SELECT 1 FROM workflow_events WHERE run_id = ?1 AND event_type = 'workflow.closing'
),
EXISTS (
  SELECT 1 FROM interactions WHERE run_id = ?1 AND status = 'pending'
),
EXISTS (
  SELECT 1 FROM durable_timers WHERE run_id = ?1 AND timer_type = 'workflow_sleep' AND status = 'pending'
),
EXISTS (
  SELECT 1 FROM workflow_signal_waits WHERE run_id = ?1 AND status = 'open'
)
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, outstanding.get(), 1, run.id_, "bind resumed run activities"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_step(outstanding.get()) != SQLITE_ROW)
        return std::unexpected(sqlite_error(connection, "read resumed run activities"));
      const auto resumed_status = sqlite3_column_int(outstanding.get(), 1) != 0   ? run_status::waiting_children
                                  : sqlite3_column_int(outstanding.get(), 0) != 0 ? run_status::waiting_activity
                                  : sqlite3_column_int(outstanding.get(), 2) != 0 ? run_status::waiting_user
                                  : sqlite3_column_int(outstanding.get(), 3) != 0 ? run_status::waiting_timer
                                  : sqlite3_column_int(outstanding.get(), 4) != 0 ? run_status::waiting_signal
                                                                                  : run_status::runnable;
      statement  update;
      if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = ?5, control_intent = NULL,
    control_generation = control_generation + 1,
    control_origin_run_id = NULL, control_requested_at = NULL, updated_at = ?1
WHERE id = ?2 AND status = 'paused' AND control_intent = 'pause'
  AND control_origin_run_id = ?3 AND control_generation = ?4
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      auto prior_generation = sqlite_integer(run.control_generation_, "resumed control generation");
      if (!prior_generation)
        return std::unexpected(std::move(prior_generation.error()));
      if (sqlite3_bind_int64(update.get(), 1, to_milliseconds(request.requested_at_)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind resume time"));
      if (auto bound = bind_text(connection, update.get(), 2, run.id_, "bind resumed run"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (auto bound = bind_text(connection, update.get(), 3, root.id_, "bind resumed origin"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (auto bound = bind_text(connection, update.get(), 5, status_name(resumed_status), "bind resumed status"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_bind_int64(update.get(), 4, *prior_generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
          sqlite3_changes(connection) != 1)
        return std::unexpected(error(error_code::conflict, "workflow tree changed during resume"));
      run.status_ = resumed_status;
      run.control_generation_ += 1U;
      run.control_intent_.reset();
      run.control_origin_run_id_.reset();
      run.control_requested_at_.reset();
      run.updated_at_ = request.requested_at_;
      if (auto inserted = append(run, "workflow.resumed", std::nullopt, std::nullopt); !inserted)
        return std::unexpected(std::move(inserted.error()));
    }
  } else if (!achieved_state && request.operation_ == run_control_operation::cancel) {
    for (auto& entry : *tree) {
      auto& run = entry.run_;
      if (is_terminal(run.status_))
        continue;
      statement update;
      if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'cancelled', control_intent = 'cancel',
    control_generation = control_generation + 1,
    control_origin_run_id = ?1, control_requested_at = ?2,
    cancellation_generation = cancellation_generation + 1,
    completed_at = ?2, updated_at = ?2
WHERE id = ?3 AND status NOT IN ('completed', 'failed', 'cancelled', 'nondeterministic')
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, update.get(), 1, root.id_, "bind cancellation origin"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind cancellation time"));
      if (auto bound = bind_text(connection, update.get(), 3, run.id_, "bind cancelled run"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
        return std::unexpected(error(error_code::conflict, "workflow tree changed during cancellation"));
      run.status_         = run_status::cancelled;
      run.control_intent_ = run_control_intent::cancel;
      run.control_generation_ += 1U;
      run.control_origin_run_id_ = root.id_;
      run.control_requested_at_  = request.requested_at_;
      run.cancellation_generation_ += 1U;
      run.completed_at_ = request.requested_at_;
      run.updated_at_   = request.requested_at_;
      if (auto inserted = append(run, "workflow.cancel_requested", std::nullopt, std::nullopt); !inserted)
        return std::unexpected(std::move(inserted.error()));

      statement activities;
      if (auto prepared = activities.prepare(connection, R"sql(
SELECT id FROM activities
WHERE run_id = ?1 AND status NOT IN ('completed', 'failed', 'cancelled', 'abandoned')
ORDER BY id
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, activities.get(), 1, run.id_, "bind cancellation activity run"); !bound)
        return std::unexpected(std::move(bound.error()));
      std::vector<std::string> activity_ids;
      while (true) {
        const auto step = sqlite3_step(activities.get());
        if (step == SQLITE_DONE)
          break;
        if (step != SQLITE_ROW)
          return std::unexpected(sqlite_error(connection, "read cancellable activities"));
        auto id = required_text(activities.get(), 0, "activities.id");
        if (!id)
          return std::unexpected(std::move(id.error()));
        activity_ids.push_back(std::move(*id));
      }
      for (const auto& activity_id : activity_ids) {
        statement cancel_attempt;
        if (auto prepared = cancel_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET status = 'cancelled', error_class = 'cancelled', error_message = ?1,
    completed_at = ?2
WHERE activity_id = ?3 AND status = 'running'
)sql");
            !prepared)
          return std::unexpected(std::move(prepared.error()));
        if (auto bound = bind_text(connection, cancel_attempt.get(), 1, request.reason_, "bind activity cancellation reason");
            !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_bind_int64(cancel_attempt.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK)
          return std::unexpected(sqlite_error(connection, "bind attempt cancellation time"));
        if (auto bound = bind_text(connection, cancel_attempt.get(), 3, activity_id, "bind cancelled attempt activity"); !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_step(cancel_attempt.get()) != SQLITE_DONE)
          return std::unexpected(sqlite_error(connection, "cancel activity attempts"));
        statement cancel_activity;
        if (auto prepared = cancel_activity.prepare(connection, R"sql(
UPDATE activities
SET status = 'cancelled', error_json = json_object('reason', ?1),
    lease_generation = lease_generation + 1, lease_owner = NULL,
    lease_expires_at = NULL, heartbeat_at = NULL, next_attempt_at = NULL,
    completed_at = ?2
WHERE id = ?3 AND status NOT IN ('completed', 'failed', 'cancelled', 'abandoned')
)sql");
            !prepared)
          return std::unexpected(std::move(prepared.error()));
        if (auto bound = bind_text(connection, cancel_activity.get(), 1, request.reason_, "bind activity cancellation JSON");
            !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_bind_int64(cancel_activity.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK)
          return std::unexpected(sqlite_error(connection, "bind activity cancelled time"));
        if (auto bound = bind_text(connection, cancel_activity.get(), 3, activity_id, "bind cancelled activity"); !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_step(cancel_activity.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
          return std::unexpected(error(error_code::conflict, "activity changed during run cancellation"));
        if (auto inserted = append(run, "activity.cancelled", activity_id, activity_id); !inserted)
          return std::unexpected(std::move(inserted.error()));
      }

      // ADR-0022: a cancelled run's receive is closed; its inbox stays as a record.
      statement waits;
      if (auto prepared = waits.prepare(connection, R"sql(
UPDATE workflow_signal_waits SET status = 'cancelled', settled_at = ?2 WHERE run_id = ?1 AND status = 'open'
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, waits.get(), 1, run.id_, "bind cancelled wait run"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_bind_int64(waits.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK ||
          sqlite3_step(waits.get()) != SQLITE_DONE)
        return std::unexpected(sqlite_error(connection, "close a cancelled run's receive"));

      // ADR-0021: a cancelled run's sleeps never fire.
      statement sleeps;
      if (auto prepared = sleeps.prepare(connection, R"sql(
UPDATE durable_timers SET status = 'cancelled'
WHERE run_id = ?1 AND timer_type = 'workflow_sleep' AND status = 'pending'
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, sleeps.get(), 1, run.id_, "bind cancelled sleep run"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_step(sleeps.get()) != SQLITE_DONE)
        return std::unexpected(sqlite_error(connection, "cancel a run's sleeps"));

      statement timers;
      if (auto prepared = timers.prepare(connection, R"sql(
SELECT durable_timers.id, durable_timers.activity_id
FROM durable_timers
INNER JOIN activities ON activities.id = durable_timers.activity_id
WHERE activities.run_id = ?1 AND durable_timers.status = 'pending'
ORDER BY durable_timers.id
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, timers.get(), 1, run.id_, "bind cancellation timer run"); !bound)
        return std::unexpected(std::move(bound.error()));
      std::vector<std::pair<std::string, std::string>> timer_ids;
      while (true) {
        const auto step = sqlite3_step(timers.get());
        if (step == SQLITE_DONE)
          break;
        if (step != SQLITE_ROW)
          return std::unexpected(sqlite_error(connection, "read cancellable timers"));
        auto timer_id    = required_text(timers.get(), 0, "durable_timers.id");
        auto activity_id = required_text(timers.get(), 1, "durable_timers.activity_id");
        if (!timer_id || !activity_id)
          return std::unexpected(error(error_code::sqlite, "durable cancellation timer row is malformed"));
        timer_ids.emplace_back(std::move(*timer_id), std::move(*activity_id));
      }
      for (const auto& [timer_id, activity_id] : timer_ids) {
        statement cancel_timer;
        if (auto prepared = cancel_timer.prepare(connection, R"sql(
UPDATE durable_timers SET status = 'cancelled' WHERE id = ?1 AND status = 'pending'
)sql");
            !prepared)
          return std::unexpected(std::move(prepared.error()));
        if (auto bound = bind_text(connection, cancel_timer.get(), 1, timer_id, "bind cancelled timer"); !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_step(cancel_timer.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
          return std::unexpected(error(error_code::conflict, "durable timer changed during run cancellation"));
        if (auto inserted = append(run, "timer.cancelled", activity_id, timer_id); !inserted)
          return std::unexpected(std::move(inserted.error()));
      }

      statement pending_interactions;
      if (auto prepared = pending_interactions.prepare(connection, R"sql(
SELECT id FROM interactions
WHERE run_id = ?1 AND status = 'pending'
ORDER BY id
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, pending_interactions.get(), 1, run.id_, "bind cancellation interaction run"); !bound)
        return std::unexpected(std::move(bound.error()));
      std::vector<std::string> interaction_ids;
      while (true) {
        const auto step = sqlite3_step(pending_interactions.get());
        if (step == SQLITE_DONE)
          break;
        if (step != SQLITE_ROW)
          return std::unexpected(sqlite_error(connection, "read cancellable interactions"));
        auto id = required_text(pending_interactions.get(), 0, "interactions.id");
        if (!id)
          return std::unexpected(std::move(id.error()));
        interaction_ids.push_back(std::move(*id));
      }
      for (const auto& interaction_id : interaction_ids) {
        auto value = find_interaction(connection, interaction_id);
        if (!value || !*value)
          return std::unexpected(value ? error(error_code::sqlite, "pending interaction disappeared during cancellation")
                                       : std::move(value.error()));
        const auto terminal_sequence = run.last_event_sequence_ + 1U;
        statement  cancel_interaction;
        if (auto prepared = cancel_interaction.prepare(connection, R"sql(
UPDATE interactions
SET status = 'cancelled', terminal_event_sequence = ?1, resolved_at = ?2
WHERE id = ?3 AND status = 'pending'
)sql");
            !prepared)
          return std::unexpected(std::move(prepared.error()));
        auto sequence = sqlite_integer(terminal_sequence, "cancelled interaction sequence");
        if (!sequence || sqlite3_bind_int64(cancel_interaction.get(), 1, *sequence) != SQLITE_OK ||
            sqlite3_bind_int64(cancel_interaction.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK)
          return std::unexpected(sqlite_error(connection, "bind cancelled interaction values"));
        if (auto bound = bind_text(connection, cancel_interaction.get(), 3, interaction_id, "bind cancelled interaction"); !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_step(cancel_interaction.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
          return std::unexpected(error(error_code::conflict, "interaction changed during run cancellation"));
        (**value).status_                  = interaction_status::cancelled;
        (**value).terminal_event_sequence_ = terminal_sequence;
        (**value).resolved_at_             = request.requested_at_;
        auto event_values = request.event_factory_(run.id_, "interaction.cancelled", interaction_id, run.control_generation_,
                                                   run.cancellation_generation_);
        if (!event_values)
          return std::unexpected(std::move(event_values.error()));
        if (auto inserted = append_interaction_event(connection, **value, event_values->id_, "interaction.cancelled",
                                                     request.correlation_id_, request.requested_at_, terminal_sequence);
            !inserted)
          return std::unexpected(std::move(inserted.error()));
        run.last_event_sequence_ = terminal_sequence;
        high_watermarks[run.id_] = terminal_sequence;
      }
      if (auto inserted = append(run, "workflow.cancelled", std::nullopt, std::nullopt); !inserted)
        return std::unexpected(std::move(inserted.error()));
    }
  }

  workflow_repository workflows(*_database);
  auto                final_run = workflows.run(request.run_id_);
  if (!final_run || !*final_run)
    return std::unexpected(final_run ? error(error_code::sqlite, "controlled workflow run disappeared")
                                     : std::move(final_run.error()));
  const auto intent                  = (**final_run).control_intent_;
  const auto control_generation      = (**final_run).control_generation_;
  const auto cancellation_generation = (**final_run).cancellation_generation_;
  const auto quiesced = (**final_run).status_ == run_status::paused || (**final_run).status_ == run_status::cancelled;
  auto       result   = run_control_result{.run_                     = std::move(**final_run),
                                           .intent_                  = intent,
                                           .control_generation_      = control_generation,
                                           .cancellation_generation_ = cancellation_generation,
                                           .replayed_                = false,
                                           .achieved_state_          = achieved_state,
                                           .quiesced_                = quiesced};
  if (auto stored = store_control_outcome(connection, ledger->row_id_, request.operation_, result); !stored)
    return std::unexpected(std::move(stored.error()));
  if (auto completed = complete_engine_request(connection, ledger->row_id_, request.run_id_, std::nullopt, request.requested_at_);
      !completed)
    return std::unexpected(std::move(completed.error()));
  if (auto committed = transaction.commit("commit run control"); !committed)
    return std::unexpected(std::move(committed.error()));
  event_hook hook;
  {
    std::scoped_lock lock(_hook_mutex);
    hook = _hook;
  }
  if (hook)
    for (const auto& [run_id, sequence] : high_watermarks)
      hook(run_id, sequence);
  return result;
}

auto run_control_repository::quiesce(const run_quiescence_request& request) -> std::expected<std::size_t, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot quiesce a workflow run in a closed database"));
  if (!request.event_factory_)
    return std::unexpected(error(error_code::invalid_data, "run quiescence requires an event factory"));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin run quiescence"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto tree = load_control_tree(connection, request.run_id_);
  if (!tree)
    return std::unexpected(std::move(tree.error()));
  if (tree->empty())
    return std::unexpected(error(error_code::not_found, "controlled workflow run does not exist"));
  std::map<std::string, std::uint64_t> high_watermarks;
  std::size_t                          quiesced = 0;
  for (auto iterator = tree->rbegin(); iterator != tree->rend(); ++iterator) {
    auto& run = iterator->run_;
    if (run.control_intent_ != run_control_intent::pause || run.status_ == run_status::paused)
      continue;
    if (!request.evaluator_drained_run_ids_.contains(run.id_))
      continue;
    statement unsafe;
    if (auto prepared = unsafe.prepare(connection, R"sql(
SELECT 1
WHERE EXISTS (
  SELECT 1 FROM activities
  WHERE run_id = ?1 AND status IN ('running', 'reconciliation_required')
)
OR EXISTS (
  SELECT 1 FROM workflow_runs
  WHERE parent_run_id = ?1
    AND status NOT IN ('paused', 'completed', 'failed', 'cancelled', 'nondeterministic')
)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, unsafe.get(), 1, run.id_, "bind quiescence run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(unsafe.get()) == SQLITE_ROW)
      continue;
    statement update;
    if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'paused', updated_at = ?1
WHERE id = ?2 AND control_intent = 'pause' AND control_generation = ?3
  AND status NOT IN ('paused', 'completed', 'failed', 'cancelled', 'nondeterministic')
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    auto generation = sqlite_integer(run.control_generation_, "quiesced control generation");
    if (!generation)
      return std::unexpected(std::move(generation.error()));
    if (sqlite3_bind_int64(update.get(), 1, to_milliseconds(request.quiesced_at_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind quiescence time"));
    if (auto bound = bind_text(connection, update.get(), 2, run.id_, "bind quiesced run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(update.get(), 3, *generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
        sqlite3_changes(connection) != 1)
      return std::unexpected(error(error_code::conflict, "workflow run changed during quiescence"));
    run.status_     = run_status::paused;
    run.updated_at_ = request.quiesced_at_;
    auto values =
        request.event_factory_(run.id_, "workflow.paused", std::nullopt, run.control_generation_, run.cancellation_generation_);
    if (!values)
      return std::unexpected(std::move(values.error()));
    auto event = workflow_event{.id_                 = std::move(values->id_),
                                .run_id_             = run.id_,
                                .sequence_           = run.last_event_sequence_ + 1U,
                                .event_type_         = "workflow.paused",
                                .command_key_        = std::nullopt,
                                .activity_id_        = std::nullopt,
                                .interaction_id_     = std::nullopt,
                                .causation_event_id_ = std::nullopt,
                                .correlation_id_     = request.correlation_id_,
                                .payload_json_       = std::move(values->payload_json_),
                                .created_at_         = request.quiesced_at_};
    if (auto inserted = insert_event(connection, event); !inserted)
      return std::unexpected(std::move(inserted.error()));
    run.last_event_sequence_ = event.sequence_;
    high_watermarks[run.id_] = event.sequence_;
    ++quiesced;
  }
  if (auto committed = transaction.commit("commit run quiescence"); !committed)
    return std::unexpected(std::move(committed.error()));
  event_hook hook;
  {
    std::scoped_lock lock(_hook_mutex);
    hook = _hook;
  }
  if (hook)
    for (const auto& [run_id, sequence] : high_watermarks)
      hook(run_id, sequence);
  return quiesced;
}

auto run_control_repository::probe() const -> std::expected<void, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot probe run control in a closed database"));
  statement query;
  if (auto prepared =
          query.prepare(_database->native_handle(), "SELECT control_intent, control_generation, cancellation_generation "
                                                    "FROM workflow_runs LIMIT 0");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_step(query.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(_database->native_handle(), "probe run-control schema"));
  return {};
}

auto run_control_repository::controlled_runs() const -> std::expected<std::vector<controlled_run>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot scan control intent in a closed database"));
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
WITH RECURSIVE depths(id, depth) AS (
  SELECT id, 0 FROM workflow_runs WHERE parent_run_id IS NULL
  UNION ALL
  SELECT child.id, depths.depth + 1
  FROM workflow_runs AS child
  INNER JOIN depths ON child.parent_run_id = depths.id
)
SELECT run.id, run.definition_id, run.parent_run_id, run.root_run_id,
       run.continued_from_run_id, run.history_generation,
       run.parent_command_key, run.status, run.input_json, run.result_json,
       run.error_json, run.policy_snapshot_json, run.budget_snapshot_json,
       run.auto_resume, run.control_intent, run.control_generation,
       run.control_origin_run_id, run.control_requested_at,
       run.cancellation_generation, run.replay_count, run.resume_count,
       run.last_event_sequence, run.started_at, run.suspended_at,
       run.completed_at, run.created_at, run.updated_at, depths.depth
FROM workflow_runs AS run
INNER JOIN depths ON depths.id = run.id
WHERE run.control_intent IS NOT NULL
ORDER BY run.root_run_id, depths.depth, run.id
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  std::vector<controlled_run> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return result;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "scan controlled workflow runs"));
    auto run = read_run_row(query.get());
    if (!run)
      return std::unexpected(std::move(run.error()));
    result.push_back({.run_ = std::move(*run), .depth_ = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 27))});
  }
}

auto run_control_repository::clear_event_hook() noexcept -> void {
  std::scoped_lock lock(_hook_mutex);
  _hook = {};
}

auto run_control_repository::add_owner(const new_run_owner& owner) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot add a run owner in a closed database"));
  }
  if (owner.run_id_.empty() || owner.principal_.empty() || owner.lineage_kind_.empty() ||
      (owner.lineage_ref_ && owner.lineage_ref_->empty())) {
    return std::unexpected(error(error_code::invalid_data,
                                 "a run owner needs a run, a principal, a lineage kind, and a non-empty ref when it has one"));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin run owner"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO run_owners (run_id, principal, lineage_kind, lineage_ref, created_at)
VALUES (?1, ?2, ?3, ?4, ?5)
ON CONFLICT DO NOTHING
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  for (auto const& [index, text] : std::array{
           std::pair{1, std::string_view{owner.run_id_}},
           std::pair{2, std::string_view{owner.principal_}},
           std::pair{3, std::string_view{owner.lineage_kind_}},
       }) {
    if (auto bound = bind_text(connection, insert.get(), index, text, "bind run owner"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (auto bound = bind_optional_text(connection, insert.get(), 4, owner.lineage_ref_, "bind run owner lineage"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert.get(), 5, to_milliseconds(owner.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert run owner"));
  }
  return transaction.commit("commit run owner");
}

} // namespace centurion::engine::store
