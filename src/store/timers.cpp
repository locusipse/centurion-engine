/// @file
/// @brief Implements durable timers from `workflow.sleep` (ADR-0021): recording one and firing what is due.
module;

#include <sqlite3.h>

module centurion.engine.store;

import std;
import :detail;

namespace centurion::engine::store {

using namespace detail;
using namespace sqlite;

namespace {

// The `timer.scheduled` payload's kind and the name of its requested time (ADR-0021).
auto kind_name(timer_kind kind) -> std::string_view {
  return kind == timer_kind::sleep ? "sleep" : "until";
}

auto requested_name(timer_kind kind) -> std::string_view {
  return kind == timer_kind::sleep ? "duration_ms" : "until_ms";
}

} // namespace

auto workflow_repository::request_timer(const request_timer_request& request) -> std::expected<workflow_run, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot record a timer in a closed database"));
  if (request.command_key_.empty() || request.command_key_.size() > 256U || request.requested_ms_ < 0)
    return std::unexpected(error(error_code::invalid_data, "a timer needs a command key of 1 to 256 bytes and a "
                                                           "non-negative time"));
  auto expected_sequence = sqlite_integer(request.expected_sequence_, "expected workflow sequence");
  if (!expected_sequence)
    return std::unexpected(std::move(expected_sequence.error()));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin timer request"); !begun)
    return std::unexpected(std::move(begun.error()));

  statement update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'waiting_timer', replay_count = replay_count + 1, updated_at = ?1
WHERE id = ?2 AND status = 'running' AND last_event_sequence = ?3 AND control_intent IS NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.created_at_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind timer request time"));
  if (auto bound = bind_text(connection, update_run.get(), 2, request.run_id_, "bind timer run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update_run.get(), 3, *expected_sequence) != SQLITE_OK || sqlite3_step(update_run.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "move a run to waiting_timer"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "workflow run changed before its timer was recorded"));

  statement timer;
  if (auto prepared = timer.prepare(connection, R"sql(
INSERT INTO durable_timers (id, activity_id, run_id, command_key, timer_type, fire_at, status, created_at)
VALUES (?1, NULL, ?2, ?3, 'workflow_sleep', ?4, 'pending', ?5)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, timer.get(), 1, request.timer_id_, "bind timer id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, timer.get(), 2, request.run_id_, "bind timer run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, timer.get(), 3, request.command_key_, "bind timer key"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(timer.get(), 4, to_milliseconds(request.fire_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(timer.get(), 5, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(timer.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert durable timer"));

  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.run_id_,
      .sequence_           = request.expected_sequence_ + 1U,
      .event_type_         = "timer.scheduled",
      .command_key_        = request.command_key_,
      .activity_id_        = std::nullopt,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = std::format(R"json({{"command_key":{},"{}":{},"fire_at":{},"kind":"{}","schema_version":1}})json",
                                         json_string_literal(request.command_key_), requested_name(request.kind_),
                                         request.requested_ms_, to_milliseconds(request.fire_at_), kind_name(request.kind_)),
      .created_at_         = request.created_at_,
  };
  if (auto inserted = insert_event(connection, event); !inserted)
    return std::unexpected(std::move(inserted.error()));
  if (auto committed = transaction.commit("commit timer request"); !committed)
    return std::unexpected(std::move(committed.error()));
  _notify(request.run_id_, event.sequence_);
  auto updated = run(request.run_id_);
  if (!updated)
    return std::unexpected(std::move(updated.error()));
  if (!*updated)
    return std::unexpected(error(error_code::sqlite, "a run waiting on a timer cannot be read back"));
  return std::move(**updated);
}

auto workflow_repository::fire_due_sleeps(timestamp now, const std::function<std::string()>& new_event_id)
    -> std::expected<std::size_t, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot fire timers in a closed database"));
  auto*     connection = _database->native_handle();
  statement due;
  if (auto prepared = due.prepare(connection, R"sql(
SELECT durable_timers.id, durable_timers.run_id, durable_timers.command_key
FROM durable_timers
INNER JOIN workflow_runs ON workflow_runs.id = durable_timers.run_id
WHERE durable_timers.timer_type = 'workflow_sleep' AND durable_timers.status = 'pending' AND durable_timers.fire_at <= ?1
  AND workflow_runs.status = 'waiting_timer' AND workflow_runs.control_intent IS NULL
ORDER BY durable_timers.fire_at, durable_timers.id
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(due.get(), 1, to_milliseconds(now)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind timer scan time"));
  std::vector<std::array<std::string, 3>> timers;
  while (true) {
    const auto step = sqlite3_step(due.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read due timers"));
    auto id      = required_text(due.get(), 0, "durable_timers.id");
    auto run_id  = required_text(due.get(), 1, "durable_timers.run_id");
    auto command = required_text(due.get(), 2, "durable_timers.command_key");
    if (!id || !run_id || !command)
      return std::unexpected(error(error_code::sqlite, "due timer row is malformed"));
    timers.push_back({std::move(*id), std::move(*run_id), std::move(*command)});
  }
  sqlite3_reset(due.get());

  std::size_t fired = 0;
  for (auto const& [timer_id, run_id, command_key] : timers) {
    writer_transaction transaction(connection);
    if (auto begun = transaction.begin("begin timer firing"); !begun)
      return std::unexpected(std::move(begun.error()));
    // Fenced on the run still waiting, with no control intent: a pause or cancel that landed since the scan wins.
    statement current;
    if (auto prepared = current.prepare(connection, R"sql(
SELECT last_event_sequence FROM workflow_runs WHERE id = ?1 AND status = 'waiting_timer' AND control_intent IS NULL
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, current.get(), 1, run_id, "bind timer run"); !bound)
      return std::unexpected(std::move(bound.error()));
    const auto found = sqlite3_step(current.get());
    if (found == SQLITE_DONE)
      continue;
    if (found != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read a timer's run"));
    const auto sequence = sqlite3_column_int64(current.get(), 0);
    statement  mark;
    if (auto prepared = mark.prepare(connection, R"sql(
UPDATE durable_timers SET status = 'fired', fired_at = ?1 WHERE id = ?2 AND status = 'pending'
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (sqlite3_bind_int64(mark.get(), 1, to_milliseconds(now)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind timer fire time"));
    if (auto bound = bind_text(connection, mark.get(), 2, timer_id, "bind fired timer"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(mark.get()) != SQLITE_DONE)
      return std::unexpected(sqlite_error(connection, "fire a timer"));
    if (sqlite3_changes(connection) != 1)
      continue;
    statement wake;
    if (auto prepared = wake.prepare(connection, R"sql(
UPDATE workflow_runs SET status = 'runnable', updated_at = ?1
WHERE id = ?2 AND status = 'waiting_timer' AND last_event_sequence = ?3 AND control_intent IS NULL
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (sqlite3_bind_int64(wake.get(), 1, to_milliseconds(now)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind timer wake time"));
    if (auto bound = bind_text(connection, wake.get(), 2, run_id, "bind woken run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(wake.get(), 3, sequence) != SQLITE_OK || sqlite3_step(wake.get()) != SQLITE_DONE)
      return std::unexpected(sqlite_error(connection, "wake a run from its timer"));
    if (sqlite3_changes(connection) != 1)
      return std::unexpected(error(error_code::conflict, "workflow run changed while its timer fired"));
    auto event = workflow_event{
        .id_                 = new_event_id(),
        .run_id_             = run_id,
        .sequence_           = static_cast<std::uint64_t>(sequence) + 1U,
        .event_type_         = "timer.fired",
        .command_key_        = command_key,
        .activity_id_        = std::nullopt,
        .interaction_id_     = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run_id,
        .payload_json_       = std::format(R"json({{"command_key":{},"fired_at":{},"schema_version":1}})json",
                                           json_string_literal(command_key), to_milliseconds(now)),
        .created_at_         = now,
    };
    if (auto inserted = insert_event(connection, event); !inserted)
      return std::unexpected(std::move(inserted.error()));
    if (auto committed = transaction.commit("commit timer firing"); !committed)
      return std::unexpected(std::move(committed.error()));
    _notify(run_id, event.sequence_);
    ++fired;
  }
  return fired;
}

} // namespace centurion::engine::store
