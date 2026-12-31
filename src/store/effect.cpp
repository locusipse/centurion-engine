// The effect log: every capability call, recorded beside the history, and the run settings it and Lua
// activities read.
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

constexpr auto call_columns = std::string_view{
    "id, run_id, activity_id, attempt_id, position, capability, capability_version, implementation, rule, input_digest, "
    "input_json, output_json, capture, state, reuses, started_at, finished_at, failure_json, output_is_value"};

auto parse_rule(std::string_view text) -> std::optional<call_rule> {
  if (text == "run_again")
    return call_rule::run_again;
  if (text == "fresh")
    return call_rule::fresh;
  if (text == "once")
    return call_rule::once;
  return std::nullopt;
}

auto parse_state(std::string_view text) -> std::optional<call_state> {
  if (text == "started")
    return call_state::started;
  if (text == "finished")
    return call_state::finished;
  if (text == "failed")
    return call_state::failed;
  if (text == "memoized")
    return call_state::memoized;
  return std::nullopt;
}

auto parse_payload_capture(std::string_view text) -> std::optional<payload_capture> {
  if (text == "full")
    return payload_capture::full;
  if (text == "metadata")
    return payload_capture::metadata;
  if (text == "ceiling")
    return payload_capture::ceiling;
  if (text == "pruned")
    return payload_capture::pruned;
  return std::nullopt;
}

auto read_call_row(sqlite3_stmt* row) -> std::expected<capability_call, error> {
  auto text    = [row](int column) { return optional_text(row, column).value_or(std::string{}); };
  auto rule    = parse_rule(text(8));
  auto capture = parse_payload_capture(text(12));
  auto state   = parse_state(text(13));
  if (!rule || !capture || !state) {
    return std::unexpected(error(error_code::invalid_data, "a capability call row has an unknown rule, capture or state"));
  }
  return capability_call{
      .id_                 = sqlite3_column_int64(row, 0),
      .run_id_             = text(1),
      .activity_id_        = text(2),
      .attempt_id_         = text(3),
      .position_           = static_cast<std::uint64_t>(sqlite3_column_int64(row, 4)),
      .capability_         = text(5),
      .capability_version_ = static_cast<std::uint32_t>(sqlite3_column_int64(row, 6)),
      .implementation_     = text(7),
      .rule_               = *rule,
      .input_digest_       = text(9),
      .input_json_         = optional_text(row, 10),
      .output_json_        = optional_text(row, 11),
      .capture_            = *capture,
      .state_              = *state,
      .reuses_       = sqlite3_column_type(row, 14) == SQLITE_NULL ? std::nullopt : std::optional{sqlite3_column_int64(row, 14)},
      .started_at_   = from_milliseconds(sqlite3_column_int64(row, 15)),
      .finished_at_  = column_timestamp(row, 16),
      .failure_json_ = optional_text(row, 17),
      .output_is_value_ = sqlite3_column_int(row, 18) != 0,
  };
}

auto read_calls(sqlite3* connection, sqlite3_stmt* query) -> std::expected<std::vector<capability_call>, error> {
  auto calls = std::vector<capability_call>{};
  while (true) {
    auto const step = sqlite3_step(query);
    if (step == SQLITE_DONE) {
      return calls;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read capability calls"));
    }
    auto call = read_call_row(query);
    if (!call) {
      return std::unexpected(std::move(call.error()));
    }
    calls.push_back(std::move(*call));
  }
}

auto find_call(sqlite3* connection, std::int64_t id) -> std::expected<std::optional<capability_call>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, std::format("SELECT {} FROM capability_calls WHERE id = ?1", call_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  sqlite3_bind_int64(query.get(), 1, id);
  auto calls = read_calls(connection, query.get());
  if (!calls) {
    return std::unexpected(std::move(calls.error()));
  }
  return calls->empty() ? std::nullopt : std::optional{std::move(calls->front())};
}

// Whether the attempt no longer holds its lease at @p now: recovery took it, or the lease ran out unrenewed.
auto lease_lost(sqlite3* connection, std::string_view attempt_id, timestamp now) -> std::expected<bool, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT 1 FROM activity_attempts AS attempt JOIN activities AS activity ON activity.id = attempt.activity_id
WHERE attempt.id = ?1
  AND (attempt.error_class = 'lease_expired' OR (attempt.status = 'running' AND activity.lease_expires_at <= ?2))
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, attempt_id, "bind capability call lease"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(query.get(), 2, to_milliseconds(now)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind capability call lease"));
  }
  auto const stepped = sqlite3_step(query.get());
  if (stepped != SQLITE_ROW && stepped != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "read capability call lease"));
  }
  return stepped == SQLITE_ROW;
}

// Adds @p bytes to the run's recorded payload bytes if they fit under its ceiling. A run without a settings row has
// the defaults, and gets a row the first time it records.
auto reserve_bytes(sqlite3* connection, std::string_view run_id, effect_settings const& settings, std::uint64_t bytes)
    -> std::expected<bool, error> {
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE run_effect_settings SET bytes_recorded = bytes_recorded + ?2
WHERE run_id = ?1 AND bytes_recorded + ?2 <= byte_ceiling
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 1, run_id, "bind effect run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  sqlite3_bind_int64(update.get(), 2, static_cast<std::int64_t>(bytes));
  if (sqlite3_step(update.get()) != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "reserve effect log bytes"));
  }
  if (sqlite3_changes(connection) == 1) {
    return true;
  }
  // No row yet: a run from before the effect log. Write its defaults, then try once more.
  auto stored = read_effect_settings_row(connection, run_id);
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    return false;
  }
  if (auto inserted = insert_effect_settings(connection, run_id, settings); !inserted) {
    return std::unexpected(std::move(inserted.error()));
  }
  return reserve_bytes(connection, run_id, settings, bytes);
}

auto valid_start(capability_call_start const& request) -> std::expected<void, error> {
  if (!is_canonical_uuid_v7(request.run_id_) || !is_canonical_uuid_v7(request.activity_id_) ||
      !is_canonical_uuid_v7(request.attempt_id_)) {
    return std::unexpected(error(error_code::invalid_data, "a capability call names its run, activity and attempt"));
  }
  if (request.input_digest_.size() != 64 || !std::ranges::all_of(request.input_digest_, is_lower_hex)) {
    return std::unexpected(error(error_code::invalid_data, "a capability call's input digest is lowercase SHA-256"));
  }
  if (request.capability_version_ == 0U || request.implementation_.empty() || request.implementation_.size() > 64U) {
    return std::unexpected(error(error_code::invalid_data, "a capability call names its version and implementation"));
  }
  return {};
}

auto insert_call(sqlite3* connection, capability_call_start const& request, std::optional<std::string_view> input_json,
                 payload_capture capture, call_state state, std::optional<std::int64_t> reuses)
    -> std::expected<std::int64_t, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO capability_calls (
    run_id, activity_id, attempt_id, position, capability, capability_version, implementation, rule, input_digest,
    input_json, capture, state, reuses, started_at, finished_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  auto* value = insert.get();
  for (auto const& [index, text] : std::array{
           std::pair{1, std::string_view{request.run_id_}},
           std::pair{2, std::string_view{request.activity_id_}},
           std::pair{3, std::string_view{request.attempt_id_}},
           std::pair{5, std::string_view{request.capability_}},
           std::pair{7, std::string_view{request.implementation_}},
           std::pair{8, to_string(request.rule_)},
           std::pair{9, std::string_view{request.input_digest_}},
           std::pair{11, to_string(capture)},
           std::pair{12, to_string(state)},
       }) {
    if (auto bound = bind_text(connection, value, index, text, "bind capability call"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  auto const position = sqlite_integer(request.position_, "capability call position");
  if (!position) {
    return std::unexpected(std::move(position.error()));
  }
  auto const started = to_milliseconds(request.started_at_);
  if (sqlite3_bind_int64(value, 4, *position) != SQLITE_OK ||
      sqlite3_bind_int64(value, 6, static_cast<std::int64_t>(request.capability_version_)) != SQLITE_OK ||
      (input_json ? sqlite3_bind_text(value, 10, input_json->data(), static_cast<int>(input_json->size()), SQLITE_TRANSIENT)
                  : sqlite3_bind_null(value, 10)) != SQLITE_OK ||
      (reuses ? sqlite3_bind_int64(value, 13, *reuses) : sqlite3_bind_null(value, 13)) != SQLITE_OK ||
      sqlite3_bind_int64(value, 14, started) != SQLITE_OK ||
      (state == call_state::started ? sqlite3_bind_null(value, 15) : sqlite3_bind_int64(value, 15, started)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind capability call"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    if (sqlite3_extended_errcode(connection) == SQLITE_CONSTRAINT_UNIQUE) {
      return std::unexpected(error(error_code::conflict, std::format("attempt {} already recorded a call at position {}",
                                                                     request.attempt_id_, request.position_)));
    }
    return std::unexpected(constraint_error(connection, "insert capability call"));
  }
  return sqlite3_last_insert_rowid(connection);
}

} // namespace

auto to_string(call_rule value) noexcept -> std::string_view {
  switch (value) {
  case call_rule::run_again:
    return "run_again";
  case call_rule::fresh:
    return "fresh";
  case call_rule::once:
    return "once";
  }
  return "run_again";
}

auto to_string(call_state value) noexcept -> std::string_view {
  switch (value) {
  case call_state::started:
    return "started";
  case call_state::finished:
    return "finished";
  case call_state::failed:
    return "failed";
  case call_state::memoized:
    return "memoized";
  }
  return "started";
}

auto to_string(effect_capture value) noexcept -> std::string_view {
  return value == effect_capture::metadata ? "metadata" : "full";
}

auto to_string(payload_capture value) noexcept -> std::string_view {
  switch (value) {
  case payload_capture::full:
    return "full";
  case payload_capture::metadata:
    return "metadata";
  case payload_capture::ceiling:
    return "ceiling";
  case payload_capture::pruned:
    return "pruned";
  }
  return "full";
}

auto to_string(unclear_call value) noexcept -> std::string_view {
  return value == unclear_call::fail ? "fail" : "park";
}

auto parse_effect_capture(std::string_view text) -> std::optional<effect_capture> {
  if (text == "full")
    return effect_capture::full;
  if (text == "metadata")
    return effect_capture::metadata;
  return std::nullopt;
}

auto parse_unclear_call(std::string_view text) -> std::optional<unclear_call> {
  if (text == "park")
    return unclear_call::park;
  if (text == "fail")
    return unclear_call::fail;
  return std::nullopt;
}

namespace detail {

auto valid_effect_settings(effect_settings const& settings) -> std::expected<void, error> {
  if ((settings.retention_ && settings.retention_->count() <= 0) ||
      (settings.park_timeout_ && settings.park_timeout_->count() <= 0)) {
    return std::unexpected(error(error_code::invalid_data, "an effect retention or park timeout must be positive"));
  }
  if (settings.byte_ceiling_ > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return std::unexpected(error(error_code::invalid_data, "an effect log ceiling must fit in a signed 64-bit integer"));
  }
  return {};
}

auto insert_effect_settings(sqlite3* connection, std::string_view run_id, effect_settings const& settings)
    -> std::expected<void, error> {
  if (auto valid = valid_effect_settings(settings); !valid) {
    return valid;
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO run_effect_settings (run_id, capture, retention_ms, byte_ceiling, unclear, park_timeout_ms)
VALUES (?1, ?2, ?3, ?4, ?5, ?6)
)sql");
      !prepared) {
    return prepared;
  }
  auto* value = insert.get();
  if (auto bound = bind_text(connection, value, 1, run_id, "bind effect settings run"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 2, to_string(settings.capture_), "bind effect capture"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 5, to_string(settings.unclear_), "bind unclear call"); !bound) {
    return bound;
  }
  if ((settings.retention_ ? sqlite3_bind_int64(value, 3, settings.retention_->count()) : sqlite3_bind_null(value, 3)) !=
          SQLITE_OK ||
      sqlite3_bind_int64(value, 4, static_cast<std::int64_t>(settings.byte_ceiling_)) != SQLITE_OK ||
      (settings.park_timeout_ ? sqlite3_bind_int64(value, 6, settings.park_timeout_->count()) : sqlite3_bind_null(value, 6)) !=
          SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind effect settings"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert effect settings"));
  }
  return {};
}

auto read_effect_settings_row(sqlite3* connection, std::string_view run_id)
    -> std::expected<std::optional<effect_settings>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT capture, retention_ms, byte_ceiling, unclear, park_timeout_ms FROM run_effect_settings WHERE run_id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind effect settings run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto const step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::nullopt;
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read effect settings"));
  }
  auto* row     = query.get();
  auto  capture = parse_effect_capture(optional_text(row, 0).value_or(""));
  auto  unclear = parse_unclear_call(optional_text(row, 3).value_or(""));
  if (!capture || !unclear) {
    return std::unexpected(error(error_code::invalid_data, "a run's effect settings have an unknown capture or unclear value"));
  }
  auto optional_ms = [row](int column) {
    return sqlite3_column_type(row, column) == SQLITE_NULL
               ? std::optional<std::chrono::milliseconds>{}
               : std::optional{std::chrono::milliseconds{sqlite3_column_int64(row, column)}};
  };
  return effect_settings{
      .capture_      = *capture,
      .retention_    = optional_ms(1),
      .byte_ceiling_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .unclear_      = *unclear,
      .park_timeout_ = optional_ms(4),
  };
}

} // namespace detail

effect_repository::effect_repository(database& target) noexcept : _database(&target) {
}

auto effect_repository::start(capability_call_start const& request) -> std::expected<capability_call, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot record a capability call in a closed database"));
  }
  if (auto valid = valid_start(request); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin capability call"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  // An attempt that lost its lease starts no call: a retry may already be making it.
  auto lost = lease_lost(connection, request.attempt_id_, request.started_at_);
  if (!lost) {
    return std::unexpected(std::move(lost.error()));
  }
  if (*lost) {
    return std::unexpected(error(error_code::invalid_state, "the attempt lost its lease: it starts no capability call"));
  }
  auto settings = this->settings(request.run_id_);
  if (!settings) {
    return std::unexpected(std::move(settings.error()));
  }
  auto capture = payload_capture::metadata;
  if (settings->capture_ == effect_capture::full) {
    auto fits = reserve_bytes(connection, request.run_id_, *settings, request.input_json_.size());
    if (!fits) {
      return std::unexpected(std::move(fits.error()));
    }
    capture = *fits ? payload_capture::full : payload_capture::ceiling;
  }
  auto id = insert_call(connection, request,
                        capture == payload_capture::full ? std::optional{std::string_view{request.input_json_}} : std::nullopt,
                        capture, call_state::started, std::nullopt);
  if (!id) {
    return std::unexpected(std::move(id.error()));
  }
  if (auto committed = transaction.commit("commit capability call"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  auto row = find(*id);
  if (!row) {
    return std::unexpected(std::move(row.error()));
  }
  return std::move(**row);
}

auto effect_repository::finish(std::int64_t id, std::string_view output_json, timestamp finished_at, bool output_is_value)
    -> std::expected<capability_call, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot record a capability call in a closed database"));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin capability call finish"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto started = find_call(connection, id);
  if (!started) {
    return std::unexpected(std::move(started.error()));
  }
  if (!*started || (**started).state_ != call_state::started) {
    return std::unexpected(error(error_code::invalid_state, std::format("capability call {} isn't started", id)));
  }
  auto keep = (**started).capture_ == payload_capture::full;
  if (keep) {
    auto settings = this->settings((**started).run_id_);
    if (!settings) {
      return std::unexpected(std::move(settings.error()));
    }
    auto fits = reserve_bytes(connection, (**started).run_id_, *settings, output_json.size());
    if (!fits) {
      return std::unexpected(std::move(fits.error()));
    }
    keep = *fits;
  }
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE capability_calls
SET state = 'finished', finished_at = ?2, output_json = ?3, output_is_value = ?4 AND ?5,
    capture = CASE WHEN ?4 THEN capture WHEN capture = 'full' THEN 'ceiling' ELSE capture END,
    input_json = CASE WHEN ?4 THEN input_json ELSE NULL END
WHERE id = ?1 AND state = 'started'
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  auto* value = update.get();
  if (sqlite3_bind_int64(value, 1, id) != SQLITE_OK ||
      sqlite3_bind_int64(value, 2, std::max(to_milliseconds(finished_at), to_milliseconds((**started).started_at_))) !=
          SQLITE_OK ||
      (keep ? sqlite3_bind_text(value, 3, output_json.data(), static_cast<int>(output_json.size()), SQLITE_TRANSIENT)
            : sqlite3_bind_null(value, 3)) != SQLITE_OK ||
      sqlite3_bind_int(value, 4, keep ? 1 : 0) != SQLITE_OK || sqlite3_bind_int(value, 5, output_is_value ? 1 : 0) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind capability call finish"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "finish capability call"));
  }
  if (auto committed = transaction.commit("commit capability call finish"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  auto row = find(id);
  if (!row) {
    return std::unexpected(std::move(row.error()));
  }
  return std::move(**row);
}

auto effect_repository::fail(std::int64_t id, std::string_view failure_json, timestamp failed_at)
    -> std::expected<capability_call, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot record a capability call in a closed database"));
  }
  auto* connection = _database->native_handle();
  auto  started    = find_call(connection, id);
  if (!started) {
    return std::unexpected(std::move(started.error()));
  }
  if (!*started || (**started).state_ != call_state::started) {
    return std::unexpected(error(error_code::invalid_state, std::format("capability call {} isn't started", id)));
  }
  // A call whose attempt had lost its lease by then was cut off, not seen to fail: it stays started, so a retry finds
  // its outcome unclear and does not repeat a once call.
  auto lost = lease_lost(connection, (**started).attempt_id_, failed_at);
  if (!lost) {
    return std::unexpected(std::move(lost.error()));
  }
  if (*lost) {
    return std::unexpected(
        error(error_code::invalid_state, std::format("capability call {} stays started: its attempt lost its lease", id)));
  }
  statement update;
  if (auto prepared = update.prepare(
          connection, "UPDATE capability_calls SET state = 'failed', finished_at = ?2, failure_json = ?3 WHERE id = ?1 AND "
                      "state = 'started'");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  auto* value = update.get();
  if (sqlite3_bind_int64(value, 1, id) != SQLITE_OK ||
      sqlite3_bind_int64(value, 2, std::max(to_milliseconds(failed_at), to_milliseconds((**started).started_at_))) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind capability call failure"));
  }
  if (auto bound = bind_text(connection, value, 3, failure_json, "bind capability call failure"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "fail capability call"));
  }
  if (sqlite3_changes(connection) != 1) {
    return std::unexpected(error(error_code::invalid_state, std::format("capability call {} isn't started", id)));
  }
  auto row = find(id);
  if (!row) {
    return std::unexpected(std::move(row.error()));
  }
  return std::move(**row);
}

auto effect_repository::memoize(capability_call_start const& request, std::int64_t reuses)
    -> std::expected<capability_call, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot record a capability call in a closed database"));
  }
  if (auto valid = valid_start(request); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto* connection = _database->native_handle();
  auto  reused     = find_call(connection, reuses);
  if (!reused) {
    return std::unexpected(std::move(reused.error()));
  }
  if (!*reused || (**reused).state_ != call_state::finished || (**reused).activity_id_ != request.activity_id_) {
    return std::unexpected(error(error_code::invalid_data, "a memoized call reuses a finished call of the same activity"));
  }
  auto settings = this->settings(request.run_id_);
  if (!settings) {
    return std::unexpected(std::move(settings.error()));
  }
  auto id = insert_call(connection, request, std::nullopt,
                        settings->capture_ == effect_capture::full ? payload_capture::full : payload_capture::metadata,
                        call_state::memoized, reuses);
  if (!id) {
    return std::unexpected(std::move(id.error()));
  }
  auto row = find(*id);
  if (!row) {
    return std::unexpected(std::move(row.error()));
  }
  return std::move(**row);
}

auto effect_repository::find(std::int64_t id) const -> std::expected<std::optional<capability_call>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read the effect log from a closed database"));
  }
  return find_call(_database->native_handle(), id);
}

auto effect_repository::calls(std::string_view run_id, std::optional<std::string_view> activity_id) const
    -> std::expected<std::vector<capability_call>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read the effect log from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(
          connection, std::format("SELECT {} FROM capability_calls WHERE run_id = ?1 AND (?2 IS NULL OR activity_id = ?2) "
                                  "ORDER BY id",
                                  call_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind effect run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound =
          bind_optional_text(connection, query.get(), 2, activity_id ? std::optional{std::string{*activity_id}} : std::nullopt,
                             "bind effect activity");
      !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  return read_calls(connection, query.get());
}

auto effect_repository::earlier_calls(std::string_view activity_id, std::string_view except_attempt_id) const
    -> std::expected<std::vector<capability_call>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read the effect log from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(
          connection,
          std::format("SELECT {} FROM capability_calls WHERE activity_id = ?1 AND attempt_id <> ?2 ORDER BY id", call_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, activity_id, "bind effect activity"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 2, except_attempt_id, "bind effect attempt"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  return read_calls(connection, query.get());
}

auto effect_repository::settings(std::string_view run_id) const -> std::expected<effect_settings, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read effect settings from a closed database"));
  }
  auto stored = read_effect_settings_row(_database->native_handle(), run_id);
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  return stored->value_or(effect_settings{});
}

namespace {

// The calls retention lets `prune` drop at the time bound to ?1.
constexpr auto prunable_calls = std::string_view{R"sql(
capture = 'full'
  AND state <> 'started'
  AND EXISTS (
    SELECT 1 FROM run_effect_settings AS settings
    WHERE settings.run_id = capability_calls.run_id
      AND settings.retention_ms IS NOT NULL
      AND capability_calls.finished_at + settings.retention_ms <= ?1)
  AND EXISTS (
    SELECT 1 FROM activities AS activity
    WHERE activity.id = capability_calls.activity_id
      AND activity.status IN ('completed', 'failed', 'cancelled', 'abandoned'))
)sql"};

} // namespace

auto effect_repository::prune(timestamp now) -> std::expected<std::uint64_t, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot prune the effect log of a closed database"));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin effect log pruning"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  // What the update is about to drop, for the telemetry of it: read in the same transaction.
  statement measure;
  if (auto prepared = measure.prepare(connection, std::format(R"sql(
SELECT count(*), count(DISTINCT run_id), coalesce(sum(coalesce(length(input_json), 0) + coalesce(length(output_json), 0)), 0)
FROM capability_calls WHERE {}
)sql",
                                                              prunable_calls));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  sqlite3_bind_int64(measure.get(), 1, to_milliseconds(now));
  if (sqlite3_step(measure.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "measure the effect log's prunable calls"));
  }
  auto const runs  = sqlite3_column_int64(measure.get(), 1);
  auto const bytes = sqlite3_column_int64(measure.get(), 2);
  statement  update;
  if (auto prepared = update.prepare(connection, std::format(R"sql(
UPDATE capability_calls
SET capture = 'pruned', input_json = NULL, output_json = NULL
WHERE {}
)sql",
                                                             prunable_calls));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  sqlite3_bind_int64(update.get(), 1, to_milliseconds(now));
  if (sqlite3_step(update.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "prune the effect log"));
  }
  auto const rows = sqlite3_changes(connection);
  observe_pruned(connection, runs, rows, bytes);
  if (auto committed = transaction.commit("commit effect log pruning"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return static_cast<std::uint64_t>(rows);
}

auto effect_repository::pin_lua_code(std::string_view activity_id, const lua_activity_code& offered, timestamp at)
    -> std::expected<lua_activity_code, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot pin a Lua activity's code in a closed database"));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin Lua activity pin"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto read_pin = [&]() -> std::expected<std::optional<lua_activity_code>, error> {
    statement source;
    if (auto prepared = source.prepare(connection, R"sql(
SELECT activity_lua_sources.surface, lua_module_sources.source
FROM activity_lua_sources
INNER JOIN lua_module_sources ON lua_module_sources.source_sha256 = activity_lua_sources.source_sha256
WHERE activity_lua_sources.activity_id = ?1
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, source.get(), 1, activity_id, "bind pinned activity"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    auto const step = sqlite3_step(source.get());
    if (step == SQLITE_DONE) {
      return std::optional<lua_activity_code>{};
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read a pinned Lua activity"));
    }
    auto      pinned = lua_activity_code{.surface_ = optional_text(source.get(), 0).value_or(std::string{}),
                                         .source_  = optional_text(source.get(), 1).value_or(std::string{}),
                                         .modules_ = {}};
    statement modules;
    if (auto prepared = modules.prepare(connection, R"sql(
SELECT activity_lua_modules.name, activity_lua_modules.source_sha256, lua_module_sources.source
FROM activity_lua_modules
INNER JOIN lua_module_sources ON lua_module_sources.source_sha256 = activity_lua_modules.source_sha256
WHERE activity_lua_modules.activity_id = ?1
ORDER BY activity_lua_modules.name
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, modules.get(), 1, activity_id, "bind pinned activity modules"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    while (true) {
      auto const next = sqlite3_step(modules.get());
      if (next == SQLITE_DONE) {
        break;
      }
      if (next != SQLITE_ROW) {
        return std::unexpected(sqlite_error(connection, "read a pinned Lua activity's modules"));
      }
      pinned.modules_.push_back(definition_module{.name_          = optional_text(modules.get(), 0).value_or(std::string{}),
                                                  .source_sha256_ = optional_text(modules.get(), 1).value_or(std::string{}),
                                                  .source_        = optional_text(modules.get(), 2).value_or(std::string{})});
    }
    return std::optional{std::move(pinned)};
  };

  auto existing = read_pin();
  if (!existing) {
    return std::unexpected(std::move(existing.error()));
  }
  if (*existing) {
    if (auto committed = transaction.commit("commit Lua activity pin read"); !committed) {
      return std::unexpected(std::move(committed.error()));
    }
    return std::move(**existing);
  }

  statement store_source;
  if (auto prepared = store_source.prepare(connection, R"sql(
INSERT INTO lua_module_sources (source_sha256, source, created_at) VALUES (?1, ?2, ?3)
ON CONFLICT (source_sha256) DO NOTHING
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  auto keep_source = [&](std::string_view digest, std::string_view text) -> std::expected<void, error> {
    sqlite3_reset(store_source.get());
    if (auto bound = bind_text(connection, store_source.get(), 1, digest, "bind activity source digest"); !bound) {
      return bound;
    }
    if (auto bound = bind_text(connection, store_source.get(), 2, text, "bind activity source"); !bound) {
      return bound;
    }
    if (sqlite3_bind_int64(store_source.get(), 3, to_milliseconds(at)) != SQLITE_OK ||
        sqlite3_step(store_source.get()) != SQLITE_DONE) {
      return std::unexpected(constraint_error(connection, "store a Lua activity source"));
    }
    return {};
  };
  auto const source_digest = crypto::sha256_hex(offered.source_);
  if (auto kept = keep_source(source_digest, offered.source_); !kept) {
    return std::unexpected(std::move(kept.error()));
  }
  statement pin;
  if (auto prepared = pin.prepare(connection, R"sql(
INSERT INTO activity_lua_sources (activity_id, surface, source_sha256, pinned_at) VALUES (?1, ?2, ?3, ?4)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, pin.get(), 1, activity_id, "bind pin activity"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, pin.get(), 2, offered.surface_, "bind pin surface"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, pin.get(), 3, source_digest, "bind pin digest"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(pin.get(), 4, to_milliseconds(at)) != SQLITE_OK || sqlite3_step(pin.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "pin a Lua activity's source"));
  }
  statement pin_module;
  if (auto prepared = pin_module.prepare(connection, R"sql(
INSERT INTO activity_lua_modules (activity_id, name, source_sha256) VALUES (?1, ?2, ?3)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  for (auto const& module : offered.modules_) {
    auto const digest = crypto::sha256_hex(module.source_);
    if (auto kept = keep_source(digest, module.source_); !kept) {
      return std::unexpected(std::move(kept.error()));
    }
    sqlite3_reset(pin_module.get());
    if (auto bound = bind_text(connection, pin_module.get(), 1, activity_id, "bind module pin activity"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, pin_module.get(), 2, module.name_, "bind module pin name"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, pin_module.get(), 3, digest, "bind module pin digest"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(pin_module.get()) != SQLITE_DONE) {
      return std::unexpected(constraint_error(connection, "pin a Lua activity's module"));
    }
  }
  auto pinned = read_pin();
  if (!pinned) {
    return std::unexpected(std::move(pinned.error()));
  }
  if (auto committed = transaction.commit("commit Lua activity pin"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return std::move(pinned->value());
}

} // namespace centurion::engine::store
