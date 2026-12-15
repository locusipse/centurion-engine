/// @file
/// @brief Implements signals (ADR-0022): a run's inbox, `workflow.receive` waits, and settling them.
module;

#include <sqlite3.h>

module centurion.engine.store;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import :detail;

namespace centurion::engine::store {

using namespace detail;
using namespace sqlite;

namespace {

constexpr std::size_t   maximum_payload_bytes = 65'536;
constexpr std::int64_t  maximum_pending       = 1'000;
constexpr std::int64_t  maximum_timeout_ms    = 2'592'000'000;
constexpr std::uint64_t maximum_name_bytes    = 128;

auto valid_signal_name(std::string_view name) -> bool {
  return !name.empty() && name.size() <= maximum_name_bytes && std::ranges::all_of(name, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == ':' || c == '_' ||
           c == '-';
  });
}

// What a signal write needs to know about its run, read inside its transaction.
struct run_head {
  run_status    status_;
  bool          intent_;
  std::uint64_t sequence_;
};

auto read_head(sqlite3* connection, std::string_view run_id) -> std::expected<std::optional<run_head>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT status, control_intent IS NOT NULL, last_event_sequence FROM workflow_runs WHERE id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind signal run"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<run_head>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read a signal's run"));
  auto status_text = required_text(query.get(), 0, "workflow_runs.status");
  if (!status_text)
    return std::unexpected(std::move(status_text.error()));
  auto status = parse_status(*status_text);
  if (!status)
    return std::unexpected(std::move(status.error()));
  return std::optional{run_head{.status_   = *status,
                                .intent_   = sqlite3_column_int(query.get(), 1) != 0,
                                .sequence_ = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 2))}};
}

struct pending_signal {
  std::string   id_;
  std::uint64_t ordinal_;
  std::string   payload_json_;
};

// The oldest unconsumed signal of @p name in the run's inbox.
auto oldest_pending(sqlite3* connection, std::string_view run_id, std::string_view name)
    -> std::expected<std::optional<pending_signal>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, ordinal, payload_json FROM workflow_signals
WHERE run_id = ?1 AND name = ?2 AND status = 'pending'
ORDER BY ordinal LIMIT 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind inbox run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, name, "bind inbox name"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<pending_signal>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read a run's inbox"));
  auto id      = required_text(query.get(), 0, "workflow_signals.id");
  auto payload = required_text(query.get(), 2, "workflow_signals.payload_json");
  if (!id || !payload)
    return std::unexpected(error(error_code::sqlite, "inbox row is malformed"));
  return std::optional{pending_signal{.id_           = std::move(*id),
                                      .ordinal_      = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 1)),
                                      .payload_json_ = std::move(*payload)}};
}

struct open_wait {
  std::string command_key_;
  std::string name_;
};

// The run's open `workflow.receive`, if any: a run waits on at most one.
auto read_open_wait(sqlite3* connection, std::string_view run_id) -> std::expected<std::optional<open_wait>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT command_key, name FROM workflow_signal_waits WHERE run_id = ?1 AND status = 'open' LIMIT 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind wait run"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<open_wait>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read a run's open wait"));
  auto key  = required_text(query.get(), 0, "workflow_signal_waits.command_key");
  auto name = required_text(query.get(), 1, "workflow_signal_waits.name");
  if (!key || !name)
    return std::unexpected(error(error_code::sqlite, "wait row is malformed"));
  return std::optional{open_wait{.command_key_ = std::move(*key), .name_ = std::move(*name)}};
}

auto append(sqlite3* connection, std::string_view run_id, std::uint64_t sequence, std::string_view type,
            std::string_view command_key, std::string payload, std::string event_id, std::string_view correlation_id,
            timestamp at) -> std::expected<void, error> {
  return insert_event(connection, workflow_event{
                                      .id_                 = std::move(event_id),
                                      .run_id_             = std::string(run_id),
                                      .sequence_           = sequence,
                                      .event_type_         = std::string(type),
                                      .command_key_        = std::string(command_key),
                                      .activity_id_        = std::nullopt,
                                      .interaction_id_     = std::nullopt,
                                      .causation_event_id_ = std::nullopt,
                                      .correlation_id_     = std::string(correlation_id),
                                      .payload_json_       = std::move(payload),
                                      .created_at_         = at,
                                  });
}

// Moves a run between statuses, fenced on its sequence.
auto move_run(sqlite3* connection, std::string_view run_id, std::string_view from, std::string_view to, std::uint64_t sequence,
              timestamp at, std::string_view context) -> std::expected<void, error> {
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs SET status = ?1, updated_at = ?2
WHERE id = ?3 AND status = ?4 AND last_event_sequence = ?5 AND control_intent IS NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  auto fence = sqlite_integer(sequence, "signal run sequence");
  if (!fence)
    return std::unexpected(std::move(fence.error()));
  if (auto bound = bind_text(connection, update.get(), 1, to, "bind run status"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update.get(), 3, run_id, "bind run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update.get(), 4, from, "bind run status"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(at)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 5, *fence) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, context));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, std::format("workflow run changed: {}", context)));
  return {};
}

// Settles the wait @p command_key with the oldest @p signal: the signal is consumed, the wait received, and
// `signal.received` recorded after @p sequence. Returns the run's new sequence.
auto consume(sqlite3* connection, std::string_view run_id, std::string_view command_key, std::string_view name,
             const pending_signal& signal, std::uint64_t sequence, std::string event_id, std::string_view correlation_id,
             timestamp at) -> std::expected<std::uint64_t, error> {
  statement mark;
  if (auto prepared = mark.prepare(connection, R"sql(
UPDATE workflow_signals SET status = 'consumed', consumed_by_command_key = ?1, consumed_at = ?2
WHERE id = ?3 AND status = 'pending'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, mark.get(), 1, command_key, "bind consuming key"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, mark.get(), 3, signal.id_, "bind consumed signal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(mark.get(), 2, to_milliseconds(at)) != SQLITE_OK || sqlite3_step(mark.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "consume a signal"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "signal was consumed concurrently"));

  statement settle;
  if (auto prepared = settle.prepare(connection, R"sql(
UPDATE workflow_signal_waits SET status = 'received', signal_id = ?1, settled_at = ?2
WHERE run_id = ?3 AND command_key = ?4 AND status = 'open'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, settle.get(), 1, signal.id_, "bind received signal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, settle.get(), 3, run_id, "bind wait run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, settle.get(), 4, command_key, "bind wait key"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(settle.get(), 2, to_milliseconds(at)) != SQLITE_OK || sqlite3_step(settle.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "settle a wait with its signal"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "wait was settled concurrently"));

  const auto next = sequence + 1U;
  if (auto appended = append(connection, run_id, next, "signal.received", command_key,
                             std::format(R"json({{"command_key":{},"name":{},"ordinal":{},"payload":{},"schema_version":1,)json"
                                         R"json("signal_id":"{}"}})json",
                                         json_string_literal(command_key), json_string_literal(name), signal.ordinal_,
                                         signal.payload_json_, signal.id_),
                             std::move(event_id), correlation_id, at);
      !appended)
    return std::unexpected(std::move(appended.error()));
  return next;
}

// Settles the wait @p command_key as timed out, recording `signal.timed_out` after @p sequence.
auto time_out(sqlite3* connection, std::string_view run_id, std::string_view command_key, std::string_view name,
              std::uint64_t sequence, std::string event_id, std::string_view correlation_id, timestamp at)
    -> std::expected<std::uint64_t, error> {
  statement settle;
  if (auto prepared = settle.prepare(connection, R"sql(
UPDATE workflow_signal_waits SET status = 'timed_out', settled_at = ?1
WHERE run_id = ?2 AND command_key = ?3 AND status = 'open'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, settle.get(), 2, run_id, "bind wait run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, settle.get(), 3, command_key, "bind wait key"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(settle.get(), 1, to_milliseconds(at)) != SQLITE_OK || sqlite3_step(settle.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "time out a wait"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "wait was settled concurrently"));
  const auto next = sequence + 1U;
  if (auto appended = append(connection, run_id, next, "signal.timed_out", command_key,
                             std::format(R"json({{"command_key":{},"name":{},"schema_version":1}})json",
                                         json_string_literal(command_key), json_string_literal(name)),
                             std::move(event_id), correlation_id, at);
      !appended)
    return std::unexpected(std::move(appended.error()));
  return next;
}

auto owns_run(sqlite3* connection, std::string_view run_id, std::string_view principal, const std::optional<std::string>& lineage)
    -> std::expected<bool, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT 1 FROM run_owners WHERE run_id = ?1 AND principal = ?2 AND lineage_ref IS ?3 LIMIT 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind signalled run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, principal, "bind signal principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, query.get(), 3, lineage, "bind signal lineage"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_ROW)
    return true;
  if (step == SQLITE_DONE)
    return false;
  return std::unexpected(sqlite_error(connection, "authorize a signal"));
}

auto scalar_integer(sqlite3* connection, std::string_view sql, std::string_view run_id, std::string_view context)
    -> std::expected<std::int64_t, error> {
  statement query;
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, run_id, context); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, context));
  return sqlite3_column_int64(query.get(), 0);
}

} // namespace

auto workflow_repository::send_signal(const signal_request& request) -> std::expected<signal_send_result, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot send a signal in a closed database"));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin signal send"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto ledger = admit_engine_request(connection, request.request_, "signal.send", request.sent_at_, true, true);
  if (!ledger)
    return std::unexpected(std::move(ledger.error()));
  auto authorized = owns_run(connection, request.run_id_, request.request_.scope_, request.lineage_ref_);
  if (!authorized)
    return std::unexpected(std::move(authorized.error()));
  const auto finish_failure = [&](error_code code, std::string_view wire,
                                  std::string message) -> std::expected<signal_send_result, error> {
    if (auto failed = fail_engine_request(connection, ledger->row_id_,
                                          {.error_code_ = std::string(wire), .error_message_ = message}, request.sent_at_);
        !failed)
      return std::unexpected(std::move(failed.error()));
    if (auto committed = transaction.commit("commit signal send failure"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(error(code, std::move(message)));
  };
  if (!*authorized && ledger->replay_failure_) {
    if (auto committed = transaction.commit("commit unauthorized signal failure replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  }
  if (!*authorized)
    return finish_failure(error_code::not_found, "not_found", "workflow run does not exist");
  if (ledger->replay_failure_) {
    auto failure = std::move(*ledger->replay_failure_);
    if (auto committed = transaction.commit("commit signal failure replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(std::move(failure));
  }
  if (ledger->replay_ref_) {
    statement prior;
    if (auto prepared = prior.prepare(connection, "SELECT ordinal FROM workflow_signals WHERE id = ?1 AND run_id = ?2");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, prior.get(), 1, *ledger->replay_ref_, "bind replayed signal"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, prior.get(), 2, request.run_id_, "bind replayed signal run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(prior.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "signal replay references another target"));
    signal_send_result replayed{.signal_id_ = *ledger->replay_ref_,
                                .ordinal_   = static_cast<std::uint64_t>(sqlite3_column_int64(prior.get(), 0)),
                                .delivered_ = ledger->replay_kind_ == std::optional<std::string>{"delivered"},
                                .replayed_  = true};
    if (auto committed = transaction.commit("commit signal replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return replayed;
  }
  if (!valid_signal_name(request.name_))
    return finish_failure(error_code::invalid_data, "invalid_argument",
                          "a signal name is 1 to 128 bytes of letters, digits, '.', ':', '_' and '-'");
  if (request.payload_json_.size() > maximum_payload_bytes || !json::document::parse(request.payload_json_))
    return finish_failure(error_code::invalid_data, "invalid_argument", "a signal payload is valid JSON of at most 64 KiB");
  auto head = read_head(connection, request.run_id_);
  if (!head)
    return std::unexpected(std::move(head.error()));
  if (!*head)
    return finish_failure(error_code::not_found, "not_found", "workflow run does not exist");
  if (is_terminal((**head).status_))
    return finish_failure(error_code::invalid_state, "failed_precondition", "workflow run has ended and takes no signals");
  if (request.expected_run_sequence_ && *request.expected_run_sequence_ != (**head).sequence_)
    return finish_failure(error_code::conflict, "conflict", "workflow run event sequence changed");
  auto pending = scalar_integer(connection, "SELECT count(*) FROM workflow_signals WHERE run_id = ?1 AND status = 'pending'",
                                request.run_id_, "count a run's inbox");
  if (!pending)
    return std::unexpected(std::move(pending.error()));
  if (*pending >= maximum_pending)
    return finish_failure(error_code::invalid_state, "resource_exhausted", "the run's inbox holds 1,000 unconsumed signals");
  auto ordinal = scalar_integer(connection, "SELECT coalesce(max(ordinal), 0) + 1 FROM workflow_signals WHERE run_id = ?1",
                                request.run_id_, "number a signal");
  if (!ordinal)
    return std::unexpected(std::move(ordinal.error()));

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO workflow_signals (id, run_id, ordinal, name, payload_json, payload_sha256, status, sent_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, 'pending', ?7)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const auto digest = crypto::sha256_hex(request.payload_json_);
  if (auto bound = bind_text(connection, insert.get(), 1, request.signal_id_, "bind signal id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, insert.get(), 2, request.run_id_, "bind signal run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, insert.get(), 4, request.name_, "bind signal name"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, insert.get(), 5, request.payload_json_, "bind signal payload"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, insert.get(), 6, digest, "bind signal digest"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert.get(), 3, *ordinal) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 7, to_milliseconds(request.sent_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert a signal"));

  // Delivered at once to a run waiting on this name: the oldest signal of the name, which is this one unless
  // older ones arrived while the run was paused.
  std::optional<std::uint64_t> woke;
  if ((**head).status_ == run_status::waiting_signal && !(**head).intent_) {
    auto wait = read_open_wait(connection, request.run_id_);
    if (!wait)
      return std::unexpected(std::move(wait.error()));
    if (*wait && (**wait).name_ == request.name_) {
      auto oldest = oldest_pending(connection, request.run_id_, request.name_);
      if (!oldest)
        return std::unexpected(std::move(oldest.error()));
      if (!*oldest)
        return std::unexpected(error(error_code::sqlite, "a signal just sent is missing from its inbox"));
      auto sequence = consume(connection, request.run_id_, (**wait).command_key_, request.name_, **oldest, (**head).sequence_,
                              request.event_id_, request.correlation_id_, request.sent_at_);
      if (!sequence)
        return std::unexpected(std::move(sequence.error()));
      if (auto moved = move_run(connection, request.run_id_, "waiting_signal", "runnable", *sequence, request.sent_at_,
                                "wake a run with its signal");
          !moved)
        return std::unexpected(std::move(moved.error()));
      woke = *sequence;
    }
  }
  if (auto completed = complete_engine_request(
          connection, ledger->row_id_, request.signal_id_,
          woke ? std::optional<std::string_view>{"delivered"} : std::optional<std::string_view>{"queued"}, request.sent_at_);
      !completed)
    return std::unexpected(std::move(completed.error()));
  if (auto committed = transaction.commit("commit signal send"); !committed)
    return std::unexpected(std::move(committed.error()));
  if (woke)
    _notify(request.run_id_, *woke);
  return signal_send_result{.signal_id_ = request.signal_id_,
                            .ordinal_   = static_cast<std::uint64_t>(*ordinal),
                            .delivered_ = woke.has_value(),
                            .replayed_  = false};
}

auto workflow_repository::request_signal(const request_signal_request& request) -> std::expected<workflow_run, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot record a receive in a closed database"));
  if (request.command_key_.empty() || request.command_key_.size() > 256U || !valid_signal_name(request.name_) ||
      (request.timeout_ms_ && (*request.timeout_ms_ < 0 || *request.timeout_ms_ > maximum_timeout_ms)))
    return std::unexpected(error(error_code::invalid_data, "a receive needs a command key of 1 to 256 bytes, a signal name, "
                                                           "and a timeout of 0 to 30 days or none"));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin receive"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto head = read_head(connection, request.run_id_);
  if (!head)
    return std::unexpected(std::move(head.error()));
  if (!*head || (**head).status_ != run_status::running || (**head).intent_ || (**head).sequence_ != request.expected_sequence_)
    return std::unexpected(error(error_code::conflict, "workflow run changed before its receive was recorded"));

  const auto timeout_at =
      request.timeout_ms_ ? std::optional{request.created_at_ + std::chrono::milliseconds(*request.timeout_ms_)} : std::nullopt;
  statement wait;
  if (auto prepared = wait.prepare(connection, R"sql(
INSERT INTO workflow_signal_waits (run_id, command_key, name, timeout_ms, timeout_at, status, created_at)
VALUES (?1, ?2, ?3, ?4, ?5, 'open', ?6)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, wait.get(), 1, request.run_id_, "bind wait run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, wait.get(), 2, request.command_key_, "bind wait key"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, wait.get(), 3, request.name_, "bind wait name"); !bound)
    return std::unexpected(std::move(bound.error()));
  if ((request.timeout_ms_ ? sqlite3_bind_int64(wait.get(), 4, *request.timeout_ms_) : sqlite3_bind_null(wait.get(), 4)) !=
          SQLITE_OK ||
      (timeout_at ? sqlite3_bind_int64(wait.get(), 5, to_milliseconds(*timeout_at)) : sqlite3_bind_null(wait.get(), 5)) !=
          SQLITE_OK ||
      sqlite3_bind_int64(wait.get(), 6, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(wait.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert a receive"));

  auto sequence = (**head).sequence_ + 1U;
  if (auto appended = append(connection, request.run_id_, sequence, "signal.requested", request.command_key_,
                             std::format(R"json({{"command_key":{},"name":{},"schema_version":1,"timeout_ms":{}}})json",
                                         json_string_literal(request.command_key_), json_string_literal(request.name_),
                                         request.timeout_ms_ ? std::to_string(*request.timeout_ms_) : std::string{"null"}),
                             request.requested_event_id_, request.correlation_id_, request.created_at_);
      !appended)
    return std::unexpected(std::move(appended.error()));

  auto oldest = oldest_pending(connection, request.run_id_, request.name_);
  if (!oldest)
    return std::unexpected(std::move(oldest.error()));
  std::string_view target = "waiting_signal";
  if (*oldest) {
    auto next = consume(connection, request.run_id_, request.command_key_, request.name_, **oldest, sequence,
                        request.outcome_event_id_, request.correlation_id_, request.created_at_);
    if (!next)
      return std::unexpected(std::move(next.error()));
    sequence = *next;
    target   = "runnable";
  } else if (request.timeout_ms_ == std::optional<std::int64_t>{0}) {
    // A zero timeout polls: nothing is in the inbox, so it times out now.
    auto next = time_out(connection, request.run_id_, request.command_key_, request.name_, sequence, request.outcome_event_id_,
                         request.correlation_id_, request.created_at_);
    if (!next)
      return std::unexpected(std::move(next.error()));
    sequence = *next;
    target   = "runnable";
  }
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs SET status = ?1, replay_count = replay_count + 1, updated_at = ?2
WHERE id = ?3 AND status = 'running' AND last_event_sequence = ?4 AND control_intent IS NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  auto fence = sqlite_integer(sequence, "receive sequence");
  if (!fence)
    return std::unexpected(std::move(fence.error()));
  if (auto bound = bind_text(connection, update.get(), 1, target, "bind receive status"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update.get(), 3, request.run_id_, "bind receive run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 4, *fence) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "move a run after its receive"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "workflow run changed while its receive was recorded"));
  if (auto committed = transaction.commit("commit receive"); !committed)
    return std::unexpected(std::move(committed.error()));
  _notify(request.run_id_, sequence);
  auto updated = run(request.run_id_);
  if (!updated)
    return std::unexpected(std::move(updated.error()));
  if (!*updated)
    return std::unexpected(error(error_code::sqlite, "a receiving run cannot be read back"));
  return std::move(**updated);
}

auto workflow_repository::settle_signal_waits(timestamp now, const std::function<std::string()>& new_event_id)
    -> std::expected<std::size_t, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot settle waits in a closed database"));
  auto*     connection = _database->native_handle();
  statement due;
  if (auto prepared = due.prepare(connection, R"sql(
SELECT workflow_signal_waits.run_id, workflow_signal_waits.command_key, workflow_signal_waits.name
FROM workflow_signal_waits
INNER JOIN workflow_runs ON workflow_runs.id = workflow_signal_waits.run_id
WHERE workflow_signal_waits.status = 'open'
  AND workflow_runs.status = 'waiting_signal' AND workflow_runs.control_intent IS NULL
  AND (workflow_signal_waits.timeout_at <= ?1 OR EXISTS (
    SELECT 1 FROM workflow_signals
    WHERE workflow_signals.run_id = workflow_signal_waits.run_id AND workflow_signals.name = workflow_signal_waits.name
      AND workflow_signals.status = 'pending'))
ORDER BY workflow_signal_waits.created_at, workflow_signal_waits.run_id
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(due.get(), 1, to_milliseconds(now)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind wait scan time"));
  std::vector<std::array<std::string, 3>> waits;
  while (true) {
    const auto step = sqlite3_step(due.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read settleable waits"));
    auto run_id = required_text(due.get(), 0, "workflow_signal_waits.run_id");
    auto key    = required_text(due.get(), 1, "workflow_signal_waits.command_key");
    auto name   = required_text(due.get(), 2, "workflow_signal_waits.name");
    if (!run_id || !key || !name)
      return std::unexpected(error(error_code::sqlite, "wait row is malformed"));
    waits.push_back({std::move(*run_id), std::move(*key), std::move(*name)});
  }
  sqlite3_reset(due.get());

  std::size_t settled = 0;
  for (auto const& [run_id, command_key, name] : waits) {
    writer_transaction transaction(connection);
    if (auto begun = transaction.begin("begin wait settlement"); !begun)
      return std::unexpected(std::move(begun.error()));
    auto head = read_head(connection, run_id);
    if (!head)
      return std::unexpected(std::move(head.error()));
    // A pause or cancel that landed since the scan wins.
    if (!*head || (**head).status_ != run_status::waiting_signal || (**head).intent_)
      continue;
    auto wait = read_open_wait(connection, run_id);
    if (!wait)
      return std::unexpected(std::move(wait.error()));
    if (!*wait || (**wait).command_key_ != command_key)
      continue;
    // A signal that is waiting wins over a timeout that is also due.
    auto oldest = oldest_pending(connection, run_id, name);
    if (!oldest)
      return std::unexpected(std::move(oldest.error()));
    std::expected<std::uint64_t, error> sequence =
        *oldest ? consume(connection, run_id, command_key, name, **oldest, (**head).sequence_, new_event_id(), run_id, now)
                : time_out(connection, run_id, command_key, name, (**head).sequence_, new_event_id(), run_id, now);
    if (!sequence)
      return std::unexpected(std::move(sequence.error()));
    if (auto moved = move_run(connection, run_id, "waiting_signal", "runnable", *sequence, now, "wake a run from its wait");
        !moved)
      return std::unexpected(std::move(moved.error()));
    if (auto committed = transaction.commit("commit wait settlement"); !committed)
      return std::unexpected(std::move(committed.error()));
    _notify(run_id, *sequence);
    ++settled;
  }
  return settled;
}

auto workflow_repository::signals(std::string_view run_id) const -> std::expected<std::vector<workflow_signal>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read signals in a closed database"));
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, ordinal, name, payload_json, status, consumed_by_command_key, sent_at, consumed_at
FROM workflow_signals WHERE run_id = ?1 ORDER BY ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind inbox run"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<workflow_signal> signals;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read a run's signals"));
    auto id      = required_text(query.get(), 0, "workflow_signals.id");
    auto name    = required_text(query.get(), 2, "workflow_signals.name");
    auto payload = required_text(query.get(), 3, "workflow_signals.payload_json");
    auto status  = required_text(query.get(), 4, "workflow_signals.status");
    if (!id || !name || !payload || !status)
      return std::unexpected(error(error_code::sqlite, "inbox row is malformed"));
    signals.push_back(workflow_signal{
        .id_                      = std::move(*id),
        .run_id_                  = std::string(run_id),
        .ordinal_                 = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 1)),
        .name_                    = std::move(*name),
        .payload_json_            = std::move(*payload),
        .consumed_                = *status == "consumed",
        .consumed_by_command_key_ = optional_text(query.get(), 5),
        .sent_at_                 = timestamp(std::chrono::milliseconds(sqlite3_column_int64(query.get(), 6))),
        .consumed_at_ = sqlite3_column_type(query.get(), 7) == SQLITE_NULL
                            ? std::nullopt
                            : std::optional{timestamp(std::chrono::milliseconds(sqlite3_column_int64(query.get(), 7)))},
    });
  }
  return signals;
}

} // namespace centurion::engine::store
