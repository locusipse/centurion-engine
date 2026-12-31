/// @file
/// @brief Implements the activity repository: scheduling, leases, attempts, timers, contracts and effect evidence.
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

// Fails every activity @p scan finds (id, run id, command key, run's last sequence; `?1` is now), from one of
// @p statuses, with @p error_json, wakes its run and appends `activity.failed`. Used for activity timeouts and for
// parks whose deadline passed. Returns the runs and sequences to notify once committed.
auto fail_due_activities(sqlite3* connection, std::string_view scan, std::string_view statuses, std::string_view error_json,
                         timestamp now, const std::function<std::string()>& new_event_id)
    -> std::expected<std::vector<std::pair<std::string, std::uint64_t>>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, scan); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(query.get(), 1, to_milliseconds(now)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind due activity scan time"));
  }
  struct expired {
    std::string  id_;
    std::string  run_id_;
    std::string  command_key_;
    std::int64_t sequence_;
  };
  std::vector<expired> due;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read due activities"));
    }
    auto id      = required_text(query.get(), 0, "activities.id");
    auto run_id  = required_text(query.get(), 1, "activities.run_id");
    auto command = required_text(query.get(), 2, "activities.command_key");
    if (!id || !run_id || !command) {
      return std::unexpected(error(error_code::sqlite, "due activity row is malformed"));
    }
    due.push_back({std::move(*id), std::move(*run_id), std::move(*command), sqlite3_column_int64(query.get(), 3)});
  }

  const auto fail_activity =
      std::format(R"sql(UPDATE activities SET status = 'failed', error_json = ?2, next_attempt_at = NULL, completed_at = ?3
WHERE id = ?1 AND status IN ({}))sql",
                  statuses);
  std::vector<std::pair<std::string, std::uint64_t>> notified;
  for (auto const& activity : due) {
    for (auto const sql :
         {std::string_view{
              R"sql(UPDATE durable_timers SET status = 'cancelled' WHERE activity_id = ?1 AND status = 'pending')sql"},
          std::string_view{fail_activity}, std::string_view{R"sql(UPDATE workflow_runs SET status = 'runnable', updated_at = ?3
WHERE id = (SELECT run_id FROM activities WHERE id = ?1) AND status = 'waiting_activity' AND control_intent IS NULL)sql"}}) {
      statement update;
      if (auto prepared = update.prepare(connection, sql); !prepared) {
        return std::unexpected(std::move(prepared.error()));
      }
      const auto parameters = sqlite3_bind_parameter_count(update.get());
      if (auto bound = bind_text(connection, update.get(), 1, activity.id_, "bind due activity"); !bound) {
        return std::unexpected(std::move(bound.error()));
      }
      if (parameters >= 2) {
        if (auto bound = bind_text(connection, update.get(), 2, error_json, "bind due activity error"); !bound) {
          return std::unexpected(std::move(bound.error()));
        }
      }
      if (parameters >= 3 && sqlite3_bind_int64(update.get(), 3, to_milliseconds(now)) != SQLITE_OK) {
        return std::unexpected(sqlite_error(connection, "bind due activity time"));
      }
      if (sqlite3_step(update.get()) != SQLITE_DONE) {
        return std::unexpected(sqlite_error(connection, "fail a due activity"));
      }
      if (parameters >= 2 && sqlite3_changes(connection) != 1) {
        return std::unexpected(error(error_code::conflict, "activity changed while it was failed for its deadline"));
      }
    }
    auto event = workflow_event{
        .id_                 = new_event_id(),
        .run_id_             = activity.run_id_,
        .sequence_           = static_cast<std::uint64_t>(activity.sequence_) + 1U,
        .event_type_         = "activity.failed",
        .command_key_        = activity.command_key_,
        .activity_id_        = activity.id_,
        .interaction_id_     = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = activity.run_id_,
        .payload_json_ = std::format(R"json({{"schema_version":1,"activity_id":"{}","error":{}}})json", activity.id_, error_json),
        .created_at_   = now,
    };
    if (auto inserted = insert_event(connection, event); !inserted) {
      return std::unexpected(std::move(inserted.error()));
    }
    notified.emplace_back(activity.run_id_, event.sequence_);
  }
  return notified;
}

// Records what @p request's worker serves, which of it it has room for (the types whose limit it doesn't already run),
// and the bytes it reserves, so that the queue judges a request as this worker's claim will. Only where there are pools,
// and only when it changed or is half way to expiring, so an idle claim writes nothing.
auto offer_pool_worker(sqlite3* connection, const claim_activity_request& request) -> std::expected<void, error> {
  statement offer;
  if (auto prepared = offer.prepare(connection, R"sql(
INSERT INTO pool_workers (worker_id, served_json, room_json, contracts_json, result_bytes, evidence_bytes, expires_at)
SELECT ?1, ?2,
       (SELECT json_group_array(json(served.value)) FROM json_each(?2) AS served
        WHERE json_extract(served.value, '$[2]') IS NULL
           OR (SELECT count(*) FROM activities AS held
               WHERE held.status = 'running' AND held.lease_owner = ?1
                 AND held.activity_type = json_extract(served.value, '$[0]')) < json_extract(served.value, '$[2]')),
       ?3, ?6, ?7, ?4
WHERE EXISTS (SELECT 1 FROM resource_pools)
ON CONFLICT (worker_id) DO UPDATE SET
  served_json = excluded.served_json, room_json = excluded.room_json, contracts_json = excluded.contracts_json,
  result_bytes = excluded.result_bytes, evidence_bytes = excluded.evidence_bytes, expires_at = excluded.expires_at
WHERE served_json IS NOT excluded.served_json OR room_json IS NOT excluded.room_json
  OR contracts_json IS NOT excluded.contracts_json OR result_bytes IS NOT excluded.result_bytes
  OR evidence_bytes IS NOT excluded.evidence_bytes OR expires_at < ?5
)sql");
      !prepared) {
    return prepared;
  }
  auto const served    = served_array(request.served_);
  auto const contracts = contract_id_array(request.resolvable_contracts_);
  for (auto const& [index, text] : {std::pair{1, std::string_view{request.worker_id_}}, std::pair{2, std::string_view{served}},
                                    std::pair{3, std::string_view{contracts}}}) {
    if (auto bound = bind_text(connection, offer.get(), index, text, "bind a pool worker"); !bound) {
      return bound;
    }
  }
  for (auto const& [index, value] :
       {std::pair{6, request.result_bytes_reservation_}, std::pair{7, request.evidence_bytes_reservation_}}) {
    auto const bound = value ? sqlite3_bind_int64(offer.get(), index, static_cast<sqlite3_int64>(*value))
                             : sqlite3_bind_null(offer.get(), index);
    if (bound != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind a pool worker's reservation"));
    }
  }
  auto const half = request.now_ + (request.lease_expires_at_ - request.now_) / 2;
  if (sqlite3_bind_int64(offer.get(), 4, to_milliseconds(request.lease_expires_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(offer.get(), 5, to_milliseconds(half)) != SQLITE_OK || sqlite3_step(offer.get()) != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "record a pool worker"));
  }
  return {};
}

auto keep_pool_worker(sqlite3* connection, std::string_view worker_id, timestamp until) -> std::expected<void, error> {
  statement keep;
  if (auto prepared = keep.prepare(connection, "UPDATE pool_workers SET expires_at = ?1 WHERE worker_id = ?2"); !prepared) {
    return prepared;
  }
  if (auto bound = bind_text(connection, keep.get(), 2, worker_id, "bind a pool worker"); !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(keep.get(), 1, to_milliseconds(until)) != SQLITE_OK || sqlite3_step(keep.get()) != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "keep a pool worker"));
  }
  return {};
}

// The refusal for an activity that asks more of a pool than it has, or nothing.
auto oversized_use(sqlite3* connection, std::string_view activity_id) -> std::expected<std::optional<budget_refusal>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT coalesce(pool.capacity, 0)
FROM pool_requests AS request
INNER JOIN pool_request_slots AS slot ON slot.position = request.position
LEFT JOIN resource_pools AS pool ON pool.name = slot.pool
WHERE request.activity_id = ?1 AND request.state <> 'released' AND request.state = 'waiting'
  AND slot.slots > coalesce(pool.capacity, 0)
LIMIT 1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, activity_id, "bind activity for its pools"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto const step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<budget_refusal>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read an activity's pools"));
  }
  return std::optional{budget_refusal{.code_    = "resource_exhausted",
                                      .ceiling_ = "pool_capacity",
                                      .limit_   = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 0))}};
}

// Gives the claimed attempt the slots its activity asks for, in the claim's transaction, and only while every pool
// still has them: no more is ever held than a pool's capacity. False when they are not free.
auto take_pool_slots(sqlite3* connection, std::string_view activity_id, std::string_view attempt_id, timestamp now)
    -> std::expected<bool, error> {
  statement find;
  if (auto prepared = find.prepare(
          connection, "SELECT position FROM pool_requests WHERE activity_id = ?1 AND state <> 'released' AND state = 'waiting'");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, find.get(), 1, activity_id, "bind activity for its slots"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto const found = sqlite3_step(find.get());
  if (found == SQLITE_DONE) {
    return true; // it uses no pool
  }
  if (found != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read an activity's slots"));
  }
  auto const position = sqlite3_column_int64(find.get(), 0);
  statement  take;
  if (auto prepared = take.prepare(connection, R"sql(
UPDATE pool_requests
SET state = 'held', attempt_id = ?1, granted_at = ?2,
    waited_ms = waited_ms + max(0, ?2 - coalesce(blocked_since, ?2)), blocked_since = NULL
WHERE position = ?3 AND NOT EXISTS (
  SELECT 1 FROM pool_request_slots AS asked
  LEFT JOIN resource_pools AS pool ON pool.name = asked.pool
  WHERE asked.position = ?3 AND asked.slots + coalesce((
    SELECT sum(other.slots) FROM pool_request_slots AS other
    INNER JOIN pool_requests AS holder ON holder.position = other.position
    WHERE holder.state = 'held' AND other.pool = asked.pool), 0) > coalesce(pool.capacity, 0))
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, take.get(), 1, attempt_id, "bind the attempt taking slots"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(take.get(), 2, to_milliseconds(now)) != SQLITE_OK ||
      sqlite3_bind_int64(take.get(), 3, position) != SQLITE_OK || sqlite3_step(take.get()) != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "take pool slots"));
  }
  if (sqlite3_changes(connection) != 1) {
    return false;
  }
  observe_pool_grant(connection, position, "activity", now);
  return true;
}

} // namespace

activity_repository::activity_repository(database& target, event_hook hook) noexcept
    : _database(std::addressof(target)), _hook(std::move(hook)) {
}

auto activity_repository::find(std::string_view id) const -> std::expected<std::optional<activity>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read an activity from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, run_id, command_key, activity_type, effect_class, idempotency_key,
       reconciliation_policy_json, late_result_policy_json, status, input_json,
       input_sha256, result_json, error_json, retry_policy_json, timeout_at,
       next_attempt_at, lease_owner, lease_expires_at, heartbeat_at,
       lease_generation, cancellation_generation, attempt_count, created_at,
       started_at, completed_at, contract_id
FROM activities
WHERE id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind activity lookup id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto result = sqlite3_step(query.get());
  if (result == SQLITE_DONE) {
    return std::optional<activity>{};
  }
  if (result != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read activity"));
  }
  auto record = read_activity_row(query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<activity>{std::move(*record)};
}

auto activity_repository::attempts(std::string_view activity_id) const -> std::expected<std::vector<activity_attempt>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read activity attempts from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, activity_id, ordinal, worker_id, lease_generation, dispatch_state,
       status, error_class, error_message, retry_after_at, started_at,
       heartbeat_at, completed_at
FROM activity_attempts
WHERE activity_id = ?1
ORDER BY ordinal
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, activity_id, "bind activity attempt parent id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<activity_attempt> records;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read activity attempts"));
    }
    auto record = read_attempt_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    records.push_back(std::move(*record));
  }
  return records;
}

auto activity_repository::timers(std::string_view activity_id) const -> std::expected<std::vector<durable_timer>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read durable timers from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, activity_id, fire_at, status, created_at, fired_at
FROM durable_timers
WHERE activity_id = ?1
ORDER BY created_at, id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, activity_id, "bind durable timer activity id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<durable_timer> records;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read durable timers"));
    }
    auto record = read_timer_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    records.push_back(std::move(*record));
  }
  return records;
}

auto activity_repository::schedule(const schedule_activity_request& request) -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot schedule an activity in a closed database"));
  }
  if (request.expected_run_status_ != run_status::running) {
    return std::unexpected(error(error_code::invalid_state, "sequential activity scheduling requires a running workflow"));
  }
  auto expected_sequence = sqlite_integer(request.expected_run_sequence_, "expected workflow event sequence");
  if (!expected_sequence) {
    return std::unexpected(std::move(expected_sequence.error()));
  }
  auto* connection = _database->native_handle();
  if (auto valid = validate_canonical_json_value(connection, request.input_json_, request.input_json_.size(), "activity input");
      !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity scheduling"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }

  statement replay_query;
  if (auto prepared = replay_query.prepare(connection, R"sql(
SELECT id, run_id, command_key, activity_type, effect_class, idempotency_key,
       reconciliation_policy_json, late_result_policy_json, status, input_json,
       input_sha256, result_json, error_json, retry_policy_json, timeout_at,
       next_attempt_at, lease_owner, lease_expires_at, heartbeat_at,
       lease_generation, cancellation_generation, attempt_count, created_at,
       started_at, completed_at, contract_id
FROM activities
WHERE run_id = ?1 AND command_key = ?2
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, replay_query.get(), 1, request.run_id_, "bind scheduled activity run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, replay_query.get(), 2, request.command_key_, "bind scheduled activity command key");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  const auto replay_result = sqlite3_step(replay_query.get());
  if (replay_result == SQLITE_ROW) {
    auto existing = read_activity_row(replay_query.get());
    rollback(connection);
    if (!existing) {
      return std::unexpected(std::move(existing.error()));
    }
    if (existing->id_ != request.id_ || existing->activity_type_ != request.activity_type_ ||
        existing->effect_ != request.effect_ || existing->idempotency_key_ != request.idempotency_key_ ||
        existing->reconciliation_policy_json_ != request.reconciliation_policy_json_ ||
        existing->late_result_policy_json_ != request.late_result_policy_json_ ||
        existing->input_sha256_ != request.input_sha256_ || existing->retry_policy_json_ != request.retry_policy_json_ ||
        (request.timeout_at_ && existing->timeout_at_ != request.timeout_at_)) {
      return std::unexpected(error(error_code::conflict, "activity command replay does not match durable intent"));
    }
    return std::move(*existing);
  }
  if (replay_result != SQLITE_DONE) {
    auto failure = sqlite_error(connection, "read replay activity command");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }

  workflow_repository runs(*_database);
  auto                run = runs.run(request.run_id_);
  if (!run) {
    rollback(connection);
    return std::unexpected(std::move(run.error()));
  }
  if (!*run) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, "scheduling workflow run does not exist"));
  }
  if ((**run).status_ != request.expected_run_status_ || (**run).last_event_sequence_ != request.expected_run_sequence_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run state or sequence changed before activity scheduling"));
  }
  if ((**run).control_intent_) {
    rollback(connection);
    return std::unexpected(error(error_code::invalid_state, "workflow control intent prevents activity scheduling"));
  }

  auto refusal = pool_use_refusal(connection, request.run_id_, request.retry_policy_json_);
  if (!refusal || *refusal) {
    rollback(connection);
    return std::unexpected(!refusal ? std::move(refusal.error()) : error(error_code::invalid_data, std::move(**refusal)));
  }

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO activities (
    id, run_id, command_key, activity_type, effect_class, idempotency_key,
    reconciliation_policy_json, late_result_policy_json, status, input_json,
    input_sha256, retry_policy_json, timeout_at, cancellation_generation,
    created_at, contract_id
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 'pending', ?9, ?10, ?11, ?12, ?13, ?14, ?15)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  auto*      value         = insert.get();
  const auto bind_required = [connection, value](int index, std::string_view text, std::string_view context) {
    return bind_text(connection, value, index, text, context);
  };
  const std::array required_values{
      std::tuple{1, std::string_view(request.id_), std::string_view("bind activity id")},
      std::tuple{2, std::string_view(request.run_id_), std::string_view("bind activity run id")},
      std::tuple{3, std::string_view(request.command_key_), std::string_view("bind activity command key")},
      std::tuple{4, std::string_view(request.activity_type_), std::string_view("bind activity type")},
      std::tuple{5, effect_name(request.effect_), std::string_view("bind activity effect class")},
      std::tuple{7, std::string_view(request.reconciliation_policy_json_), std::string_view("bind reconciliation policy")},
      std::tuple{8, std::string_view(request.late_result_policy_json_), std::string_view("bind late-result policy")},
      std::tuple{9, std::string_view(request.input_json_), std::string_view("bind activity input")},
      std::tuple{10, std::string_view(request.input_sha256_), std::string_view("bind activity input hash")},
      std::tuple{11, std::string_view(request.retry_policy_json_), std::string_view("bind activity retry policy")},
  };
  for (const auto& [index, text, context] : required_values) {
    if (auto bound = bind_required(index, text, context); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (auto bound = bind_optional_text(connection, value, 6, request.idempotency_key_, "bind activity idempotency key"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  // A call's `timeout_ms` becomes the activity's deadline, counted from when it is scheduled.
  auto timeout_at = request.timeout_at_;
  if (!timeout_at) {
    if (auto policy = parse_call_policy(request.retry_policy_json_); policy && policy->timeout_)
      timeout_at = request.created_at_ + *policy->timeout_;
  }
  if (auto bound = bind_optional_timestamp(connection, value, 12, timeout_at, "bind activity timeout"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  auto cancellation_generation = sqlite_integer((**run).cancellation_generation_, "scheduled activity cancellation generation");
  if (!cancellation_generation) {
    rollback(connection);
    return std::unexpected(std::move(cancellation_generation.error()));
  }
  if (auto bound = bind_optional_text(connection, value, 15, request.contract_id_, "bind activity contract reference"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(value, 13, *cancellation_generation) != SQLITE_OK ||
      sqlite3_bind_int64(value, 14, to_milliseconds(request.created_at_)) != SQLITE_OK || sqlite3_step(value) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "insert activity");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }

  statement update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'waiting_activity', replay_count = replay_count + 1, updated_at = ?1
WHERE id = ?2 AND status = 'running' AND last_event_sequence = ?3
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.created_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity scheduling timestamp"));
  }
  if (auto bound = bind_text(connection, update_run.get(), 2, request.run_id_, "bind activity scheduling run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 3, *expected_sequence) != SQLITE_OK || sqlite3_step(update_run.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run changed during activity scheduling"));
  }

  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.run_id_,
      .sequence_           = request.expected_run_sequence_ + 1,
      .event_type_         = "activity.scheduled",
      .command_key_        = request.command_key_,
      .activity_id_        = request.id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.event_payload_json_,
      .created_at_         = request.created_at_,
  };
  if (auto inserted_event = insert_event(connection, event); !inserted_event) {
    auto failure = std::move(inserted_event.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  // Its wait for a slot, if it has one, begins now.
  if (auto queue = settle_pool_queue(connection, request.created_at_); !queue) {
    rollback(connection);
    return std::unexpected(std::move(queue.error()));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity scheduling"); !committed) {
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
      snap(request.run_id_, request.expected_run_sequence_ + 1U);
    }
  }
  auto scheduled = find(request.id_);
  if (!scheduled) {
    return std::unexpected(std::move(scheduled.error()));
  }
  if (!*scheduled) {
    return std::unexpected(error(error_code::sqlite, "scheduled activity cannot be read back"));
  }
  return std::move(**scheduled);
}

namespace {

// Selects the row of a frozen tuple, its members bound as `bind_contract` binds them from index 1.
constexpr std::string_view contract_of_identity = R"sql({}
WHERE qualified_name = ?1 AND input_schema_digest = ?2 AND result_schema_digest = ?3
  AND result_nullable = ?4 AND effect_class = ?5 AND required_capabilities_json = ?6
  AND max_concurrent_attempts = ?7
)sql";

auto bind_contract(sqlite3* connection, sqlite3_stmt* target, int first, const activity_contract_identity& identity)
    -> std::expected<void, error> {
  const std::array texts{
      std::tuple{first, std::string_view(identity.qualified_name_), std::string_view("bind contract name")},
      std::tuple{first + 1, std::string_view(identity.input_schema_digest_), std::string_view("bind contract input digest")},
      std::tuple{first + 2, std::string_view(identity.result_schema_digest_), std::string_view("bind contract result digest")},
      std::tuple{first + 4, effect_name(identity.effect_), std::string_view("bind contract effect class")},
      std::tuple{first + 5, std::string_view(identity.required_capabilities_json_),
                 std::string_view("bind contract capabilities")},
  };
  for (const auto& [index, text, context] : texts) {
    if (auto bound = bind_text(connection, target, index, text, context); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  auto ceiling = sqlite_integer(identity.max_concurrent_attempts_, "contract concurrency ceiling");
  if (!ceiling) {
    return std::unexpected(std::move(ceiling.error()));
  }
  if (sqlite3_bind_int64(target, first + 3, identity.result_nullable_ ? 1 : 0) != SQLITE_OK ||
      sqlite3_bind_int64(target, first + 6, *ceiling) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind activity contract identity"));
  }
  return {};
}

} // namespace

auto activity_repository::record_contract(const record_activity_contract_request& request)
    -> std::expected<activity_contract, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot record an activity contract in a closed database"));
  }
  if (auto valid = validate_contract(request.identity_); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity contract record"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }

  statement existing;
  if (auto prepared = existing.prepare(connection, std::format(contract_of_identity, contract_columns)); !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_contract(connection, existing.get(), 1, request.identity_); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  const auto found = sqlite3_step(existing.get());
  if (found == SQLITE_ROW) {
    auto recorded = read_contract_row(existing.get());
    if (!recorded) {
      rollback(connection);
      return std::unexpected(std::move(recorded.error()));
    }
    if (auto committed = execute_sql(connection, "COMMIT", "commit activity contract lookup"); !committed) {
      rollback(connection);
      return std::unexpected(std::move(committed.error()));
    }
    return std::move(*recorded);
  }
  if (found != SQLITE_DONE) {
    auto failure = sqlite_error(connection, "select existing activity contract");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO activity_contracts (
    id, contract_namespace, contract_name, contract_version, qualified_name,
    input_schema_digest, result_schema_digest, result_nullable, effect_class,
    required_capabilities_json, max_concurrent_attempts, recorded_at
) VALUES (?8, ?9, ?10, ?11, ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?12)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_contract(connection, insert.get(), 1, request.identity_); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  const std::array identity_texts{
      std::tuple{8, std::string_view(request.id_), std::string_view("bind contract id")},
      std::tuple{9, std::string_view(request.identity_.namespace_), std::string_view("bind contract namespace")},
      std::tuple{10, std::string_view(request.identity_.name_), std::string_view("bind contract activity name")},
  };
  for (const auto& [index, text, context] : identity_texts) {
    if (auto bound = bind_text(connection, insert.get(), index, text, context); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(insert.get(), 11, static_cast<std::int64_t>(request.identity_.version_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 12, to_milliseconds(request.recorded_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "insert activity contract");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity contract record"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  return activity_contract{.id_ = request.id_, .identity_ = request.identity_, .recorded_at_ = request.recorded_at_};
}

auto activity_repository::find_contract(std::string_view id) const -> std::expected<std::optional<activity_contract>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read an activity contract from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, std::format("{}WHERE id = ?1\n", contract_columns)); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind activity contract id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto result = sqlite3_step(query.get());
  if (result == SQLITE_DONE) {
    return std::optional<activity_contract>{};
  }
  if (result != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "select activity contract"));
  }
  auto recorded = read_contract_row(query.get());
  if (!recorded) {
    return std::unexpected(std::move(recorded.error()));
  }
  return std::optional{std::move(*recorded)};
}

auto activity_repository::find_contract_id(const activity_contract_identity& identity) const
    -> std::expected<std::optional<std::string>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a closed database"));
  }
  if (auto valid = validate_contract(identity); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, std::format(contract_of_identity, contract_columns)); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_contract(connection, query.get(), 1, identity); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto found = sqlite3_step(query.get());
  if (found == SQLITE_DONE) {
    return std::optional<std::string>{};
  }
  if (found != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "select existing activity contract"));
  }
  auto recorded = read_contract_row(query.get());
  if (!recorded) {
    return std::unexpected(std::move(recorded.error()));
  }
  return std::optional{std::move(recorded->id_)};
}

auto activity_repository::unavailable_contracts(const std::vector<std::string>& resolvable_contract_ids) const
    -> std::expected<std::vector<unavailable_activity_contract>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot inspect activity contracts in a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT contract.id, contract.contract_namespace, contract.contract_name, contract.contract_version,
       contract.qualified_name, contract.input_schema_digest, contract.result_schema_digest,
       contract.result_nullable, contract.effect_class, contract.required_capabilities_json,
       contract.max_concurrent_attempts, contract.recorded_at,
       COUNT(blocked.id), COUNT(DISTINCT blocked.run_id)
FROM activity_contracts AS contract
INNER JOIN activities AS blocked ON blocked.contract_id = contract.id
WHERE blocked.status IN ('pending', 'running', 'waiting_retry', 'waiting_user', 'reconciliation_required')
  AND contract.id NOT IN (SELECT value FROM json_each(?1))
GROUP BY contract.id
ORDER BY contract.qualified_name, contract.recorded_at, contract.id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  const auto resolvable = contract_id_array(resolvable_contract_ids);
  if (auto bound = bind_text(connection, query.get(), 1, resolvable, "bind resolvable activity contracts"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<unavailable_activity_contract> blocked;
  while (true) {
    const auto stepped = sqlite3_step(query.get());
    if (stepped == SQLITE_DONE) {
      break;
    }
    if (stepped != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "select unavailable activity contracts"));
    }
    auto contract = read_contract_row(query.get());
    if (!contract) {
      return std::unexpected(std::move(contract.error()));
    }
    blocked.push_back(unavailable_activity_contract{
        .contract_           = std::move(*contract),
        .blocked_activities_ = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 12)),
        .blocked_runs_       = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 13)),
    });
  }
  return blocked;
}

auto activity_effect_name(activity_effect effect) noexcept -> std::string_view {
  return effect_name(effect);
}

auto activity_repository::waits_for_slot(const std::vector<served_activity>& served,
                                         const std::vector<std::string>&     resolvable_contract_ids) const
    -> std::expected<bool, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot inspect the pools' queue of a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT 1
FROM pool_requests AS request
INNER JOIN activities ON activities.id = request.activity_id
WHERE request.blocked_since IS NOT NULL
  AND EXISTS (SELECT 1 FROM json_each(?1) AS pair
              WHERE json_extract(pair.value, '$[0]') = activities.activity_type
                AND json_extract(pair.value, '$[1]') = activities.effect_class)
  AND (activities.contract_id IS NULL OR activities.contract_id IN (SELECT value FROM json_each(?2)))
LIMIT 1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  const auto pairs     = served_array(served);
  const auto contracts = contract_id_array(resolvable_contract_ids);
  if (auto bound = bind_text(connection, query.get(), 1, pairs, "bind served activity types"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 2, contracts, "bind resolvable activity contracts"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto stepped = sqlite3_step(query.get());
  if (stepped != SQLITE_ROW && stepped != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "read the activities that wait for a slot"));
  }
  return stepped == SQLITE_ROW;
}

auto activity_repository::pending_activities(const std::vector<served_activity>& served,
                                             const std::vector<std::string>&     resolvable_contract_ids,
                                             std::optional<std::string_view>     run_id) const
    -> std::expected<std::vector<pending_activity_group>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot inspect pending activities in a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  // The served test is claim_next's own, so "served" here means "a claim by this process could take it".
  if (auto prepared = query.prepare(connection, R"sql(
SELECT activity_type, effect_class, contract_id, served,
       COUNT(*), COUNT(DISTINCT run_id), MIN(created_at)
FROM (
  SELECT activity_type, effect_class, contract_id, run_id, created_at,
         (EXISTS (
            SELECT 1 FROM json_each(?1) AS pair
            WHERE json_extract(pair.value, '$[0]') = activities.activity_type
              AND json_extract(pair.value, '$[1]') = activities.effect_class)
          AND (contract_id IS NULL OR contract_id IN (SELECT value FROM json_each(?2)))) AS served
  FROM activities
  WHERE status IN ('pending', 'waiting_retry')
    AND (?3 IS NULL OR run_id = ?3)
)
GROUP BY activity_type, effect_class, contract_id, served
ORDER BY served, MIN(created_at), activity_type
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  const auto pairs     = served_array(served);
  const auto contracts = contract_id_array(resolvable_contract_ids);
  if (auto bound = bind_text(connection, query.get(), 1, pairs, "bind served activity types"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 2, contracts, "bind resolvable activity contracts"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto run_filter = run_id ? std::optional{std::string(*run_id)} : std::nullopt;
  if (auto bound = bind_optional_text(connection, query.get(), 3, run_filter, "bind pending activity run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<pending_activity_group> groups;
  while (true) {
    const auto stepped = sqlite3_step(query.get());
    if (stepped == SQLITE_DONE) {
      break;
    }
    if (stepped != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "select pending activity groups"));
    }
    auto type = required_text(query.get(), 0, "activities.activity_type");
    if (!type) {
      return std::unexpected(std::move(type.error()));
    }
    auto effect_text = required_text(query.get(), 1, "activities.effect_class");
    if (!effect_text) {
      return std::unexpected(std::move(effect_text.error()));
    }
    auto effect = parse_effect(*effect_text);
    if (!effect) {
      return std::unexpected(std::move(effect.error()));
    }
    std::optional<std::string> contract;
    if (sqlite3_column_type(query.get(), 2) != SQLITE_NULL) {
      contract = std::string(reinterpret_cast<const char*>(sqlite3_column_text(query.get(), 2)));
    }
    groups.push_back(pending_activity_group{
        .activity_type_     = std::move(*type),
        .effect_            = *effect,
        .contract_id_       = std::move(contract),
        .served_            = sqlite3_column_int(query.get(), 3) != 0,
        .activities_        = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 4)),
        .runs_              = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 5)),
        .oldest_created_at_ = from_milliseconds(sqlite3_column_int64(query.get(), 6)),
    });
  }
  return groups;
}

auto activity_repository::claim_next(const claim_activity_request& request)
    -> std::expected<std::optional<activity_claim>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot claim an activity from a closed database"));
  }
  if (request.worker_id_.empty() || request.lease_expires_at_ <= request.now_) {
    return std::unexpected(error(error_code::invalid_data, "an activity claim requires a worker and a future lease"));
  }
  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity claim"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  // What this worker can take now, and the pools' queue as of now, are kept whether or not anything is claimed.
  if (auto offered = offer_pool_worker(connection, request); !offered) {
    rollback(connection);
    return std::unexpected(std::move(offered.error()));
  }
  auto left_waiting = settle_pool_queue(connection, request.now_);
  if (!left_waiting) {
    rollback(connection);
    return std::unexpected(std::move(left_waiting.error()));
  }
  if (auto saved = execute_sql(connection, "SAVEPOINT claim", "mark the activity claim"); !saved) {
    rollback(connection);
    return std::unexpected(std::move(saved.error()));
  }
  auto const claim_nothing = [connection]() -> std::expected<std::optional<activity_claim>, error> {
    if (auto kept = execute_sql(connection, "ROLLBACK TO claim; RELEASE claim; COMMIT", "keep the pools' queue"); !kept) {
      rollback(connection);
      return std::unexpected(std::move(kept.error()));
    }
    return std::optional<activity_claim>{};
  };

  statement select;
  if (auto prepared = select.prepare(connection, R"sql(
SELECT id, run_id, command_key, activity_type, effect_class, idempotency_key,
       reconciliation_policy_json, late_result_policy_json, status, input_json,
       input_sha256, result_json, error_json, retry_policy_json, timeout_at,
       next_attempt_at, lease_owner, lease_expires_at, heartbeat_at,
       lease_generation, cancellation_generation, attempt_count, created_at,
       started_at, completed_at, contract_id
FROM activities
WHERE status = 'pending'
AND (timeout_at IS NULL OR timeout_at > ?1)
-- Only what this worker serves: a registered type and effect class, and, for a pinned
-- activity, a contract it resolves exactly. Anything else stays pending for a process that serves it.
-- A type with a limit is skipped while this worker holds that many of it running: it stays
-- pending, in order, until a slot frees, instead of being claimed and refused.
AND EXISTS (
  SELECT 1 FROM json_each(?3) AS served
  WHERE json_extract(served.value, '$[0]') = activities.activity_type
    AND json_extract(served.value, '$[1]') = activities.effect_class
    AND (json_extract(served.value, '$[2]') IS NULL
         OR (SELECT count(*) FROM activities AS held
             WHERE held.status = 'running' AND held.lease_owner = ?4
               AND held.activity_type = activities.activity_type) < json_extract(served.value, '$[2]'))
)
AND (contract_id IS NULL OR contract_id IN (SELECT value FROM json_each(?2)))
AND EXISTS (
  SELECT 1 FROM workflow_runs
  WHERE workflow_runs.id = activities.run_id
    AND workflow_runs.control_intent IS NULL
    AND workflow_runs.cancellation_generation = activities.cancellation_generation
)
-- One that must wait for a slot is passed over, so it never keeps one that needs none from being claimed.
AND id NOT IN (SELECT value FROM json_each(?5))
-- So is one whose run's budget refuses it only until another attempt settles: its run is at its concurrency
-- ceiling, or the bytes it would reserve are taken. One the budget can never admit is claimed, to be failed.
AND NOT EXISTS (
  SELECT 1
  FROM workflow_runs AS run
  INNER JOIN run_resource_budgets AS budget ON budget.run_id = run.root_run_id
  INNER JOIN activity_attempt_resource_reservations AS reservation
    ON reservation.run_id = run.root_run_id AND reservation.status <> 'settled'
  WHERE run.id = activities.run_id
    AND budget.legacy_unbounded = 0
    AND budget.run_deadline_at > coalesce(budget.pool_waiting_since, ?1)
  GROUP BY run.root_run_id
  HAVING budget.settled_attempts + count(*) < budget.attempt_ceiling
    AND (count(*) >= budget.activity_concurrency_ceiling
      OR budget.input_bytes_used + sum(reservation.input_bytes_reserved)
         + length(CAST(activities.input_json AS BLOB)) > budget.input_bytes_ceiling
      OR budget.result_bytes_used + sum(reservation.result_bytes_reserved)
         + coalesce(?6, budget.result_bytes_ceiling / budget.activity_concurrency_ceiling) > budget.result_bytes_ceiling
      OR budget.evidence_bytes_used + sum(reservation.evidence_bytes_reserved)
         + coalesce(?7, budget.evidence_bytes_ceiling / budget.activity_concurrency_ceiling)
         > budget.evidence_bytes_ceiling)
)
-- And one this worker's share of the bytes is nothing for: a worker that reserves some may claim it.
AND NOT EXISTS (
  SELECT 1
  FROM workflow_runs AS run
  INNER JOIN run_resource_budgets AS budget ON budget.run_id = run.root_run_id
  WHERE run.id = activities.run_id
    AND budget.legacy_unbounded = 0
    AND budget.run_deadline_at > coalesce(budget.pool_waiting_since, ?1)
    AND budget.settled_attempts < budget.attempt_ceiling
    AND (coalesce(?6, budget.result_bytes_ceiling / budget.activity_concurrency_ceiling) = 0
      OR coalesce(?7, budget.evidence_bytes_ceiling / budget.activity_concurrency_ceiling) = 0)
)
ORDER BY COALESCE(next_attempt_at, created_at), created_at, id
LIMIT 1
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(select.get(), 1, to_milliseconds(request.now_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity claim time"));
  }
  const auto resolvable_filter = contract_id_array(request.resolvable_contracts_);
  if (auto bound = bind_text(connection, select.get(), 2, resolvable_filter, "bind resolvable activity contracts"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  const auto served_filter = served_array(request.served_);
  if (auto bound = bind_text(connection, select.get(), 3, served_filter, "bind served activity types"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, select.get(), 4, request.worker_id_, "bind claiming worker"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, select.get(), 5, *left_waiting, "bind activities waiting for a slot"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  for (auto const& [index, value] :
       {std::pair{6, request.result_bytes_reservation_}, std::pair{7, request.evidence_bytes_reservation_}}) {
    auto const bound = value ? sqlite3_bind_int64(select.get(), index, static_cast<sqlite3_int64>(*value))
                             : sqlite3_bind_null(select.get(), index);
    if (bound != SQLITE_OK) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "bind the reservation of an activity to select"));
    }
  }
  const auto selected = sqlite3_step(select.get());
  if (selected == SQLITE_DONE) {
    sqlite3_reset(select.get());
    return claim_nothing();
  }
  if (selected != SQLITE_ROW) {
    auto failure = sqlite_error(connection, "select eligible activity");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  auto candidate = read_activity_row(select.get());
  if (!candidate) {
    rollback(connection);
    return std::unexpected(std::move(candidate.error()));
  }
  const auto generation_value = candidate->lease_generation_ + 1;
  const auto ordinal_value    = candidate->attempt_count_ + 1;
  auto       generation       = sqlite_integer(generation_value, "activity lease generation");
  auto       ordinal          = sqlite_integer(ordinal_value, "activity attempt ordinal");
  if (!generation || !ordinal) {
    rollback(connection);
    return std::unexpected(!generation ? std::move(generation.error()) : std::move(ordinal.error()));
  }

  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE activities
SET status = 'running', lease_owner = ?1, lease_expires_at = ?2,
    heartbeat_at = ?3, lease_generation = ?4, attempt_count = ?5,
    next_attempt_at = NULL, started_at = COALESCE(started_at, ?3)
WHERE id = ?6 AND status = ?7 AND lease_generation = ?8
  AND EXISTS (
    SELECT 1 FROM workflow_runs
    WHERE workflow_runs.id = activities.run_id
      AND workflow_runs.control_intent IS NULL
      AND workflow_runs.cancellation_generation = activities.cancellation_generation
  )
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 1, request.worker_id_, "bind activity lease owner"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.lease_expires_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 3, to_milliseconds(request.now_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 4, *generation) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 5, *ordinal) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity claim projection"));
  }
  if (auto bound = bind_text(connection, update.get(), 6, candidate->id_, "bind claimed activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound =
          bind_text(connection, update.get(), 7, activity_status_name(candidate->status_), "bind claimed activity prior status");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  auto previous_generation = sqlite_integer(candidate->lease_generation_, "previous activity lease generation");
  if (!previous_generation || sqlite3_bind_int64(update.get(), 8, *previous_generation) != SQLITE_OK ||
      sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "eligible activity changed during claim"));
  }

  statement insert_attempt;
  if (auto prepared = insert_attempt.prepare(connection, R"sql(
INSERT INTO activity_attempts (
    id, activity_id, ordinal, worker_id, lease_generation, dispatch_state,
    status, started_at, heartbeat_at
) VALUES (?1, ?2, ?3, ?4, ?5, 'not_dispatched', 'running', ?6, ?6)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, insert_attempt.get(), 1, request.attempt_id_, "bind activity attempt id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, insert_attempt.get(), 2, candidate->id_, "bind activity attempt parent"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert_attempt.get(), 3, *ordinal) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity attempt ordinal"));
  }
  if (auto bound = bind_text(connection, insert_attempt.get(), 4, request.worker_id_, "bind activity attempt worker"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert_attempt.get(), 5, *generation) != SQLITE_OK ||
      sqlite3_bind_int64(insert_attempt.get(), 6, to_milliseconds(request.now_)) != SQLITE_OK ||
      sqlite3_step(insert_attempt.get()) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "insert activity attempt");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }

  // The attempt and its capacity are one transaction: a crash after this point
  // leaves a durable reservation that recovery can charge as uncertain.
  statement reserve;
  if (auto prepared = reserve.prepare(connection, R"sql(
INSERT INTO activity_attempt_resource_reservations (
    attempt_id, run_id, input_bytes_reserved, result_bytes_reserved,
    evidence_bytes_reserved, status
)
SELECT ?1, run.root_run_id, length(CAST(activity.input_json AS BLOB)),
       coalesce(?4, budget.result_bytes_ceiling / budget.activity_concurrency_ceiling),
       coalesce(?5, budget.evidence_bytes_ceiling / budget.activity_concurrency_ceiling), 'reserved'
FROM activities AS activity
INNER JOIN workflow_runs AS run ON run.id = activity.run_id
INNER JOIN run_resource_budgets AS budget ON budget.run_id = run.root_run_id
WHERE activity.id = ?2
  AND budget.legacy_unbounded = 0
  -- A deadline stands still while the run waits for a slot of a pool.
  AND budget.run_deadline_at > coalesce(budget.pool_waiting_since, ?3)
  AND budget.settled_attempts + (
    SELECT count(*) FROM activity_attempt_resource_reservations AS reservation
    WHERE reservation.run_id = run.root_run_id AND reservation.status <> 'settled'
  ) < budget.attempt_ceiling
  AND (
    SELECT count(*) FROM activity_attempt_resource_reservations AS reservation
    WHERE reservation.run_id = run.root_run_id AND reservation.status <> 'settled'
  ) < budget.activity_concurrency_ceiling
  AND budget.input_bytes_used + coalesce((
    SELECT sum(reservation.input_bytes_reserved)
    FROM activity_attempt_resource_reservations AS reservation
    WHERE reservation.run_id = run.root_run_id AND reservation.status <> 'settled'
  ), 0) + length(CAST(activity.input_json AS BLOB)) <= budget.input_bytes_ceiling
  AND budget.result_bytes_used + coalesce((
    SELECT sum(reservation.result_bytes_reserved)
    FROM activity_attempt_resource_reservations AS reservation
    WHERE reservation.run_id = run.root_run_id AND reservation.status <> 'settled'
  ), 0) + coalesce(?4, budget.result_bytes_ceiling / budget.activity_concurrency_ceiling) <= budget.result_bytes_ceiling
  AND budget.evidence_bytes_used + coalesce((
    SELECT sum(reservation.evidence_bytes_reserved)
    FROM activity_attempt_resource_reservations AS reservation
    WHERE reservation.run_id = run.root_run_id AND reservation.status <> 'settled'
  ), 0) + coalesce(?5, budget.evidence_bytes_ceiling / budget.activity_concurrency_ceiling) <= budget.evidence_bytes_ceiling
  AND coalesce(?4, budget.result_bytes_ceiling / budget.activity_concurrency_ceiling) > 0
  AND coalesce(?5, budget.evidence_bytes_ceiling / budget.activity_concurrency_ceiling) > 0
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, reserve.get(), 1, request.attempt_id_, "bind resource reservation attempt"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, reserve.get(), 2, candidate->id_, "bind resource reservation activity"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(reserve.get(), 3, to_milliseconds(request.now_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind resource reservation deadline"));
  }
  const auto bind_reservation = [&](int index, const std::optional<std::size_t>& value,
                                    std::string_view context) -> std::expected<void, error> {
    if (!value) {
      if (sqlite3_bind_null(reserve.get(), index) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, context));
      return {};
    }
    if (*value > static_cast<std::size_t>(std::numeric_limits<sqlite3_int64>::max()) ||
        sqlite3_bind_int64(reserve.get(), index, static_cast<sqlite3_int64>(*value)) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, context));
    }
    return {};
  };
  if (auto bound = bind_reservation(4, request.result_bytes_reservation_, "bind result resource reservation"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_reservation(5, request.evidence_bytes_reservation_, "bind evidence resource reservation"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  // A pool that lost capacity, or went, since the call was scheduled can never admit it: claimed to be failed.
  auto const too_large = oversized_use(connection, candidate->id_);
  if (!too_large) {
    rollback(connection);
    return std::unexpected(too_large.error());
  }
  if (!*too_large && sqlite3_step(reserve.get()) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "reserve activity resources");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  // The budget refused a reservation. A refusal that waiting can fix (another attempt holds a slot or the bytes)
  // claims nothing now. One that waiting can't fix (the deadline has passed, the attempts are used up, or the bytes
  // are spent with nothing outstanding) claims the activity without a reservation and carries the refusal, so the
  // worker fails it and the run sees why, instead of the claim failing and the run stalling.
  std::optional<budget_refusal> refusal = *too_large;
  if (!refusal && sqlite3_changes(connection) == 0) {
    statement classify;
    if (auto prepared = classify.prepare(connection, R"sql(
SELECT budget.legacy_unbounded,
       budget.run_deadline_at > coalesce(budget.pool_waiting_since, ?2),
       budget.settled_attempts + outstanding.attempts < budget.attempt_ceiling,
       outstanding.attempts,
       budget.input_bytes_used + outstanding.input_bytes + length(CAST(activity.input_json AS BLOB))
         <= budget.input_bytes_ceiling,
       budget.result_bytes_used + outstanding.result_bytes
         + coalesce(?3, budget.result_bytes_ceiling / budget.activity_concurrency_ceiling) <= budget.result_bytes_ceiling,
       budget.evidence_bytes_used + outstanding.evidence_bytes
         + coalesce(?4, budget.evidence_bytes_ceiling / budget.activity_concurrency_ceiling) <= budget.evidence_bytes_ceiling,
       budget.attempt_ceiling, budget.input_bytes_ceiling, budget.result_bytes_ceiling, budget.evidence_bytes_ceiling,
       budget.run_deadline_at,
       coalesce(?3, budget.result_bytes_ceiling / budget.activity_concurrency_ceiling) > 0
         AND coalesce(?4, budget.evidence_bytes_ceiling / budget.activity_concurrency_ceiling) > 0
FROM activities AS activity
INNER JOIN workflow_runs AS run ON run.id = activity.run_id
INNER JOIN run_resource_budgets AS budget ON budget.run_id = run.root_run_id
CROSS JOIN (
  SELECT count(*) AS attempts, coalesce(sum(input_bytes_reserved), 0) AS input_bytes,
         coalesce(sum(result_bytes_reserved), 0) AS result_bytes,
         coalesce(sum(evidence_bytes_reserved), 0) AS evidence_bytes
  FROM activity_attempt_resource_reservations AS reservation
  WHERE reservation.status <> 'settled'
    AND reservation.run_id = (SELECT root.root_run_id FROM activities AS owned
                              INNER JOIN workflow_runs AS root ON root.id = owned.run_id WHERE owned.id = ?1)
) AS outstanding
WHERE activity.id = ?1
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, classify.get(), 1, candidate->id_, "bind claimed resource budget"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(classify.get(), 2, to_milliseconds(request.now_)) != SQLITE_OK) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "bind claimed resource budget time"));
    }
    for (auto const& [index, value] :
         {std::pair{3, request.result_bytes_reservation_}, std::pair{4, request.evidence_bytes_reservation_}}) {
      auto const bound = value ? sqlite3_bind_int64(classify.get(), index, static_cast<sqlite3_int64>(*value))
                               : sqlite3_bind_null(classify.get(), index);
      if (bound != SQLITE_OK) {
        rollback(connection);
        return std::unexpected(sqlite_error(connection, "bind claimed resource reservation"));
      }
    }
    if (sqlite3_step(classify.get()) != SQLITE_ROW) {
      rollback(connection);
      return std::unexpected(error(error_code::sqlite, "a claimed activity's run has no resource budget"));
    }
    auto const column = [&classify](int index) { return sqlite3_column_int64(classify.get(), index); };
    if (column(0) == 0) {
      auto const limit       = [&column](int index) { return static_cast<std::uint64_t>(column(index)); };
      auto const outstanding = column(3);
      if (column(1) == 0) {
        refusal = budget_refusal{.code_ = "run_deadline_exceeded", .ceiling_ = "run_deadline", .limit_ = limit(11)};
      } else if (column(2) == 0) {
        refusal = budget_refusal{.code_ = "resource_exhausted", .ceiling_ = "attempt_ceiling", .limit_ = limit(7)};
      } else if (outstanding > 0 || column(12) == 0) {
        // A slot or bytes held by an attempt still running: try again once it settles. Or this worker's share per
        // attempt is zero: a worker that reserves some may claim it.
        sqlite3_reset(classify.get());
        sqlite3_reset(select.get());
        return claim_nothing();
      } else if (column(4) == 0) {
        refusal = budget_refusal{.code_ = "resource_exhausted", .ceiling_ = "input_bytes", .limit_ = limit(8)};
      } else if (column(5) == 0) {
        refusal = budget_refusal{.code_ = "resource_exhausted", .ceiling_ = "result_bytes", .limit_ = limit(9)};
      } else {
        refusal = budget_refusal{.code_ = "resource_exhausted", .ceiling_ = "evidence_bytes", .limit_ = limit(10)};
      }
    }
  }
  if (!refusal) {
    auto const taken = take_pool_slots(connection, candidate->id_, request.attempt_id_, request.now_);
    if (!taken) {
      rollback(connection);
      return std::unexpected(taken.error());
    }
    if (!*taken) {
      sqlite3_reset(select.get());
      return claim_nothing();
    }
  }
  if (auto queue = settle_pool_queue(connection, request.now_); !queue) {
    rollback(connection);
    return std::unexpected(std::move(queue.error()));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity claim"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }

  auto claimed = find(candidate->id_);
  auto records = attempts(candidate->id_);
  if (!claimed) {
    return std::unexpected(std::move(claimed.error()));
  }
  if (!records) {
    return std::unexpected(std::move(records.error()));
  }
  if (!*claimed || records->empty()) {
    return std::unexpected(error(error_code::sqlite, "claimed activity or attempt cannot be read back"));
  }
  auto reservation = resource_reservation(request.attempt_id_);
  if (!reservation)
    return std::unexpected(std::move(reservation.error()));
  return std::optional<activity_claim>{activity_claim{.activity_    = std::move(**claimed),
                                                      .attempt_     = std::move(records->back()),
                                                      .reservation_ = std::move(*reservation),
                                                      .refusal_     = std::move(refusal)}};
}

auto activity_repository::pool_refusal(std::string_view run_id, std::string_view retry_policy_json) const
    -> std::expected<std::optional<std::string>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read the pools of a closed database"));
  }
  return pool_use_refusal(_database->native_handle(), run_id, retry_policy_json);
}

auto activity_repository::missing_grants(std::string_view activity_id) const -> std::expected<std::vector<std::string>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read grants from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT DISTINCT required.value
FROM activities AS activity
INNER JOIN activity_contracts AS contract ON contract.id = activity.contract_id,
     json_each(contract.required_capabilities_json) AS required
WHERE activity.id = ?1
  AND NOT EXISTS (
    SELECT 1 FROM run_capability_grants AS grant_row
    WHERE grant_row.run_id = activity.run_id AND grant_row.capability = required.value
  )
ORDER BY required.value
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, activity_id, "bind activity for grants"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<std::string> missing;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return missing;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read missing grants"));
    }
    auto name = required_text(query.get(), 0, "required capability");
    if (!name) {
      return std::unexpected(std::move(name.error()));
    }
    missing.push_back(std::move(*name));
  }
}

auto activity_repository::release_lease(const activity_heartbeat& request) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot release an activity lease in a closed database"));
  }
  auto generation = sqlite_integer(request.lease_generation_, "released lease generation");
  if (!generation) {
    return std::unexpected(std::move(generation.error()));
  }
  auto*     connection = _database->native_handle();
  statement release;
  // One statement, so it commits on its own. The fences make it a no-op for a lease this worker no longer
  // holds, and `lease_expires_at > ?1` keeps it from extending one.
  if (auto prepared = release.prepare(connection, R"sql(
UPDATE activities
SET lease_expires_at = ?1
WHERE id = ?2 AND status = 'running' AND lease_owner = ?3
  AND lease_generation = ?4 AND lease_expires_at > ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(release.get(), 1, to_milliseconds(request.now_)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind lease release time"));
  }
  if (auto bound = bind_text(connection, release.get(), 2, request.activity_id_, "bind released activity id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, release.get(), 3, request.worker_id_, "bind released lease owner"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(release.get(), 4, *generation) != SQLITE_OK || sqlite3_step(release.get()) != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "release activity lease"));
  }
  return {};
}

auto activity_repository::heartbeat(const activity_heartbeat& request) -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot heartbeat an activity in a closed database"));
  }
  if (request.lease_expires_at_ <= request.now_) {
    return std::unexpected(error(error_code::invalid_data, "heartbeat lease deadline must be in the future"));
  }
  auto generation = sqlite_integer(request.lease_generation_, "activity heartbeat generation");
  if (!generation) {
    return std::unexpected(std::move(generation.error()));
  }
  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity heartbeat"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement update_activity;
  if (auto prepared = update_activity.prepare(connection, R"sql(
UPDATE activities
SET heartbeat_at = ?1, lease_expires_at = ?2
WHERE id = ?3 AND status = 'running' AND lease_owner = ?4
  AND lease_generation = ?5 AND lease_expires_at > ?1
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 1, to_milliseconds(request.now_)) != SQLITE_OK ||
      sqlite3_bind_int64(update_activity.get(), 2, to_milliseconds(request.lease_expires_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity heartbeat time"));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 3, request.activity_id_, "bind heartbeat activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 4, request.worker_id_, "bind heartbeat worker id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  // A statement that fails (a busy database, a constraint) is a store error; only a lease that is no longer this
  // worker's, which changes no row, is a conflict.
  if (sqlite3_bind_int64(update_activity.get(), 5, *generation) != SQLITE_OK ||
      sqlite3_step(update_activity.get()) != SQLITE_DONE) {
    auto failure = sqlite_error(connection, "renew activity lease");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity heartbeat has stale lease ownership"));
  }

  statement update_attempt;
  if (auto prepared = update_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET heartbeat_at = ?1
WHERE id = ?2 AND activity_id = ?3 AND worker_id = ?4
  AND lease_generation = ?5 AND status = 'running'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_attempt.get(), 1, to_milliseconds(request.now_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind attempt heartbeat time"));
  }
  const std::array attempt_text{
      std::tuple{2, std::string_view(request.attempt_id_)},
      std::tuple{3, std::string_view(request.activity_id_)},
      std::tuple{4, std::string_view(request.worker_id_)},
  };
  for (const auto& [index, text] : attempt_text) {
    if (auto bound = bind_text(connection, update_attempt.get(), index, text, "bind attempt heartbeat identity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(update_attempt.get(), 5, *generation) != SQLITE_OK ||
      sqlite3_step(update_attempt.get()) != SQLITE_DONE) {
    auto failure = sqlite_error(connection, "renew attempt lease");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity attempt heartbeat has stale ownership"));
  }
  if (auto kept = keep_pool_worker(connection, request.worker_id_, request.lease_expires_at_); !kept) {
    rollback(connection);
    return std::unexpected(std::move(kept.error()));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity heartbeat"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  auto updated = find(request.activity_id_);
  if (!updated) {
    return std::unexpected(std::move(updated.error()));
  }
  if (!*updated) {
    return std::unexpected(error(error_code::sqlite, "heartbeated activity cannot be read back"));
  }
  return std::move(**updated);
}

auto activity_repository::record_dispatch(const activity_dispatch& request) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot record activity dispatch in a closed database"));
  }
  if (request.state_ == dispatch_state::not_dispatched) {
    return std::unexpected(error(error_code::invalid_state, "activity dispatch state cannot move backwards"));
  }
  auto generation = sqlite_integer(request.lease_generation_, "activity dispatch generation");
  if (!generation) {
    return std::unexpected(std::move(generation.error()));
  }
  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity dispatch update"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement verify_lease;
  if (auto prepared = verify_lease.prepare(connection, R"sql(
SELECT 1
FROM activities
WHERE id = ?1 AND status = 'running' AND lease_owner = ?2
  AND lease_generation = ?3 AND lease_expires_at > ?4
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, verify_lease.get(), 1, request.activity_id_, "bind dispatched activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, verify_lease.get(), 2, request.worker_id_, "bind dispatch worker id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(verify_lease.get(), 3, *generation) != SQLITE_OK ||
      sqlite3_bind_int64(verify_lease.get(), 4, to_milliseconds(request.observed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity dispatch lease proof"));
  }
  if (sqlite3_step(verify_lease.get()) != SQLITE_ROW) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity dispatch has stale or expired lease ownership"));
  }
  sqlite3_reset(verify_lease.get());

  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE activity_attempts
SET dispatch_state = ?1
WHERE id = ?2 AND activity_id = ?3 AND worker_id = ?4
  AND lease_generation = ?5 AND status = 'running'
  AND (
    (dispatch_state = 'not_dispatched' AND ?1 IN ('dispatched', 'ambiguous'))
    OR (dispatch_state = 'dispatched' AND ?1 IN ('acknowledged', 'ambiguous'))
    OR dispatch_state = ?1
  )
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 1, dispatch_name(request.state_), "bind activity dispatch state");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  const std::array identity{
      std::tuple{2, std::string_view(request.attempt_id_)},
      std::tuple{3, std::string_view(request.activity_id_)},
      std::tuple{4, std::string_view(request.worker_id_)},
  };
  for (const auto& [index, text] : identity) {
    if (auto bound = bind_text(connection, update.get(), index, text, "bind activity dispatch identity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(update.get(), 5, *generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::invalid_state, "activity dispatch state transition is not allowed"));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity dispatch update"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  return {};
}

auto activity_repository::complete(const complete_activity_request& request) -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot complete an activity in a closed database"));
  }
  const auto canonical_evidence =
      request.evidence_json_.empty() ? std::string_view{"{}"} : std::string_view{request.evidence_json_};
  auto* connection = _database->native_handle();
  if (auto valid =
          validate_canonical_json_value(connection, request.result_json_, request.result_json_.size(), "activity result");
      !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  if (auto valid = validate_canonical_json_value(connection, canonical_evidence, canonical_evidence.size(),
                                                 "activity completion evidence");
      !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto generation = sqlite_integer(request.lease_generation_, "activity completion generation");
  if (!generation) {
    return std::unexpected(std::move(generation.error()));
  }
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity completion"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = find(request.activity_id_);
  if (!current) {
    rollback(connection);
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, "completed activity does not exist"));
  }
  if ((**current).status_ == activity_status::completed) {
    statement prior_event;
    if (auto prepared = prior_event.prepare(connection, R"sql(
SELECT 1 FROM workflow_events
WHERE id = ?1 AND activity_id = ?2 AND event_type = 'activity.completed'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, prior_event.get(), 1, request.event_id_, "bind repeated completion event"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, prior_event.get(), 2, request.activity_id_, "bind repeated completion activity");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    statement prior_evidence;
    if (auto prepared = prior_evidence.prepare(connection, R"sql(
SELECT completion_evidence_json FROM activity_attempt_resource_reservations WHERE attempt_id = ?1 AND status = 'settled'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, prior_evidence.get(), 1, request.attempt_id_, "bind repeated completion attempt");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    const auto evidence_matches =
        sqlite3_step(prior_evidence.get()) == SQLITE_ROW &&
        reinterpret_cast<const char*>(sqlite3_column_text(prior_evidence.get(), 0)) == canonical_evidence;
    if ((**current).result_json_ == request.result_json_ && evidence_matches && sqlite3_step(prior_event.get()) == SQLITE_ROW) {
      if (auto committed = execute_sql(connection, "COMMIT", "observe repeated activity completion"); !committed) {
        rollback(connection);
        return std::unexpected(std::move(committed.error()));
      }
      return std::move(**current);
    }
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "repeated activity completion changed its result"));
  }
  if ((**current).status_ != activity_status::running || (**current).lease_owner_ != request.worker_id_ ||
      (**current).lease_generation_ != request.lease_generation_ || !(**current).lease_expires_at_ ||
      request.completed_at_ >= *(**current).lease_expires_at_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity completion has stale or expired lease ownership"));
  }
  workflow_repository runs(*_database);
  auto                run = runs.run((**current).run_id_);
  if (!run) {
    rollback(connection);
    return std::unexpected(std::move(run.error()));
  }
  if (!*run || (**run).status_ == run_status::cancelled || (**run).control_intent_ == run_control_intent::cancel ||
      (**run).cancellation_generation_ != (**current).cancellation_generation_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity completion crossed the owning run cancellation fence"));
  }

  statement update_activity;
  if (auto prepared = update_activity.prepare(connection, R"sql(
UPDATE activities
SET status = 'completed', result_json = coalesce(result_json, ?1), error_json = NULL,
    lease_owner = NULL, lease_expires_at = NULL, heartbeat_at = NULL,
    completed_at = ?2
WHERE id = ?3 AND status = 'running' AND lease_owner = ?4
  AND lease_generation = ?5
  AND (result_json IS NULL OR result_json = ?1)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 1, request.result_json_, "bind activity result"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 2, to_milliseconds(request.completed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity completion time"));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 3, request.activity_id_, "bind completed activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 4, request.worker_id_, "bind completed activity worker");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 5, *generation) != SQLITE_OK ||
      sqlite3_step(update_activity.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity changed or its result checkpoint conflicts during completion"));
  }

  statement update_attempt;
  if (auto prepared = update_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET status = 'completed', dispatch_state = 'acknowledged', completed_at = ?1
WHERE id = ?2 AND activity_id = ?3 AND worker_id = ?4
  AND lease_generation = ?5 AND status = 'running'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_attempt.get(), 1, to_milliseconds(request.completed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind attempt completion time"));
  }
  const std::array completion_identity{
      std::tuple{2, std::string_view(request.attempt_id_)},
      std::tuple{3, std::string_view(request.activity_id_)},
      std::tuple{4, std::string_view(request.worker_id_)},
  };
  for (const auto& [index, text] : completion_identity) {
    if (auto bound = bind_text(connection, update_attempt.get(), index, text, "bind attempt completion identity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(update_attempt.get(), 5, *generation) != SQLITE_OK ||
      sqlite3_step(update_attempt.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity attempt changed during completion"));
  }

  statement settle_reservation;
  if (auto prepared = settle_reservation.prepare(connection, R"sql(
UPDATE activity_attempt_resource_reservations
SET status = 'settled', input_bytes_used = input_bytes_reserved,
    result_bytes_used = ?1, evidence_bytes_used = ?2,
    completion_evidence_json = ?3, settled_at = ?4
WHERE attempt_id = ?5 AND status IN ('reserved', 'uncertain')
  AND ?1 <= result_bytes_reserved AND ?2 <= evidence_bytes_reserved
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(settle_reservation.get(), 1, static_cast<sqlite3_int64>(request.result_json_.size())) != SQLITE_OK ||
      sqlite3_bind_int64(settle_reservation.get(), 2, static_cast<sqlite3_int64>(canonical_evidence.size())) != SQLITE_OK ||
      sqlite3_bind_int64(settle_reservation.get(), 4, to_milliseconds(request.completed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind resource settlement time"));
  }
  if (auto bound = bind_text(connection, settle_reservation.get(), 3, canonical_evidence, "bind resource settlement evidence");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, settle_reservation.get(), 5, request.attempt_id_, "bind settled resource attempt");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(settle_reservation.get()) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "settle activity resource reservation");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  const auto settled_rows = sqlite3_changes(connection);
  if (settled_rows == 0) {
    // No row settled. That is right for a legacy-unbounded run, which holds no reservation. An unsettled
    // reservation that did not match is a result or evidence over its bound, which the store does not
    // admit: refuse, so the completion never commits against a reservation left held for good.
    statement unsettled;
    if (auto prepared = unsettled.prepare(connection, R"sql(
SELECT 1 FROM activity_attempt_resource_reservations WHERE attempt_id = ?1 AND status IN ('reserved', 'uncertain')
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, unsettled.get(), 1, request.attempt_id_, "bind oversized completion attempt");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(unsettled.get()) == SQLITE_ROW) {
      rollback(connection);
      return std::unexpected(
          error(error_code::invalid_data, "completion result or evidence exceeds the attempt's resource reservation"));
    }
  }
  if (settled_rows == 1) {
    statement charge_budget;
    if (auto prepared = charge_budget.prepare(connection, R"sql(
UPDATE run_resource_budgets
SET input_bytes_used = input_bytes_used + (
      SELECT input_bytes_used FROM activity_attempt_resource_reservations WHERE attempt_id = ?1
    ), result_bytes_used = result_bytes_used + (
      SELECT result_bytes_used FROM activity_attempt_resource_reservations WHERE attempt_id = ?1
    ), evidence_bytes_used = evidence_bytes_used + (
      SELECT evidence_bytes_used FROM activity_attempt_resource_reservations WHERE attempt_id = ?1
    ), settled_attempts = settled_attempts + 1
WHERE run_id = (SELECT run_id FROM activity_attempt_resource_reservations WHERE attempt_id = ?1)
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, charge_budget.get(), 1, request.attempt_id_, "bind charged resource attempt");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(charge_budget.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::sqlite, "settled resource reservation has no root budget"));
    }
  }

  if (!*run || (**run).status_ != run_status::waiting_activity) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run is not waiting for the completed activity"));
  }
  auto run_sequence = sqlite_integer((**run).last_event_sequence_, "workflow completion event sequence");
  if (!run_sequence) {
    rollback(connection);
    return std::unexpected(std::move(run_sequence.error()));
  }
  statement update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = CASE WHEN control_intent = 'pause' THEN status ELSE 'runnable' END,
    updated_at = ?1
WHERE id = ?2 AND status = 'waiting_activity' AND last_event_sequence = ?3
  AND control_intent IS NOT 'cancel' AND cancellation_generation = ?4
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.completed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity completion run time"));
  }
  if (auto bound = bind_text(connection, update_run.get(), 2, (**current).run_id_, "bind activity completion run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  auto run_cancellation_generation = sqlite_integer((**run).cancellation_generation_, "activity completion run fence");
  if (!run_cancellation_generation || sqlite3_bind_int64(update_run.get(), 3, *run_sequence) != SQLITE_OK ||
      sqlite3_bind_int64(update_run.get(), 4, *run_cancellation_generation) != SQLITE_OK ||
      sqlite3_step(update_run.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run changed during activity completion"));
  }

  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = (**current).run_id_,
      .sequence_           = (**run).last_event_sequence_ + 1,
      .event_type_         = "activity.completed",
      .command_key_        = (**current).command_key_,
      .activity_id_        = request.activity_id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.event_payload_json_,
      .created_at_         = request.completed_at_,
  };
  if (auto inserted_event = insert_event(connection, event); !inserted_event) {
    auto failure = std::move(inserted_event.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  const auto completion_run_id = std::string((**current).run_id_);
  const auto completion_seq    = (**run).last_event_sequence_ + 1U;
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity completion"); !committed) {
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
      snap(completion_run_id, completion_seq);
    }
  }
  auto completed = find(request.activity_id_);
  if (!completed) {
    return std::unexpected(std::move(completed.error()));
  }
  if (!*completed) {
    return std::unexpected(error(error_code::sqlite, "completed activity cannot be read back"));
  }
  return std::move(**completed);
}

auto activity_repository::fail(const fail_activity_request& request) -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot fail an activity in a closed database"));
  }
  if (request.retry_at_.has_value() != request.timer_id_.has_value()) {
    return std::unexpected(error(error_code::invalid_data, "retry time and durable timer id are required together"));
  }
  if (request.retry_at_ && *request.retry_at_ <= request.failed_at_) {
    return std::unexpected(error(error_code::invalid_data, "activity retry time must follow its failed attempt"));
  }
  auto generation = sqlite_integer(request.lease_generation_, "activity failure generation");
  if (!generation) {
    return std::unexpected(std::move(generation.error()));
  }
  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity failure"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = find(request.activity_id_);
  if (!current) {
    rollback(connection);
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, "failed activity does not exist"));
  }
  if ((**current).status_ != activity_status::running || (**current).lease_owner_ != request.worker_id_ ||
      (**current).lease_generation_ != request.lease_generation_ || !(**current).lease_expires_at_ ||
      request.failed_at_ >= *(**current).lease_expires_at_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity failure has stale or expired lease ownership"));
  }

  statement dispatch_query;
  if (auto prepared = dispatch_query.prepare(connection, R"sql(
SELECT dispatch_state
FROM activity_attempts
WHERE id = ?1 AND activity_id = ?2 AND worker_id = ?3
  AND lease_generation = ?4 AND status = 'running'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array dispatch_identity{
      std::tuple{1, std::string_view(request.attempt_id_)},
      std::tuple{2, std::string_view(request.activity_id_)},
      std::tuple{3, std::string_view(request.worker_id_)},
  };
  for (const auto& [index, text] : dispatch_identity) {
    if (auto bound = bind_text(connection, dispatch_query.get(), index, text, "bind failed attempt identity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(dispatch_query.get(), 4, *generation) != SQLITE_OK || sqlite3_step(dispatch_query.get()) != SQLITE_ROW) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "failed activity attempt is no longer current"));
  }
  auto dispatch_text = required_text(dispatch_query.get(), 0, "activity_attempts.dispatch_state");
  if (!dispatch_text) {
    rollback(connection);
    return std::unexpected(std::move(dispatch_text.error()));
  }
  auto dispatch = parse_dispatch(*dispatch_text);
  if (!dispatch) {
    rollback(connection);
    return std::unexpected(std::move(dispatch.error()));
  }
  sqlite3_reset(dispatch_query.get());

  const auto repetition_is_safe =
      (**current).effect_ == activity_effect::pure || (**current).effect_ == activity_effect::idempotent;
  const auto retry_safe = *dispatch == dispatch_state::not_dispatched || repetition_is_safe;
  // An unresolved failure is one where the classification is real but the effect's outcome is not
  // known. Asserting `failed` there would claim proof the runtime does not have, so the activity is
  // parked for reconciliation and no retry timer is armed, whatever the caller requested.
  //
  // That parking is decided by the effect class, not by the mere fact that an outcome is
  // unadmitted. `recover_expired` reads the identical durable shape -- an admitted intent with no
  // admitted terminal evidence -- and returns a `pure` or `idempotent` activity to `pending`,
  // because their frozen contract says repetition is safe. Parking one here would make the same
  // evidence resolve differently depending on whether the worker returned or its host died.
  // `not_dispatched` deliberately does not qualify: an admitted intent contradicts it, and it is
  // exactly the shape whose absence of proof must not be read as absence of effect.
  const auto target_status =
      request.park_ || (request.unresolved_ && !repetition_is_safe) ? activity_status::reconciliation_required
      : request.retry_at_ ? (retry_safe ? activity_status::waiting_retry : activity_status::reconciliation_required)
                          : activity_status::failed;
  const auto event_type = target_status == activity_status::waiting_retry ? std::string_view("activity.retry_scheduled")
                          : target_status == activity_status::reconciliation_required
                              ? std::string_view("activity.reconciliation_required")
                              : std::string_view("activity.failed");
  std::optional<timestamp> accepted_retry;
  if (target_status == activity_status::waiting_retry) {
    accepted_retry = request.retry_at_;
  }

  statement close_attempt;
  if (auto prepared = close_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET status = 'failed', error_class = ?1, error_message = ?2,
    retry_after_at = ?3, completed_at = ?4
WHERE id = ?5 AND activity_id = ?6 AND worker_id = ?7
  AND lease_generation = ?8 AND status = 'running'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, close_attempt.get(), 1, request.error_class_, "bind attempt error class"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, close_attempt.get(), 2, request.error_message_, "bind attempt error message"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_timestamp(connection, close_attempt.get(), 3, accepted_retry, "bind attempt retry time");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(close_attempt.get(), 4, to_milliseconds(request.failed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind attempt failure time"));
  }
  const std::array attempt_identity{
      std::tuple{5, std::string_view(request.attempt_id_)},
      std::tuple{6, std::string_view(request.activity_id_)},
      std::tuple{7, std::string_view(request.worker_id_)},
  };
  for (const auto& [index, text] : attempt_identity) {
    if (auto bound = bind_text(connection, close_attempt.get(), index, text, "bind failed attempt identity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(close_attempt.get(), 8, *generation) != SQLITE_OK || sqlite3_step(close_attempt.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity attempt changed during failure"));
  }

  statement update_activity;
  if (auto prepared = update_activity.prepare(connection, R"sql(
UPDATE activities
SET status = ?1, result_json = NULL, error_json = ?2, next_attempt_at = ?3,
    lease_owner = NULL, lease_expires_at = NULL, heartbeat_at = NULL,
    completed_at = CASE WHEN ?1 = 'failed' THEN ?4 ELSE completed_at END
WHERE id = ?5 AND status = 'running' AND lease_owner = ?6
  AND lease_generation = ?7
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound =
          bind_text(connection, update_activity.get(), 1, activity_status_name(target_status), "bind failed activity status");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 2, request.error_json_, "bind activity failure"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_timestamp(connection, update_activity.get(), 3, accepted_retry, "bind activity retry time");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 4, to_milliseconds(request.failed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity failure time"));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 5, request.activity_id_, "bind failed activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 6, request.worker_id_, "bind failed activity worker"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 7, *generation) != SQLITE_OK ||
      sqlite3_step(update_activity.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity changed during failure"));
  }

  // A classified worker failure establishes that the canonical input was
  // consumed even when no result or evidence bytes were produced.
  statement settle_failure_reservation;
  if (auto prepared = settle_failure_reservation.prepare(connection, R"sql(
UPDATE activity_attempt_resource_reservations
SET status = 'settled', input_bytes_used = input_bytes_reserved,
    result_bytes_used = 0, evidence_bytes_used = 0, completion_evidence_json = '{}', settled_at = ?1
WHERE attempt_id = ?2 AND status = 'reserved'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(settle_failure_reservation.get(), 1, to_milliseconds(request.failed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind failed resource settlement time"));
  }
  if (auto bound =
          bind_text(connection, settle_failure_reservation.get(), 2, request.attempt_id_, "bind failed resource attempt");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(settle_failure_reservation.get()) != SQLITE_DONE) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "settle failed activity resource reservation"));
  }
  if (sqlite3_changes(connection) == 1) {
    statement charge_failure_budget;
    if (auto prepared = charge_failure_budget.prepare(connection, R"sql(
UPDATE run_resource_budgets
SET input_bytes_used = input_bytes_used + (
      SELECT input_bytes_used FROM activity_attempt_resource_reservations WHERE attempt_id = ?1
    ), settled_attempts = settled_attempts + 1
WHERE run_id = (SELECT run_id FROM activity_attempt_resource_reservations WHERE attempt_id = ?1)
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound =
            bind_text(connection, charge_failure_budget.get(), 1, request.attempt_id_, "bind failed charged resource attempt");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(charge_failure_budget.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::sqlite, "failed resource settlement has no root budget"));
    }
  }

  if (target_status == activity_status::waiting_retry) {
    statement insert_timer;
    if (auto prepared = insert_timer.prepare(connection, R"sql(
INSERT INTO durable_timers (id, activity_id, timer_type, fire_at, status, created_at)
VALUES (?1, ?2, 'activity_retry', ?3, 'pending', ?4)
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, insert_timer.get(), 1, *request.timer_id_, "bind retry timer id"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, insert_timer.get(), 2, request.activity_id_, "bind retry timer activity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(insert_timer.get(), 3, to_milliseconds(*request.retry_at_)) != SQLITE_OK ||
        sqlite3_bind_int64(insert_timer.get(), 4, to_milliseconds(request.failed_at_)) != SQLITE_OK ||
        sqlite3_step(insert_timer.get()) != SQLITE_DONE) {
      auto failure = constraint_error(connection, "insert durable retry timer");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
  }

  if (target_status == activity_status::reconciliation_required && request.park_ && request.park_expires_at_) {
    statement deadline;
    if (auto prepared = deadline.prepare(connection, R"sql(
INSERT INTO activity_park_deadlines (activity_id, attempt_id, expires_at) VALUES (?1, ?2, ?3)
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, deadline.get(), 1, request.activity_id_, "bind park activity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, deadline.get(), 2, request.attempt_id_, "bind park attempt"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(deadline.get(), 3, to_milliseconds(*request.park_expires_at_)) != SQLITE_OK ||
        sqlite3_step(deadline.get()) != SQLITE_DONE) {
      auto failure = constraint_error(connection, "insert park deadline");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
  }

  workflow_repository runs(*_database);
  auto                run = runs.run((**current).run_id_);
  if (!run) {
    rollback(connection);
    return std::unexpected(std::move(run.error()));
  }
  if (!*run || (**run).status_ != run_status::waiting_activity) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run is not waiting for the failed activity"));
  }
  auto sequence = sqlite_integer((**run).last_event_sequence_, "activity failure event sequence");
  if (!sequence) {
    rollback(connection);
    return std::unexpected(std::move(sequence.error()));
  }
  const auto run_target = target_status == activity_status::failed ? run_status::runnable : run_status::waiting_activity;
  statement  update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = CASE WHEN control_intent = 'pause' THEN status ELSE ?1 END,
    updated_at = ?2
WHERE id = ?3 AND status = 'waiting_activity' AND last_event_sequence = ?4
  AND control_intent IS NOT 'cancel'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update_run.get(), 1, status_name(run_target), "bind failed activity run status");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 2, to_milliseconds(request.failed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind failed activity run time"));
  }
  if (auto bound = bind_text(connection, update_run.get(), 3, (**current).run_id_, "bind failed activity run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 4, *sequence) != SQLITE_OK || sqlite3_step(update_run.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run changed during activity failure"));
  }
  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = (**current).run_id_,
      .sequence_           = (**run).last_event_sequence_ + 1,
      .event_type_         = std::string(event_type),
      .command_key_        = (**current).command_key_,
      .activity_id_        = request.activity_id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.event_payload_json_,
      .created_at_         = request.failed_at_,
  };
  if (auto inserted_event = insert_event(connection, event); !inserted_event) {
    auto failure = std::move(inserted_event.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  const auto failure_run_id = std::string((**current).run_id_);
  const auto failure_seq    = (**run).last_event_sequence_ + 1U;
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity failure"); !committed) {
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
      snap(failure_run_id, failure_seq);
    }
  }
  auto failed = find(request.activity_id_);
  if (!failed) {
    return std::unexpected(std::move(failed.error()));
  }
  if (!*failed) {
    return std::unexpected(error(error_code::sqlite, "failed activity cannot be read back"));
  }
  return std::move(**failed);
}

auto activity_repository::cancel(const cancel_activity_request& request) -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot cancel an activity in a closed database"));
  }
  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity cancellation"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = find(request.activity_id_);
  if (!current) {
    rollback(connection);
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, "cancelled activity does not exist"));
  }
  const auto current_status = (**current).status_;
  if (current_status == activity_status::completed || current_status == activity_status::failed ||
      current_status == activity_status::cancelled || current_status == activity_status::abandoned) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity is already terminal"));
  }

  if (current_status == activity_status::running) {
    statement close_attempt;
    if (auto prepared = close_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET status = 'cancelled', error_class = 'cancelled', error_message = ?1,
    completed_at = ?2
WHERE activity_id = ?3 AND lease_generation = ?4 AND status = 'running'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, close_attempt.get(), 1, request.reason_, "bind cancellation reason"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(close_attempt.get(), 2, to_milliseconds(request.cancelled_at_)) != SQLITE_OK) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "bind attempt cancellation time"));
    }
    if (auto bound = bind_text(connection, close_attempt.get(), 3, request.activity_id_, "bind cancelled attempt activity");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    auto generation = sqlite_integer((**current).lease_generation_, "cancelled activity generation");
    if (!generation || sqlite3_bind_int64(close_attempt.get(), 4, *generation) != SQLITE_OK ||
        sqlite3_step(close_attempt.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "running activity attempt changed during cancellation"));
    }
  }

  if (current_status == activity_status::waiting_retry) {
    statement cancel_timer;
    if (auto prepared = cancel_timer.prepare(connection, R"sql(
UPDATE durable_timers
SET status = 'cancelled'
WHERE activity_id = ?1 AND status = 'pending'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, cancel_timer.get(), 1, request.activity_id_, "bind cancelled timer activity");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(cancel_timer.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "activity retry timer changed during cancellation"));
    }
  }

  // Cancellation cannot prove that a dispatched handler consumed no capacity.
  // Keep its complete reservation charged for restart reconciliation.
  if (current_status == activity_status::running) {
    statement retain_uncertain;
    if (auto prepared = retain_uncertain.prepare(connection, R"sql(
UPDATE activity_attempt_resource_reservations
SET status = 'uncertain'
WHERE attempt_id = (
  SELECT id FROM activity_attempts
  WHERE activity_id = ?1 AND lease_generation = ?2
) AND status = 'reserved'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, retain_uncertain.get(), 1, request.activity_id_, "bind cancelled resource activity");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    auto generation = sqlite_integer((**current).lease_generation_, "cancelled resource generation");
    if (!generation || sqlite3_bind_int64(retain_uncertain.get(), 2, *generation) != SQLITE_OK ||
        sqlite3_step(retain_uncertain.get()) != SQLITE_DONE) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "retain cancelled resource reservation"));
    }
  }

  statement update_activity;
  if (auto prepared = update_activity.prepare(connection, R"sql(
UPDATE activities
SET status = 'cancelled', result_json = NULL,
    error_json = '{"code":"cancelled"}', next_attempt_at = NULL,
    lease_owner = NULL, lease_expires_at = NULL, heartbeat_at = NULL,
    completed_at = ?1
WHERE id = ?2 AND status = ?3
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 1, to_milliseconds(request.cancelled_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity cancellation time"));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 2, request.activity_id_, "bind cancelled activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound =
          bind_text(connection, update_activity.get(), 3, activity_status_name(current_status), "bind prior activity status");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(update_activity.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity changed during cancellation"));
  }

  workflow_repository runs(*_database);
  auto                run = runs.run((**current).run_id_);
  if (!run) {
    rollback(connection);
    return std::unexpected(std::move(run.error()));
  }
  if (!*run || (**run).status_ != run_status::waiting_activity) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run is not waiting for the cancelled activity"));
  }
  auto sequence = sqlite_integer((**run).last_event_sequence_, "activity cancellation event sequence");
  if (!sequence) {
    rollback(connection);
    return std::unexpected(std::move(sequence.error()));
  }
  statement update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = CASE WHEN control_intent = 'pause' THEN status ELSE 'runnable' END,
    updated_at = ?1
WHERE id = ?2 AND status = 'waiting_activity' AND last_event_sequence = ?3
  AND control_intent IS NOT 'cancel'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.cancelled_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind cancelled activity run time"));
  }
  if (auto bound = bind_text(connection, update_run.get(), 2, (**current).run_id_, "bind cancelled activity run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 3, *sequence) != SQLITE_OK || sqlite3_step(update_run.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run changed during activity cancellation"));
  }
  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = (**current).run_id_,
      .sequence_           = (**run).last_event_sequence_ + 1,
      .event_type_         = "activity.cancelled",
      .command_key_        = (**current).command_key_,
      .activity_id_        = request.activity_id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.event_payload_json_,
      .created_at_         = request.cancelled_at_,
  };
  if (auto inserted_event = insert_event(connection, event); !inserted_event) {
    auto failure = std::move(inserted_event.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  const auto cancel_run_id = std::string((**current).run_id_);
  const auto cancel_seq    = (**run).last_event_sequence_ + 1U;
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity cancellation"); !committed) {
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
      snap(cancel_run_id, cancel_seq);
    }
  }
  auto cancelled = find(request.activity_id_);
  if (!cancelled) {
    return std::unexpected(std::move(cancelled.error()));
  }
  if (!*cancelled) {
    return std::unexpected(error(error_code::sqlite, "cancelled activity cannot be read back"));
  }
  return std::move(**cancelled);
}

auto activity_repository::fire_due_timers(timestamp now) -> std::expected<std::size_t, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot fire timers in a closed database"));
  }
  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin durable timer scan"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, activity_id, fire_at, status, created_at, fired_at
FROM durable_timers
WHERE status = 'pending' AND fire_at <= ?1
  AND EXISTS (
    SELECT 1
    FROM activities
    INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
    WHERE activities.id = durable_timers.activity_id
      AND workflow_runs.control_intent IS NULL
      AND workflow_runs.cancellation_generation = activities.cancellation_generation
  )
ORDER BY fire_at, id
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(query.get(), 1, to_milliseconds(now)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind durable timer scan time"));
  }
  std::vector<durable_timer> due;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      auto failure = sqlite_error(connection, "read due durable timers");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
    auto timer = read_timer_row(query.get());
    if (!timer) {
      rollback(connection);
      return std::unexpected(std::move(timer.error()));
    }
    due.push_back(std::move(*timer));
  }

  for (const auto& timer : due) {
    statement fire;
    if (auto prepared = fire.prepare(connection, R"sql(
UPDATE durable_timers
SET status = 'fired', fired_at = ?1
WHERE id = ?2 AND status = 'pending'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (sqlite3_bind_int64(fire.get(), 1, to_milliseconds(now)) != SQLITE_OK) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "bind durable timer fire time"));
    }
    if (auto bound = bind_text(connection, fire.get(), 2, timer.id_, "bind fired durable timer id"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(fire.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "durable timer changed during firing"));
    }

    statement release;
    if (auto prepared = release.prepare(connection, R"sql(
UPDATE activities
SET status = 'pending', next_attempt_at = NULL
WHERE id = ?1 AND status = 'waiting_retry' AND next_attempt_at = ?2
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, release.get(), 1, timer.activity_id_, "bind retry activity id"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(release.get(), 2, to_milliseconds(timer.fire_at_)) != SQLITE_OK ||
        sqlite3_step(release.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "retry activity changed while its timer fired"));
    }
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit durable timer scan"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  return due.size();
}

auto activity_repository::expire_timed_out(timestamp now, const std::function<std::string()>& new_event_id)
    -> std::expected<std::size_t, error> {
  return expire_due(now, new_event_id, R"sql(
SELECT activities.id, activities.run_id, activities.command_key, workflow_runs.last_event_sequence
FROM activities
INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
WHERE activities.status IN ('pending', 'waiting_retry') AND activities.timeout_at IS NOT NULL
  AND activities.timeout_at <= ?1
  AND workflow_runs.status = 'waiting_activity'
  AND workflow_runs.control_intent IS NULL
  AND workflow_runs.cancellation_generation = activities.cancellation_generation
ORDER BY activities.timeout_at, activities.id
)sql",
                    "'pending', 'waiting_retry'",
                    R"json({"code":"activity_timed_out","message":"the activity's timeout passed","retryable":false})json");
}

auto activity_repository::expire_parks(timestamp now, const std::function<std::string()>& new_event_id)
    -> std::expected<std::size_t, error> {
  // A park with a deadline that nobody reconciled by then becomes the failure it would have been.
  return expire_due(
      now, new_event_id, R"sql(
SELECT activities.id, activities.run_id, activities.command_key, workflow_runs.last_event_sequence
FROM activities
INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
WHERE activities.status = 'reconciliation_required'
  AND EXISTS (SELECT 1 FROM activity_park_deadlines
              WHERE activity_park_deadlines.activity_id = activities.id AND activity_park_deadlines.expires_at <= ?1)
  AND workflow_runs.status = 'waiting_activity'
  AND workflow_runs.control_intent IS NULL
  AND workflow_runs.cancellation_generation = activities.cancellation_generation
ORDER BY activities.id
)sql",
      "'reconciliation_required'",
      R"json({"code":"effect_outcome_unknown","message":"a once call's outcome stayed unclear past the park timeout","retryable":false})json");
}

auto activity_repository::expire_due(timestamp now, const std::function<std::string()>& new_event_id, std::string_view scan,
                                     std::string_view statuses, std::string_view error_json)
    -> std::expected<std::size_t, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot expire activities in a closed database"));
  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity deadline scan"); !begun)
    return std::unexpected(std::move(begun.error()));
  // The run filter is fire_due_timers' own: a paused or cancelling run's activities wait for its control to settle.
  auto notified = fail_due_activities(connection, scan, statuses, error_json, now, new_event_id);
  if (!notified) {
    rollback(connection);
    return std::unexpected(std::move(notified.error()));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity deadlines"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  event_hook snap;
  {
    std::scoped_lock lock(_hook_mutex);
    snap = _hook;
  }
  if (snap)
    for (auto const& [run_id, sequence] : *notified)
      snap(run_id, sequence);
  return notified->size();
}

auto activity_repository::resource_budget(std::string_view root_run_id) const
    -> std::expected<std::optional<run_resource_budget>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read a resource budget from a closed database"));
  statement query;
  if (auto prepared = query.prepare(_database->native_handle(), R"sql(
SELECT run_id, policy_fingerprint, legacy_unbounded, input_bytes_ceiling,
       result_bytes_ceiling, evidence_bytes_ceiling, activity_concurrency_ceiling,
       attempt_ceiling, run_deadline_at, input_bytes_used, result_bytes_used, evidence_bytes_used,
       settled_attempts
FROM run_resource_budgets WHERE run_id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(_database->native_handle(), query.get(), 1, root_run_id, "bind resource budget root run"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto stepped = sqlite3_step(query.get());
  if (stepped == SQLITE_DONE)
    return std::optional<run_resource_budget>{};
  if (stepped != SQLITE_ROW)
    return std::unexpected(sqlite_error(_database->native_handle(), "read resource budget"));
  auto run_id      = required_text(query.get(), 0, "run_resource_budgets.run_id");
  auto fingerprint = required_text(query.get(), 1, "run_resource_budgets.policy_fingerprint");
  if (!run_id || !fingerprint)
    return std::unexpected(error(error_code::sqlite, "resource budget row is malformed"));
  const auto optional_size = [&](int column) -> std::optional<std::size_t> {
    return sqlite3_column_type(query.get(), column) == SQLITE_NULL
               ? std::nullopt
               : std::optional<std::size_t>{static_cast<std::size_t>(sqlite3_column_int64(query.get(), column))};
  };
  return std::optional<run_resource_budget>{run_resource_budget{
      .run_id_                       = std::move(*run_id),
      .policy_fingerprint_           = std::move(*fingerprint),
      .legacy_unbounded_             = sqlite3_column_int(query.get(), 2) != 0,
      .input_bytes_ceiling_          = optional_size(3),
      .result_bytes_ceiling_         = optional_size(4),
      .evidence_bytes_ceiling_       = optional_size(5),
      .activity_concurrency_ceiling_ = optional_size(6),
      .attempt_ceiling_              = optional_size(7),
      .run_deadline_at_              = sqlite3_column_type(query.get(), 8) == SQLITE_NULL
                                           ? std::nullopt
                                           : std::optional(from_milliseconds(sqlite3_column_int64(query.get(), 8))),
      .input_bytes_used_             = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 9)),
      .result_bytes_used_            = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 10)),
      .evidence_bytes_used_          = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 11)),
      .settled_attempts_             = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 12)),
  }};
}

auto activity_repository::reconcile_resource(const reconcile_activity_resource_request& request) -> std::expected<void, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot reconcile resources in a closed database"));
  auto* connection = _database->native_handle();
  if (auto valid = validate_canonical_json_value(connection, request.completion_evidence_json_,
                                                 request.completion_evidence_json_.size(), "resource reconciliation evidence");
      !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  if (request.evidence_bytes_used_ != request.completion_evidence_json_.size()) {
    return std::unexpected(
        error(error_code::invalid_data, "resource reconciliation evidence usage must equal its canonical byte length"));
  }
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin resource reconciliation"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement settle;
  if (auto prepared = settle.prepare(connection, R"sql(
UPDATE activity_attempt_resource_reservations
SET status = 'settled', input_bytes_used = ?1, result_bytes_used = ?2,
    evidence_bytes_used = ?3, completion_evidence_json = ?4, settled_at = ?5,
    overran = (?2 > result_bytes_reserved OR ?3 > evidence_bytes_reserved)
WHERE attempt_id = ?6 AND status = 'uncertain' AND ?1 <= input_bytes_reserved
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  const auto bind_size = [&](int index, std::size_t value) -> bool {
    return value <= static_cast<std::size_t>(std::numeric_limits<sqlite3_int64>::max()) &&
           sqlite3_bind_int64(settle.get(), index, static_cast<sqlite3_int64>(value)) == SQLITE_OK;
  };
  if (!bind_size(1, request.input_bytes_used_) || !bind_size(2, request.result_bytes_used_) ||
      !bind_size(3, request.evidence_bytes_used_) ||
      sqlite3_bind_int64(settle.get(), 5, to_milliseconds(request.settled_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind resource reconciliation usage"));
  }
  if (auto bound = bind_text(connection, settle.get(), 4, request.completion_evidence_json_, "bind reconciliation evidence");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, settle.get(), 6, request.attempt_id_, "bind reconciled resource attempt"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(settle.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    statement prior;
    if (auto prepared = prior.prepare(connection, R"sql(
SELECT input_bytes_used, result_bytes_used, evidence_bytes_used, completion_evidence_json
FROM activity_attempt_resource_reservations
WHERE attempt_id = ?1 AND status = 'settled'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, prior.get(), 1, request.attempt_id_, "bind prior reconciled resource attempt");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(prior.get()) == SQLITE_ROW &&
        static_cast<std::size_t>(sqlite3_column_int64(prior.get(), 0)) == request.input_bytes_used_ &&
        static_cast<std::size_t>(sqlite3_column_int64(prior.get(), 1)) == request.result_bytes_used_ &&
        static_cast<std::size_t>(sqlite3_column_int64(prior.get(), 2)) == request.evidence_bytes_used_ &&
        reinterpret_cast<const char*>(sqlite3_column_text(prior.get(), 3)) == request.completion_evidence_json_) {
      if (auto committed = execute_sql(connection, "COMMIT", "observe repeated resource reconciliation"); !committed) {
        rollback(connection);
        return std::unexpected(std::move(committed.error()));
      }
      return {};
    }
    rollback(connection);
    return std::unexpected(
        error(error_code::conflict, "resource reconciliation is stale, conflicting, or exceeds its reserved input"));
  }
  statement charge;
  if (auto prepared = charge.prepare(connection, R"sql(
UPDATE run_resource_budgets
SET input_bytes_used = input_bytes_used + (SELECT input_bytes_used FROM activity_attempt_resource_reservations WHERE attempt_id = ?1),
    result_bytes_used = result_bytes_used + (SELECT result_bytes_used FROM activity_attempt_resource_reservations WHERE attempt_id = ?1),
    evidence_bytes_used = evidence_bytes_used + (SELECT evidence_bytes_used FROM activity_attempt_resource_reservations WHERE attempt_id = ?1),
    settled_attempts = settled_attempts + 1
WHERE run_id = (SELECT run_id FROM activity_attempt_resource_reservations WHERE attempt_id = ?1)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, charge.get(), 1, request.attempt_id_, "bind reconciled budget attempt"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(charge.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::sqlite, "reconciled reservation has no root budget"));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit resource reconciliation"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  return {};
}

auto activity_repository::resource_reservation(std::string_view attempt_id) const
    -> std::expected<std::optional<activity_attempt_resource_reservation>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read a resource reservation from a closed database"));
  statement query;
  if (auto prepared = query.prepare(_database->native_handle(), R"sql(
SELECT attempt_id, run_id, input_bytes_reserved, result_bytes_reserved,
       evidence_bytes_reserved, status, overran
FROM activity_attempt_resource_reservations WHERE attempt_id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(_database->native_handle(), query.get(), 1, attempt_id, "bind resource reservation attempt"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto stepped = sqlite3_step(query.get());
  if (stepped == SQLITE_DONE)
    return std::optional<activity_attempt_resource_reservation>{};
  if (stepped != SQLITE_ROW)
    return std::unexpected(sqlite_error(_database->native_handle(), "read resource reservation"));
  auto id     = required_text(query.get(), 0, "activity_attempt_resource_reservations.attempt_id");
  auto run    = required_text(query.get(), 1, "activity_attempt_resource_reservations.run_id");
  auto status = required_text(query.get(), 5, "activity_attempt_resource_reservations.status");
  if (!id || !run || !status)
    return std::unexpected(error(error_code::sqlite, "resource reservation row is malformed"));
  return std::optional<activity_attempt_resource_reservation>{activity_attempt_resource_reservation{
      .attempt_id_              = std::move(*id),
      .run_id_                  = std::move(*run),
      .input_bytes_reserved_    = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 2)),
      .result_bytes_reserved_   = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 3)),
      .evidence_bytes_reserved_ = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 4)),
      .status_                  = std::move(*status),
      .overran_                 = sqlite3_column_int(query.get(), 6) != 0,
  }};
}

auto activity_repository::publish_effect_record(const publish_effect_record_request& request)
    -> std::expected<published_effect_record, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot publish an effect record in a closed database"));
  }
  if (auto valid = validate_effect_record(request); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin effect record publication"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }

  // An exact repeat is answered before the fence is read: returning a record that is already
  // durably committed admits nothing new, so idempotency must not depend on still owning the lease.
  statement existing;
  if (auto prepared =
          existing.prepare(connection, std::format("{}WHERE attempt_id = ?1 AND operation_key = ?2\n", effect_record_columns));
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array existing_texts{
      std::tuple{1, std::string_view(request.attempt_id_), std::string_view("bind effect record attempt")},
      std::tuple{2, std::string_view(request.operation_key_), std::string_view("bind effect record operation key")},
  };
  for (const auto& [index, text, context] : existing_texts) {
    if (auto bound = bind_text(connection, existing.get(), index, text, context); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  const auto found = sqlite3_step(existing.get());
  if (found == SQLITE_ROW) {
    auto committed = read_effect_record_row(existing.get());
    if (!committed) {
      rollback(connection);
      return std::unexpected(std::move(committed.error()));
    }
    if (committed->kind_ != request.kind_ || committed->content_json_ != request.content_json_ ||
        committed->content_sha256_ != request.content_sha256_ || committed->staged_object_key_ != request.staged_object_key_ ||
        committed->terminal_ != request.terminal_ || committed->process_identity_ != request.process_identity_) {
      rollback(connection);
      return std::unexpected(
          error(error_code::conflict, "an effect record operation key cannot be republished with different content"));
    }
    if (auto done = execute_sql(connection, "COMMIT", "commit effect record replay"); !done) {
      rollback(connection);
      return std::unexpected(std::move(done.error()));
    }
    return published_effect_record{.record_ = std::move(*committed), .replayed_ = true};
  }
  if (found != SQLITE_DONE) {
    auto failure = sqlite_error(connection, "select existing effect record");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }

  statement fence;
  if (auto prepared = fence.prepare(connection, R"sql(
SELECT lease_generation, cancellation_generation, status FROM activities WHERE id = ?1
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, fence.get(), 1, request.activity_id_, "bind effect record activity"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  const auto fenced = sqlite3_step(fence.get());
  if (fenced == SQLITE_DONE) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, "cannot publish an effect record for an unknown activity"));
  }
  if (fenced != SQLITE_ROW) {
    auto failure = sqlite_error(connection, "read effect record activity fence");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  const auto live_lease        = static_cast<std::uint64_t>(sqlite3_column_int64(fence.get(), 0));
  const auto live_cancellation = static_cast<std::uint64_t>(sqlite3_column_int64(fence.get(), 1));
  auto       live_status_text  = required_text(fence.get(), 2, "activities.status");
  if (!live_status_text) {
    rollback(connection);
    return std::unexpected(std::move(live_status_text.error()));
  }
  auto live_status = parse_activity_status(*live_status_text);
  if (!live_status) {
    rollback(connection);
    return std::unexpected(std::move(live_status.error()));
  }
  const auto current =
      live_lease == request.expected_lease_generation_ && live_cancellation == request.expected_cancellation_generation_;
  // An activity that has reached a terminal status is obsolete for admission whatever its
  // generations say. `cancel` moves neither generation, so a generation comparison alone would let a
  // handler that outlived a direct cancel publish an admitted `intent` -- the store telling it a
  // brand-new effect is authorized on an activity nobody will ever accept a result for -- or a
  // `checkpoint`, which asserts live ownership it no longer holds. The fence for *admitting an
  // effect* is therefore the generations together with the activity's own status.
  const auto terminated = *live_status == activity_status::completed || *live_status == activity_status::failed ||
                          *live_status == activity_status::cancelled || *live_status == activity_status::abandoned;
  // An obsolete generation may document a prior effect but may never admit a new one, and a
  // checkpoint under a dead fence would assert live ownership the publisher no longer holds.
  if ((!current || terminated) && request.kind_ != effect_record_kind::evidence) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "an obsolete generation or terminal activity cannot admit a new effect "
                                                       "or assert process ownership"));
  }
  const auto disposition = current ? effect_record_disposition::admitted : effect_record_disposition::documentary;

  // An attempt admits at most one operation. The per-attempt effect disposition is folded
  // by ORing an admitted intent, any checkpoint and any terminal record across the attempt's
  // records, which is only sound while those records describe a single operation. A second admitted
  // operation would let one operation's terminal evidence classify the attempt `resolved` while
  // another operation's effect is still unaccounted for -- exactly the masking the activity-level
  // "most blocking attempt wins" rule exists to prevent, reappearing one level down. Publishing an
  // identical intent under the same key already returned above, so this refuses only a genuinely
  // second operation. A handler needing two effects uses two attempts or one composite operation.
  if (request.kind_ == effect_record_kind::intent && disposition == effect_record_disposition::admitted) {
    statement admitted;
    if (auto prepared = admitted.prepare(connection, R"sql(
SELECT count(*) FROM activity_effect_records
WHERE attempt_id = ?1 AND record_kind = 'intent' AND disposition = 'admitted'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, admitted.get(), 1, request.attempt_id_, "bind admitted intent attempt"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(admitted.get()) != SQLITE_ROW) {
      auto failure = sqlite_error(connection, "count admitted attempt intents");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
    if (sqlite3_column_int64(admitted.get(), 0) != 0) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "an attempt may admit at most one operation, so a second intent "
                                                         "under a different operation key cannot be admitted"));
    }
    // An admitted intent is the handler's permission to start its effect, so it records the
    // dispatch in the same transaction. A worker leaves an attempt `not_dispatched` for a handler that
    // declares it starts nothing before this commit; any other attempt is already `dispatched`.
    statement dispatched;
    if (auto prepared = dispatched.prepare(connection, R"sql(
UPDATE activity_attempts SET dispatch_state = 'dispatched'
WHERE id = ?1 AND dispatch_state = 'not_dispatched'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, dispatched.get(), 1, request.attempt_id_, "bind dispatched intent attempt"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(dispatched.get()) != SQLITE_DONE) {
      auto failure = sqlite_error(connection, "record the dispatch of an admitted intent");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
  }

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO activity_effect_records (
    id, activity_id, attempt_id, operation_key, record_kind, content_json,
    content_sha256, cancellation_generation, lease_generation, disposition,
    staged_object_key, published_at, terminal, process_pid,
    process_start_token, process_group
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array insert_texts{
      std::tuple{1, std::string_view(request.id_), std::string_view("bind effect record id")},
      std::tuple{2, std::string_view(request.activity_id_), std::string_view("bind effect record activity")},
      std::tuple{3, std::string_view(request.attempt_id_), std::string_view("bind effect record attempt")},
      std::tuple{4, std::string_view(request.operation_key_), std::string_view("bind effect record operation key")},
      std::tuple{5, effect_record_kind_name(request.kind_), std::string_view("bind effect record kind")},
      std::tuple{6, std::string_view(request.content_json_), std::string_view("bind effect record content")},
      std::tuple{7, std::string_view(request.content_sha256_), std::string_view("bind effect record digest")},
      std::tuple{10, effect_record_disposition_name(disposition), std::string_view("bind effect record disposition")},
  };
  for (const auto& [index, text, context] : insert_texts) {
    if (auto bound = bind_text(connection, insert.get(), index, text, context); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (request.staged_object_key_) {
    if (auto bound = bind_text(connection, insert.get(), 11, *request.staged_object_key_, "bind effect record staging reference");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  } else if (sqlite3_bind_null(insert.get(), 11) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind absent effect record staging reference"));
  }
  if (request.process_identity_) {
    const std::array identity_texts{
        std::tuple{15, std::string_view(request.process_identity_->start_token_),
                   std::string_view("bind effect record process start token")},
        std::tuple{16, std::string_view(request.process_identity_->process_group_),
                   std::string_view("bind effect record process group")},
    };
    for (const auto& [index, text, context] : identity_texts) {
      if (auto bound = bind_text(connection, insert.get(), index, text, context); !bound) {
        rollback(connection);
        return std::unexpected(std::move(bound.error()));
      }
    }
    if (sqlite3_bind_int64(insert.get(), 14, request.process_identity_->pid_) != SQLITE_OK) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "bind effect record process identifier"));
    }
  } else if (sqlite3_bind_null(insert.get(), 14) != SQLITE_OK || sqlite3_bind_null(insert.get(), 15) != SQLITE_OK ||
             sqlite3_bind_null(insert.get(), 16) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind absent effect record process identity"));
  }
  auto cancellation = sqlite_integer(request.expected_cancellation_generation_, "effect record cancellation generation");
  if (!cancellation) {
    rollback(connection);
    return std::unexpected(std::move(cancellation.error()));
  }
  auto lease = sqlite_integer(request.expected_lease_generation_, "effect record lease generation");
  if (!lease) {
    rollback(connection);
    return std::unexpected(std::move(lease.error()));
  }
  if (sqlite3_bind_int64(insert.get(), 8, *cancellation) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 9, *lease) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 12, to_milliseconds(request.published_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 13, request.terminal_ ? 1 : 0) != SQLITE_OK || sqlite3_step(insert.get()) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "insert activity effect record");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (auto done = execute_sql(connection, "COMMIT", "commit effect record publication"); !done) {
    rollback(connection);
    return std::unexpected(std::move(done.error()));
  }
  return published_effect_record{
      .record_ =
          activity_effect_record{
              .id_                      = request.id_,
              .activity_id_             = request.activity_id_,
              .attempt_id_              = request.attempt_id_,
              .operation_key_           = request.operation_key_,
              .kind_                    = request.kind_,
              .content_json_            = request.content_json_,
              .content_sha256_          = request.content_sha256_,
              .cancellation_generation_ = request.expected_cancellation_generation_,
              .lease_generation_        = request.expected_lease_generation_,
              .disposition_             = disposition,
              .terminal_                = request.terminal_,
              .process_identity_        = request.process_identity_,
              .staged_object_key_       = request.staged_object_key_,
              .published_at_            = request.published_at_,
          },
      .replayed_ = false,
  };
}

auto activity_repository::effect_records(std::string_view activity_id) const
    -> std::expected<std::vector<activity_effect_record>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read effect records from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared =
          query.prepare(connection, std::format("{}WHERE activity_id = ?1\nORDER BY published_at, id\n", effect_record_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, activity_id, "bind effect record activity"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  return read_effect_records(connection, query.get(), "select activity effect records");
}

auto activity_repository::attempt_effect_records(std::string_view attempt_id) const
    -> std::expected<std::vector<activity_effect_record>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read effect records from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared =
          query.prepare(connection, std::format("{}WHERE attempt_id = ?1\nORDER BY published_at, id\n", effect_record_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, attempt_id, "bind effect record attempt"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  return read_effect_records(connection, query.get(), "select attempt effect records");
}

auto activity_repository::reclaimable_staged_objects(const std::vector<std::string>& candidates) const
    -> std::expected<std::vector<std::string>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot inspect staged objects in a closed database"));
  }
  if (candidates.empty()) {
    return std::vector<std::string>{};
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT DISTINCT candidate.value
FROM json_each(?1) AS candidate
WHERE NOT EXISTS (
    SELECT 1 FROM activity_effect_records
    WHERE activity_effect_records.staged_object_key = candidate.value
)
ORDER BY candidate.value
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  const auto encoded = contract_id_array(candidates);
  if (auto bound = bind_text(connection, query.get(), 1, encoded, "bind staged object candidates"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<std::string> reclaimable;
  while (true) {
    const auto stepped = sqlite3_step(query.get());
    if (stepped == SQLITE_DONE) {
      break;
    }
    if (stepped != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "select reclaimable staged objects"));
    }
    auto key = required_text(query.get(), 0, "reclaimable staged object key");
    if (!key) {
      return std::unexpected(error(error_code::sqlite, "reclaimable staged object row is malformed"));
    }
    reclaimable.push_back(std::move(*key));
  }
  return reclaimable;
}

auto activity_repository::next_deadline() const -> std::expected<std::optional<timestamp>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read deadlines from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  // The timer filter is fire_due_timers' own, so a timer that scan would skip is not a deadline.
  if (auto prepared = query.prepare(connection, R"sql(
SELECT min(deadline) FROM (
  SELECT min(fire_at) AS deadline
  FROM durable_timers
  WHERE status = 'pending'
    AND EXISTS (
      SELECT 1
      FROM activities
      INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
      WHERE activities.id = durable_timers.activity_id
        AND workflow_runs.control_intent IS NULL
        AND workflow_runs.cancellation_generation = activities.cancellation_generation
    )
  UNION ALL
  SELECT min(lease_expires_at) AS deadline
  FROM activities
  WHERE status = 'running'
  UNION ALL
  SELECT min(workflow_signal_waits.timeout_at) AS deadline
  FROM workflow_signal_waits
  INNER JOIN workflow_runs ON workflow_runs.id = workflow_signal_waits.run_id
  WHERE workflow_signal_waits.status = 'open' AND workflow_signal_waits.timeout_at IS NOT NULL
    AND workflow_runs.status = 'waiting_signal' AND workflow_runs.control_intent IS NULL
  UNION ALL
  SELECT min(durable_timers.fire_at) AS deadline
  FROM durable_timers
  INNER JOIN workflow_runs ON workflow_runs.id = durable_timers.run_id
  WHERE durable_timers.timer_type = 'workflow_sleep' AND durable_timers.status = 'pending'
    AND workflow_runs.status = 'waiting_timer' AND workflow_runs.control_intent IS NULL
  UNION ALL
  SELECT min(activities.timeout_at) AS deadline
  FROM activities
  INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
  WHERE activities.status IN ('pending', 'waiting_retry') AND activities.timeout_at IS NOT NULL
    AND workflow_runs.status = 'waiting_activity'
    AND workflow_runs.control_intent IS NULL
    AND workflow_runs.cancellation_generation = activities.cancellation_generation
  UNION ALL
  -- A worker says again what it serves before that lapses, or the requests it could take would be passed.
  SELECT min(expires_at) AS deadline
  FROM pool_workers
  WHERE EXISTS (SELECT 1 FROM pool_requests WHERE blocked_since IS NOT NULL)
  UNION ALL
  SELECT min(lease_expires_at) AS deadline
  FROM pool_requests
  WHERE lease_expires_at IS NOT NULL AND EXISTS (SELECT 1 FROM pool_requests WHERE state = 'waiting')
  UNION ALL
  SELECT min(activity_park_deadlines.expires_at) AS deadline
  FROM activity_park_deadlines
  INNER JOIN activities ON activities.id = activity_park_deadlines.activity_id
  INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
  WHERE activities.status = 'reconciliation_required'
    AND workflow_runs.status = 'waiting_activity'
    AND workflow_runs.control_intent IS NULL
    AND workflow_runs.cancellation_generation = activities.cancellation_generation
)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read the next activity deadline"));
  }
  if (sqlite3_column_type(query.get(), 0) == SQLITE_NULL) {
    return std::optional<timestamp>{};
  }
  return std::optional{from_milliseconds(sqlite3_column_int64(query.get(), 0))};
}

namespace {

// A count of the timers a pass would fire, as one scalar expression. The filters are `next_deadline`'s for the same
// timers, so a timer counted here is one a pass will fire.
constexpr std::string_view armed_timers_expression = R"sql(
  (SELECT count(*)
   FROM durable_timers
   WHERE status = 'pending'
     AND EXISTS (
       SELECT 1
       FROM activities
       INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
       WHERE activities.id = durable_timers.activity_id
         AND workflow_runs.control_intent IS NULL
         AND workflow_runs.cancellation_generation = activities.cancellation_generation
     ))
  +
  (SELECT count(*)
   FROM durable_timers
   INNER JOIN workflow_runs ON workflow_runs.id = durable_timers.run_id
   WHERE durable_timers.timer_type = 'workflow_sleep' AND durable_timers.status = 'pending'
     AND workflow_runs.status = 'waiting_timer' AND workflow_runs.control_intent IS NULL)
)sql";

} // namespace

auto activity_repository::armed_timers() const -> std::expected<std::size_t, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read timers from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, std::format("SELECT {}", armed_timers_expression)); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "count the armed timers"));
  }
  return static_cast<std::size_t>(sqlite3_column_int64(query.get(), 0));
}

auto activity_repository::backlog() const -> std::expected<store::backlog, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read the backlog of a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, std::format(R"sql(
SELECT
  (SELECT count(*) FROM workflow_runs WHERE status IN ('pending', 'runnable')),
  (SELECT count(*) FROM workflow_runs WHERE status = 'running'),
  (SELECT count(*) FROM workflow_runs WHERE status IN
     ('waiting_activity', 'waiting_retry', 'waiting_user', 'waiting_children', 'waiting_timer', 'waiting_signal')),
  (SELECT count(*) FROM workflow_runs WHERE status IN ('suspended', 'paused')),
  (SELECT count(*) FROM activities WHERE status = 'pending'),
  (SELECT count(*) FROM activities WHERE status = 'reconciliation_required'),
  {}
)sql",
                                                            armed_timers_expression));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "count the backlog"));
  }
  auto const count = [&](int column) { return static_cast<std::size_t>(sqlite3_column_int64(query.get(), column)); };
  return store::backlog{.runs_pending_       = count(0),
                        .runs_running_       = count(1),
                        .runs_waiting_       = count(2),
                        .runs_suspended_     = count(3),
                        .activities_pending_ = count(4),
                        .activities_parked_  = count(5),
                        .timers_armed_       = count(6)};
}

auto activity_repository::recover_expired(timestamp now) -> std::expected<activity_recovery, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot recover activities in a closed database"));
  }
  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin expired activity recovery"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, run_id, command_key, activity_type, effect_class, idempotency_key,
       reconciliation_policy_json, late_result_policy_json, status, input_json,
       input_sha256, result_json, error_json, retry_policy_json, timeout_at,
       next_attempt_at, lease_owner, lease_expires_at, heartbeat_at,
       lease_generation, cancellation_generation, attempt_count, created_at,
       started_at, completed_at, contract_id
FROM activities
WHERE status = 'running' AND lease_expires_at <= ?1
ORDER BY lease_expires_at, id
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(query.get(), 1, to_milliseconds(now)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind expired activity recovery time"));
  }
  std::vector<activity> expired;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      auto failure = sqlite_error(connection, "read expired activities");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
    auto record = read_activity_row(query.get());
    if (!record) {
      rollback(connection);
      return std::unexpected(std::move(record.error()));
    }
    expired.push_back(std::move(*record));
  }

  activity_recovery recovery{};
  for (const auto& record : expired) {
    statement dispatch_query;
    if (auto prepared = dispatch_query.prepare(connection, R"sql(
SELECT dispatch_state
FROM activity_attempts
WHERE activity_id = ?1 AND lease_generation = ?2 AND status = 'running'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, dispatch_query.get(), 1, record.id_, "bind expired dispatch activity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    auto generation = sqlite_integer(record.lease_generation_, "expired activity generation");
    if (!generation || sqlite3_bind_int64(dispatch_query.get(), 2, *generation) != SQLITE_OK ||
        sqlite3_step(dispatch_query.get()) != SQLITE_ROW) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "expired activity attempt cannot be inspected"));
    }
    auto dispatch_text = required_text(dispatch_query.get(), 0, "activity_attempts.dispatch_state");
    if (!dispatch_text) {
      rollback(connection);
      return std::unexpected(std::move(dispatch_text.error()));
    }
    auto dispatch = parse_dispatch(*dispatch_text);
    if (!dispatch) {
      rollback(connection);
      return std::unexpected(std::move(dispatch.error()));
    }
    sqlite3_reset(dispatch_query.get());

    // The durable effect record, not the dispatch enum, is what this host actually knows
    // about the outside world. Read the two facts recovery depends on for the expiring attempt.
    statement evidence_query;
    if (auto prepared = evidence_query.prepare(connection, R"sql(
SELECT
  coalesce(max(record_kind = 'intent' AND disposition = 'admitted'), 0),
  coalesce(max(terminal = 1 AND disposition = 'admitted'), 0)
FROM activity_effect_records
WHERE attempt_id = (
  SELECT id FROM activity_attempts WHERE activity_id = ?1 AND lease_generation = ?2
)
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, evidence_query.get(), 1, record.id_, "bind expired evidence activity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(evidence_query.get(), 2, *generation) != SQLITE_OK ||
        sqlite3_step(evidence_query.get()) != SQLITE_ROW) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "expired activity effect records cannot be inspected"));
    }
    const auto admitted_effect = sqlite3_column_int64(evidence_query.get(), 0) != 0;
    const auto proven_outcome  = sqlite3_column_int64(evidence_query.get(), 1) != 0;

    // Terminal evidence makes repetition unnecessary for every effect class: the outcome is already
    // proven, so the activity is parked for acceptance rather than handed back to a worker that
    // would redo work whose result is known.
    //
    // An admitted intent contradicts `not_dispatched`. Because no effect may start before its
    // intent commits, an admitted intent proves an effect was admitted, and a missing intent is
    // the only proof of absence -- so `not_dispatched` must not grant retry once one exists.
    // `pure` and `idempotent` keep their frozen contract that repetition is safe.
    const auto repetition_is_safe = record.effect_ == activity_effect::pure || record.effect_ == activity_effect::idempotent;
    const auto retryable =
        !proven_outcome && (repetition_is_safe || (*dispatch == dispatch_state::not_dispatched && !admitted_effect));
    statement close_attempt;
    if (auto prepared = close_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET status = 'abandoned', error_class = 'lease_expired',
    error_message = 'worker lease expired', completed_at = ?1
WHERE activity_id = ?2 AND lease_generation = ?3 AND status = 'running'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (sqlite3_bind_int64(close_attempt.get(), 1, to_milliseconds(now)) != SQLITE_OK) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "bind abandoned attempt time"));
    }
    if (auto bound = bind_text(connection, close_attempt.get(), 2, record.id_, "bind abandoned attempt activity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (!generation || sqlite3_bind_int64(close_attempt.get(), 3, *generation) != SQLITE_OK ||
        sqlite3_step(close_attempt.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "expired activity attempt changed during recovery"));
    }

    statement retain_uncertain;
    if (auto prepared = retain_uncertain.prepare(connection, R"sql(
UPDATE activity_attempt_resource_reservations
SET status = 'uncertain'
WHERE attempt_id = (
  SELECT id FROM activity_attempts WHERE activity_id = ?1 AND lease_generation = ?2
) AND status = 'reserved'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, retain_uncertain.get(), 1, record.id_, "bind uncertain resource activity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(retain_uncertain.get(), 2, *generation) != SQLITE_OK ||
        sqlite3_step(retain_uncertain.get()) != SQLITE_DONE) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "retain uncertain resource reservation"));
    }

    statement recover;
    if (auto prepared = recover.prepare(connection, R"sql(
UPDATE activities
SET status = ?1,
    error_json = '{"code":"lease_expired","message":"worker lease expired"}',
    lease_owner = NULL, lease_expires_at = NULL, heartbeat_at = NULL
WHERE id = ?2 AND status = 'running' AND lease_generation = ?3
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    const auto recovered_status = retryable ? activity_status::pending : activity_status::reconciliation_required;
    if (auto bound =
            bind_text(connection, recover.get(), 1, activity_status_name(recovered_status), "bind recovered activity status");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, recover.get(), 2, record.id_, "bind recovered activity id"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(recover.get(), 3, *generation) != SQLITE_OK || sqlite3_step(recover.get()) != SQLITE_DONE ||
        sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "expired activity changed during recovery"));
    }
    if (retryable) {
      ++recovery.retryable_;
    } else {
      ++recovery.reconciliation_required_;
    }
    if (proven_outcome) {
      ++recovery.proven_;
    } else if (admitted_effect) {
      ++recovery.admitted_effects_;
    }
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit expired activity recovery"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  return recovery;
}

auto activity_repository::activities_requiring_reconciliation(std::size_t limit) const
    -> std::expected<std::vector<activity>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read parked activities from a closed database"));
  }
  if (limit == 0) {
    return std::vector<activity>{};
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, run_id, command_key, activity_type, effect_class, idempotency_key,
       reconciliation_policy_json, late_result_policy_json, status, input_json,
       input_sha256, result_json, error_json, retry_policy_json, timeout_at,
       next_attempt_at, lease_owner, lease_expires_at, heartbeat_at,
       lease_generation, cancellation_generation, attempt_count, created_at,
       started_at, completed_at, contract_id
FROM activities
WHERE status = 'reconciliation_required'
ORDER BY created_at, id
LIMIT ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  auto bounded = sqlite_integer(limit, "parked activity limit");
  if (!bounded) {
    return std::unexpected(std::move(bounded.error()));
  }
  if (sqlite3_bind_int64(query.get(), 1, *bounded) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind parked activity limit"));
  }
  std::vector<activity> parked;
  while (true) {
    const auto stepped = sqlite3_step(query.get());
    if (stepped == SQLITE_DONE) {
      break;
    }
    if (stepped != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read parked activities"));
    }
    auto record = read_activity_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    parked.push_back(std::move(*record));
  }
  return parked;
}

auto activity_repository::accept_reconciled_outcome(const accept_reconciled_outcome_request& request)
    -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot accept a reconciled outcome in a closed database"));
  }
  const auto canonical_evidence =
      request.evidence_json_.empty() ? std::string_view{"{}"} : std::string_view{request.evidence_json_};
  auto* connection = _database->native_handle();
  if (auto valid =
          validate_canonical_json_value(connection, request.result_json_, request.result_json_.size(), "reconciled result");
      !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  if (auto valid = validate_canonical_json_value(connection, canonical_evidence, canonical_evidence.size(),
                                                 "reconciled acceptance evidence");
      !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin reconciled outcome acceptance"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = find(request.activity_id_);
  if (!current) {
    rollback(connection);
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, "reconciled activity does not exist"));
  }

  // Acceptance happens once. A second pass over the same proof observes the committed result rather
  // than charging the run's capacity a second time.
  if ((**current).status_ == activity_status::completed) {
    if ((**current).result_json_ == request.result_json_) {
      if (auto committed = execute_sql(connection, "COMMIT", "observe repeated reconciled acceptance"); !committed) {
        rollback(connection);
        return std::unexpected(std::move(committed.error()));
      }
      return std::move(**current);
    }
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "repeated reconciled acceptance changed its result"));
  }

  // Only parked work may be accepted. A cancelled, failed, or already-terminal activity keeps the
  // outcome it has: late proof documents what happened, it never overwrites a terminal state.
  if ((**current).status_ != activity_status::reconciliation_required) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "only an activity awaiting reconciliation can accept a proven outcome"));
  }

  // The proving attempt must belong to this activity, and it must actually have proven something.
  statement proof;
  if (auto prepared = proof.prepare(connection, R"sql(
SELECT count(*) FROM activity_effect_records
WHERE attempt_id = ?1 AND activity_id = ?2 AND record_kind = 'evidence' AND terminal = 1
  AND disposition = 'admitted'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array proof_identity{
      std::tuple{1, std::string_view(request.attempt_id_), std::string_view("bind reconciled proof attempt")},
      std::tuple{2, std::string_view(request.activity_id_), std::string_view("bind reconciled proof activity")},
  };
  for (const auto& [index, text, context] : proof_identity) {
    if (auto bound = bind_text(connection, proof.get(), index, text, context); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_step(proof.get()) != SQLITE_ROW || sqlite3_column_int64(proof.get(), 0) == 0) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "a reconciled outcome requires terminal evidence admitted under a live "
                                                       "fence; documentary proof documents a prior effect and creates no "
                                                       "eligibility"));
  }

  workflow_repository runs(*_database);
  auto                run = runs.run((**current).run_id_);
  if (!run) {
    rollback(connection);
    return std::unexpected(std::move(run.error()));
  }
  // A proof that arrives after cancellation cannot resurrect the run. The evidence stays readable;
  // only the state change is refused.
  if (!*run || (**run).status_ == run_status::cancelled || (**run).control_intent_ == run_control_intent::cancel ||
      (**run).cancellation_generation_ != (**current).cancellation_generation_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "reconciled acceptance crossed the owning run cancellation fence"));
  }
  if ((**run).status_ != run_status::waiting_activity) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run is not waiting for the reconciled activity"));
  }

  statement update_activity;
  if (auto prepared = update_activity.prepare(connection, R"sql(
UPDATE activities
SET status = 'completed', result_json = coalesce(result_json, ?1), error_json = NULL,
    lease_owner = NULL, lease_expires_at = NULL, heartbeat_at = NULL,
    completed_at = ?2
WHERE id = ?3 AND status = 'reconciliation_required'
  AND (result_json IS NULL OR result_json = ?1)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 1, request.result_json_, "bind reconciled result"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 2, to_milliseconds(request.accepted_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind reconciled acceptance time"));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 3, request.activity_id_, "bind reconciled activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(update_activity.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity changed or its result conflicts during reconciled acceptance"));
  }

  // The reservation recovery retained as `uncertain` is now resolved by evidence. Settling it here,
  // in the same transaction as the acceptance, is what makes proven capacity charged exactly once.
  // Unlike a worker completion, a proven outcome is not bounded by its reservation: the effect already
  // happened, so what it produced is charged in full and marked `overran`.
  statement settle_reservation;
  if (auto prepared = settle_reservation.prepare(connection, R"sql(
UPDATE activity_attempt_resource_reservations
SET status = 'settled', input_bytes_used = input_bytes_reserved,
    result_bytes_used = ?1, evidence_bytes_used = ?2,
    completion_evidence_json = ?3, settled_at = ?4,
    overran = (?1 > result_bytes_reserved OR ?2 > evidence_bytes_reserved)
WHERE attempt_id = ?5 AND status IN ('reserved', 'uncertain')
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(settle_reservation.get(), 1, static_cast<sqlite3_int64>(request.result_json_.size())) != SQLITE_OK ||
      sqlite3_bind_int64(settle_reservation.get(), 2, static_cast<sqlite3_int64>(canonical_evidence.size())) != SQLITE_OK ||
      sqlite3_bind_int64(settle_reservation.get(), 4, to_milliseconds(request.accepted_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind reconciled settlement time"));
  }
  if (auto bound = bind_text(connection, settle_reservation.get(), 3, canonical_evidence, "bind reconciled settlement evidence");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, settle_reservation.get(), 5, request.attempt_id_, "bind reconciled settled attempt");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(settle_reservation.get()) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "settle reconciled resource reservation");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (sqlite3_changes(connection) == 1) {
    statement charge_budget;
    if (auto prepared = charge_budget.prepare(connection, R"sql(
UPDATE run_resource_budgets
SET input_bytes_used = input_bytes_used + (
      SELECT input_bytes_used FROM activity_attempt_resource_reservations WHERE attempt_id = ?1
    ), result_bytes_used = result_bytes_used + (
      SELECT result_bytes_used FROM activity_attempt_resource_reservations WHERE attempt_id = ?1
    ), evidence_bytes_used = evidence_bytes_used + (
      SELECT evidence_bytes_used FROM activity_attempt_resource_reservations WHERE attempt_id = ?1
    ), settled_attempts = settled_attempts + 1
WHERE run_id = (SELECT run_id FROM activity_attempt_resource_reservations WHERE attempt_id = ?1)
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, charge_budget.get(), 1, request.attempt_id_, "bind reconciled charged attempt");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(charge_budget.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::sqlite, "reconciled resource reservation has no root budget"));
    }
  }

  auto run_sequence = sqlite_integer((**run).last_event_sequence_, "reconciled acceptance event sequence");
  if (!run_sequence) {
    rollback(connection);
    return std::unexpected(std::move(run_sequence.error()));
  }
  statement update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = CASE WHEN control_intent = 'pause' THEN status ELSE 'runnable' END,
    updated_at = ?1
WHERE id = ?2 AND status = 'waiting_activity' AND last_event_sequence = ?3
  AND control_intent IS NOT 'cancel' AND cancellation_generation = ?4
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.accepted_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind reconciled acceptance run time"));
  }
  if (auto bound = bind_text(connection, update_run.get(), 2, (**current).run_id_, "bind reconciled acceptance run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  auto run_cancellation_generation = sqlite_integer((**run).cancellation_generation_, "reconciled acceptance run fence");
  if (!run_cancellation_generation || sqlite3_bind_int64(update_run.get(), 3, *run_sequence) != SQLITE_OK ||
      sqlite3_bind_int64(update_run.get(), 4, *run_cancellation_generation) != SQLITE_OK ||
      sqlite3_step(update_run.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run changed during reconciled acceptance"));
  }

  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = (**current).run_id_,
      .sequence_           = (**run).last_event_sequence_ + 1,
      .event_type_         = "activity.completed",
      .command_key_        = (**current).command_key_,
      .activity_id_        = request.activity_id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.event_payload_json_,
      .created_at_         = request.accepted_at_,
  };
  if (auto inserted_event = insert_event(connection, event); !inserted_event) {
    auto failure = std::move(inserted_event.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  const auto accepted_run_id = std::string((**current).run_id_);
  const auto accepted_seq    = (**run).last_event_sequence_ + 1U;
  if (auto committed = execute_sql(connection, "COMMIT", "commit reconciled outcome acceptance"); !committed) {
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
      snap(accepted_run_id, accepted_seq);
    }
  }
  auto accepted = find(request.activity_id_);
  if (!accepted) {
    return std::unexpected(std::move(accepted.error()));
  }
  if (!*accepted) {
    return std::unexpected(error(error_code::not_found, "accepted activity disappeared"));
  }
  return std::move(**accepted);
}

auto activity_repository::clear_event_hook() noexcept -> void {
  std::scoped_lock lock(_hook_mutex);
  _hook = {};
}

auto activity_repository::checkpoint_result(std::string_view activity_id, std::string_view result_json)
    -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot checkpoint an activity in a closed database"));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin activity result checkpoint"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement checkpoint;
  if (auto prepared = checkpoint.prepare(connection, R"sql(
UPDATE activities
SET result_json = ?1
WHERE id = ?2
  AND status = 'running'
  AND (result_json IS NULL OR result_json = ?1)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, checkpoint.get(), 1, result_json, "bind activity result checkpoint"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, checkpoint.get(), 2, activity_id, "bind checkpoint activity"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(checkpoint.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "checkpoint activity result"));
  }
  if (sqlite3_changes(connection) != 1) {
    return std::unexpected(error(error_code::conflict, "activity is not running or holds a different result checkpoint"));
  }
  return transaction.commit("commit activity result checkpoint");
}

} // namespace centurion::engine::store
