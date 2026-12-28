/// @file
/// @brief Pools of slots: the queue's order, who may take a slot, and the time runs spend waiting for one.
module;

#include <sqlite3.h>

module centurion.engine.store;

import std;
import centurion.engine.json;
import centurion.engine.telemetry;
import :detail;

namespace centurion::engine::store {

using namespace detail;
using namespace sqlite;

namespace {

constexpr std::size_t max_label_bytes = 256;

using parameter = std::variant<std::int64_t, std::string_view>;

// Prepares @p sql and binds @p parameters in order.
auto prepared(sqlite3* connection, statement& query, std::string_view sql, std::initializer_list<parameter> parameters)
    -> std::expected<void, error> {
  if (auto ready = query.prepare(connection, sql); !ready) {
    return std::unexpected(std::move(ready.error()));
  }
  auto index = 0;
  for (auto const& value : parameters) {
    ++index;
    if (auto const* number = std::get_if<std::int64_t>(&value)) {
      if (sqlite3_bind_int64(query.get(), index, *number) != SQLITE_OK) {
        return std::unexpected(sqlite_error(connection, "bind a pool value"));
      }
    } else if (auto bound = bind_text(connection, query.get(), index, std::get<std::string_view>(value), "bind a pool value");
               !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  return {};
}

// Runs one statement that returns no rows.
auto change(sqlite3* connection, std::string_view sql, std::initializer_list<parameter> parameters = {})
    -> std::expected<void, error> {
  statement query;
  if (auto ready = prepared(connection, query, sql, parameters); !ready) {
    return ready;
  }
  if (sqlite3_step(query.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "write the pools"));
  }
  return {};
}

// Calls @p row for every row of @p sql.
auto each(sqlite3* connection, std::string_view sql, std::initializer_list<parameter> parameters,
          std::invocable<sqlite3_stmt*> auto&& row) -> std::expected<void, error> {
  statement query;
  if (auto ready = prepared(connection, query, sql, parameters); !ready) {
    return ready;
  }
  while (true) {
    auto const step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return {};
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read the pools"));
    }
    row(query.get());
  }
}

auto column_text(sqlite3_stmt* row, int column) -> std::string {
  auto const* text = sqlite3_column_text(row, column);
  return text == nullptr
             ? std::string{}
             : std::string{reinterpret_cast<char const*>(text), static_cast<std::size_t>(sqlite3_column_bytes(row, column))};
}

auto column_optional(sqlite3_stmt* row, int column) -> std::optional<std::string> {
  if (sqlite3_column_type(row, column) == SQLITE_NULL) {
    return std::nullopt;
  }
  return column_text(row, column);
}

using slot_counts = std::map<std::string, std::int64_t, std::less<>>;

auto read_capacities(sqlite3* connection) -> std::expected<slot_counts, error> {
  auto out = slot_counts{};
  if (auto read = each(connection, "SELECT name, capacity FROM resource_pools", {},
                       [&](sqlite3_stmt* row) { out.emplace(column_text(row, 0), sqlite3_column_int64(row, 1)); });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  return out;
}

auto of(slot_counts const& counts, std::string_view pool) -> std::int64_t {
  auto const found = counts.find(pool);
  return found == counts.end() ? 0 : found->second;
}

// One waiting request, in the queue's order.
struct waiting {
  std::int64_t                                      position_{};
  std::optional<std::string>                        activity_id_;
  bool                                              ready_{};   // it could start but for the pools
  bool                                              room_{};    // and some worker that serves it can take it now
  bool                                              refused_{}; // a claim fails it, whatever the pools hold
  std::vector<std::pair<std::string, std::int64_t>> uses_;
};

// The queue's waiting requests. An activity is ready when it waits for nothing but slots: pending, not paused or
// cancelled, inside its own timeout and its run's budget, and served by a live worker, whether or not that worker has
// room. It has room when such a worker could claim it now. The budget is judged by the numbers that worker's claim
// uses. One a claim fails instead (its run used up its attempts, deadline or bytes) needs no slot. A caller outside a
// run is always ready and has room: its request says it is there.
auto read_waiting(sqlite3* connection, std::int64_t now) -> std::expected<std::vector<waiting>, error> {
  auto out = std::vector<waiting>{};
  if (auto read = each(connection, R"sql(
WITH queued AS (
  SELECT request.position, request.activity_id, activity.status, activity.activity_type, activity.effect_class,
         activity.contract_id, activity.timeout_at, activity.cancellation_generation, run.root_run_id,
         run.control_intent, run.cancellation_generation AS run_cancellation,
         length(CAST(activity.input_json AS BLOB)) AS input_bytes
  FROM pool_requests AS request
  LEFT JOIN activities AS activity ON activity.id = request.activity_id
  LEFT JOIN workflow_runs AS run ON run.id = activity.run_id
  WHERE request.state = 'waiting'
), outstanding AS (
  SELECT run_id, count(*) AS attempts, sum(input_bytes_reserved) AS input_bytes,
         sum(result_bytes_reserved) AS result_bytes, sum(evidence_bytes_reserved) AS evidence_bytes
  FROM activity_attempt_resource_reservations
  -- Only of the runs in the queue: the table keeps every attempt's.
  WHERE run_id IN (SELECT root_run_id FROM queued) AND status <> 'settled'
  GROUP BY run_id
), budgeted AS (
  SELECT queued.position,
         coalesce(budget.legacy_unbounded, 1) AS unbounded,
         coalesce(outstanding.attempts, 0) AS attempts,
         coalesce(outstanding.attempts, 0) < budget.activity_concurrency_ceiling AS has_slot,
         budget.run_deadline_at <= coalesce(budget.pool_waiting_since, ?1) AS late,
         budget.settled_attempts + coalesce(outstanding.attempts, 0) >= budget.attempt_ceiling AS spent,
         budget.input_bytes_used + coalesce(outstanding.input_bytes, 0) + queued.input_bytes <= budget.input_bytes_ceiling
           AS input_fits,
         budget.result_bytes_ceiling - budget.result_bytes_used - coalesce(outstanding.result_bytes, 0) AS result_left,
         budget.evidence_bytes_ceiling - budget.evidence_bytes_used - coalesce(outstanding.evidence_bytes, 0)
           AS evidence_left,
         budget.result_bytes_ceiling / budget.activity_concurrency_ceiling AS result_share,
         budget.evidence_bytes_ceiling / budget.activity_concurrency_ceiling AS evidence_share
  FROM queued
  LEFT JOIN run_resource_budgets AS budget ON budget.run_id = queued.root_run_id
  LEFT JOIN outstanding ON outstanding.run_id = queued.root_run_id
), serving AS (
  -- Each live worker that serves a queued activity: whether it has room for it, and whether the bytes it reserves fit.
  SELECT queued.position,
         EXISTS (SELECT 1 FROM json_each(worker.room_json) AS free
                 WHERE json_extract(free.value, '$[0]') = queued.activity_type
                   AND json_extract(free.value, '$[1]') = queued.effect_class) AS room,
         coalesce(budgeted.input_fits
           AND coalesce(worker.result_bytes, budgeted.result_share) BETWEEN 1 AND budgeted.result_left
           AND coalesce(worker.evidence_bytes, budgeted.evidence_share) BETWEEN 1 AND budgeted.evidence_left, 0) AS fits
  FROM queued
  INNER JOIN budgeted ON budgeted.position = queued.position
  INNER JOIN pool_workers AS worker ON worker.expires_at > ?1
    AND (queued.contract_id IS NULL OR queued.contract_id IN (SELECT value FROM json_each(worker.contracts_json)))
    AND EXISTS (SELECT 1 FROM json_each(worker.served_json) AS served
                WHERE json_extract(served.value, '$[0]') = queued.activity_type
                  AND json_extract(served.value, '$[1]') = queued.effect_class)
), judged AS (
  SELECT queued.position, queued.activity_id,
    queued.activity_id IS NULL AS outside,
    queued.status = 'pending' AND queued.control_intent IS NULL
      AND queued.cancellation_generation = queued.run_cancellation
      AND (queued.timeout_at IS NULL OR queued.timeout_at > ?1)
      AND (budgeted.unbounded = 1 OR budgeted.has_slot) AS open,
    budgeted.unbounded, budgeted.late, budgeted.spent, budgeted.attempts
  FROM queued
  INNER JOIN budgeted ON budgeted.position = queued.position
)
SELECT judged.position, judged.activity_id,
  judged.outside OR (judged.open AND EXISTS (
    SELECT 1 FROM serving WHERE serving.position = judged.position AND (judged.unbounded = 1 OR serving.fits))),
  judged.outside OR (judged.open AND EXISTS (
    SELECT 1 FROM serving
    WHERE serving.position = judged.position AND serving.room AND (judged.unbounded = 1 OR serving.fits))),
  judged.activity_id IS NOT NULL AND judged.unbounded = 0
    AND (judged.late OR judged.spent
      OR (judged.attempts = 0
        AND EXISTS (SELECT 1 FROM serving WHERE serving.position = judged.position)
        AND NOT EXISTS (SELECT 1 FROM serving WHERE serving.position = judged.position AND serving.fits)))
FROM judged
ORDER BY judged.position
)sql",
                       {now},
                       [&](sqlite3_stmt* row) {
                         out.push_back({.position_    = sqlite3_column_int64(row, 0),
                                        .activity_id_ = column_optional(row, 1),
                                        .ready_       = sqlite3_column_int(row, 2) != 0,
                                        .room_        = sqlite3_column_int(row, 3) != 0,
                                        .refused_     = sqlite3_column_int(row, 4) != 0,
                                        .uses_        = {}});
                       });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  if (auto read = each(connection, R"sql(
SELECT slot.position, slot.pool, slot.slots
FROM pool_request_slots AS slot
INNER JOIN pool_requests AS request ON request.position = slot.position
WHERE request.state = 'waiting'
ORDER BY slot.position, slot.pool
)sql",
                       {},
                       [&](sqlite3_stmt* row) {
                         auto const position = sqlite3_column_int64(row, 0);
                         auto const found    = std::ranges::lower_bound(out, position, {}, &waiting::position_);
                         if (found != out.end() && found->position_ == position) {
                           found->uses_.emplace_back(column_text(row, 1), sqlite3_column_int64(row, 2));
                         }
                       });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  return out;
}

// Brings the waiting marks and the deadline clocks to @p now. A request that stops waiting for a slot adds the time
// to its own total, and a root run's deadline moves by the time during which any request of its tree waited, so
// waits that overlap count once.
auto account(sqlite3* connection, std::int64_t now) -> std::expected<void, error> {
  if (auto closed = change(connection, R"sql(
UPDATE pool_requests
SET waited_ms = waited_ms + max(0, coalesce(released_at, ?1) - blocked_since), blocked_since = NULL
WHERE blocked_since IS NOT NULL AND state <> 'waiting'
)sql",
                           {now});
      !closed) {
    return closed;
  }
  if (auto moved = change(connection, R"sql(
UPDATE run_resource_budgets
SET run_deadline_at = run_deadline_at + max(0, ?1 - pool_waiting_since), pool_waiting_since = NULL
WHERE pool_waiting_since IS NOT NULL AND run_id NOT IN (
  SELECT run.root_run_id FROM pool_requests AS request
  INNER JOIN activities AS activity ON activity.id = request.activity_id
  INNER JOIN workflow_runs AS run ON run.id = activity.run_id
  WHERE request.blocked_since IS NOT NULL)
)sql",
                          {now});
      !moved) {
    return moved;
  }
  return change(connection, R"sql(
UPDATE run_resource_budgets
SET pool_waiting_since = ?1
WHERE pool_waiting_since IS NULL AND run_id IN (
  SELECT run.root_run_id FROM pool_requests AS request
  INNER JOIN activities AS activity ON activity.id = request.activity_id
  INNER JOIN workflow_runs AS run ON run.id = activity.run_id
  WHERE request.blocked_since IS NOT NULL)
)sql",
                {now});
}

// Whether there is a request, a mark or a stopped clock for the queue to work on.
auto queue_in_use(sqlite3* connection) -> std::expected<bool, error> {
  auto busy = false;
  if (auto read = each(connection, R"sql(
SELECT EXISTS (SELECT 1 FROM pool_requests WHERE state IN ('waiting', 'held'))
    OR EXISTS (SELECT 1 FROM pool_requests WHERE blocked_since IS NOT NULL)
    OR EXISTS (SELECT 1 FROM run_resource_budgets WHERE pool_waiting_since IS NOT NULL)
)sql",
                       {}, [&](sqlite3_stmt* row) { busy = sqlite3_column_int(row, 0) != 0; });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  return busy;
}

// Whether this connection has attended a request: the table is made by the first that is.
auto attends(sqlite3* connection) -> std::expected<bool, error> {
  auto found = false;
  if (auto read = each(connection, "SELECT 1 FROM temp.sqlite_master WHERE type = 'table' AND name = 'pool_attended'", {},
                       [&found](sqlite3_stmt*) { found = true; });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  return found;
}

auto forget(sqlite3* connection, std::string_view holder_id) -> std::expected<void, error> {
  auto const made = attends(connection);
  if (!made) {
    return std::unexpected(made.error());
  }
  return *made ? change(connection, "DELETE FROM temp.pool_attended WHERE holder_id = ?1", {holder_id})
               : std::expected<void, error>{};
}

// Extends the leases that ran out while this process still had their callers.
auto keep_attended(sqlite3* connection, std::int64_t now) -> std::expected<void, error> {
  auto const made = attends(connection);
  if (!made) {
    return std::unexpected(made.error());
  }
  if (!*made) {
    return {};
  }
  return change(connection, R"sql(
UPDATE pool_requests
SET lease_expires_at = ?1 + (SELECT lease_ms FROM temp.pool_attended AS kept WHERE kept.holder_id = pool_requests.holder_id)
WHERE lease_expires_at <= ?1 AND holder_id IN (SELECT holder_id FROM temp.pool_attended)
)sql",
                {now});
}

// A transaction around one change of the pools, and the queue settled at its end.
auto settled(sqlite3* connection, timestamp now, std::invocable auto&& body) -> std::expected<void, error> {
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin a pool change"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  if (std::expected<void, error> done = body(); !done) {
    return done;
  }
  if (auto queue = settle_pool_queue(connection, now); !queue) {
    return std::unexpected(std::move(queue.error()));
  }
  return transaction.commit("commit a pool change");
}

auto read_state(sqlite3* connection, std::string_view holder_id) -> std::expected<pool_request_state, error> {
  auto state = std::optional<pool_request_state>{};
  if (auto read = each(connection, "SELECT state FROM pool_requests WHERE holder_id = ?1", {holder_id},
                       [&](sqlite3_stmt* row) {
                         state = column_text(row, 0) == "held" ? pool_request_state::held : pool_request_state::waiting;
                       });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  if (!state) {
    return std::unexpected(error(error_code::not_found, std::format("no request for slots named {}", holder_id)));
  }
  return *state;
}

auto check_pool(std::string_view name, std::uint32_t slots) -> std::optional<std::string> {
  if (!valid_pool_name(name)) {
    return "a pool's name is 1 to 64 characters of a-z, 0-9, '_', '.' and '-'";
  }
  if (slots == 0U || slots > max_pool_slots) {
    return std::format("pool {}: the slots are 1 to {}", name, max_pool_slots);
  }
  return std::nullopt;
}

} // namespace

namespace detail {

/// Records the wait of one granted request (declared in detail.cppm).
/// @param connection The connection, in a write transaction.
/// @param position The request's place in the queue.
/// @param holder `activity` or `caller`.
/// @param now The time of the grant.
auto observe_pool_grant(sqlite3* connection, std::int64_t position, std::string_view holder, timestamp now) -> void {
  if (!telemetry::installed()) {
    return;
  }
  auto grants = std::vector<std::pair<std::string, double>>{};
  static_cast<void>(each(connection, R"sql(
SELECT slot.pool, request.waited_ms
FROM pool_requests AS request
INNER JOIN pool_request_slots AS slot ON slot.position = request.position
WHERE request.position = ?1
)sql",
                         {position}, [&](sqlite3_stmt* row) {
                           grants.emplace_back(column_text(row, 0), static_cast<double>(sqlite3_column_int64(row, 1)));
                         }));
  after_commit(connection, [grants = std::move(grants), holder = std::string{holder}, now] {
    for (auto const& [pool, waited] : grants) {
      telemetry::emit(
          telemetry::metric_point{.name_       = "engine.pool.wait",
                                  .unit_       = "ms",
                                  .instrument_ = telemetry::instrument::histogram,
                                  .value_      = waited,
                                  .attributes_ = {{.key_ = "pool", .value_ = pool}, {.key_ = "holder", .value_ = holder}},
                                  .time_       = now});
    }
  });
}

/// The queue's rule, in one place. Requests are taken in the order they joined it. One is left waiting when, for any
/// pool it names, the slots held plus those every older ready request names plus its own exceed the capacity; so
/// nothing passes an older request, and a request that could start for no other reason than a slot holds nothing back.
/// A caller outside a run is given its slots here; an activity's are taken by its claim.
/// @param connection The connection, in a write transaction.
/// @param now The time of the change.
/// @return The activities a claim must leave waiting, as a JSON array, or a store error.
auto settle_pool_queue(sqlite3* connection, timestamp now) -> std::expected<std::string, error> {
  auto const at   = to_milliseconds(now);
  auto const busy = queue_in_use(connection);
  if (!busy) {
    return std::unexpected(busy.error());
  }
  if (!*busy) {
    return std::string{"[]"};
  }
  if (auto kept = keep_attended(connection, at); !kept) {
    return std::unexpected(std::move(kept.error()));
  }
  if (auto expired = change(connection, "DELETE FROM pool_requests WHERE lease_expires_at <= ?1", {at}); !expired) {
    return std::unexpected(std::move(expired.error()));
  }
  if (auto forgotten = change(connection, "DELETE FROM pool_workers WHERE expires_at <= ?1", {at}); !forgotten) {
    return std::unexpected(std::move(forgotten.error()));
  }
  auto capacities = read_capacities(connection);
  if (!capacities) {
    return std::unexpected(std::move(capacities.error()));
  }
  auto taken = slot_counts{};
  if (auto read = each(connection, R"sql(
SELECT slot.pool, sum(slot.slots)
FROM pool_requests AS request
INNER JOIN pool_request_slots AS slot ON slot.position = request.position
WHERE request.state = 'held'
GROUP BY slot.pool
)sql",
                       {}, [&](sqlite3_stmt* row) { taken.emplace(column_text(row, 0), sqlite3_column_int64(row, 1)); });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  auto queue = read_waiting(connection, at);
  if (!queue) {
    return std::unexpected(std::move(queue.error()));
  }

  auto const too_large = [&](waiting const& request) {
    return std::ranges::any_of(request.uses_, [&](auto const& use) { return use.second > of(*capacities, use.first); });
  };
  auto const fits = [&](waiting const& request, slot_counts const& ahead) {
    return std::ranges::all_of(request.uses_, [&](auto const& use) {
      return of(taken, use.first) + of(ahead, use.first) + use.second <= of(*capacities, use.first);
    });
  };
  // What a request keeps from those behind it: only while a worker can take it, so a full one holds nothing back.
  auto const hold_place = [&](waiting const& request, slot_counts& ahead) {
    if (!too_large(request) && !request.refused_ && request.room_) {
      for (auto const& [pool, slots] : request.uses_) {
        ahead[pool] += slots;
      }
    }
  };

  // First the grants to callers outside a run, so that every mark below counts the slots they took.
  auto ahead     = slot_counts{};
  auto ungranted = std::vector<waiting const*>{};
  for (auto const& request : *queue) {
    auto const outside = !request.activity_id_;
    if (outside && too_large(request)) {
      // Its capacity was lowered below what it asks: it can never be granted, and its caller hears it is gone.
      if (auto dropped = change(connection, "DELETE FROM pool_requests WHERE position = ?1", {request.position_}); !dropped) {
        return std::unexpected(std::move(dropped.error()));
      }
      continue;
    }
    if (outside && fits(request, ahead)) {
      if (auto granted = change(connection, R"sql(
UPDATE pool_requests
SET state = 'held', granted_at = ?1, queued_at = coalesce(queued_at, ?1),
    waited_ms = waited_ms + max(0, ?1 - coalesce(blocked_since, ?1)), blocked_since = NULL
WHERE position = ?2
)sql",
                                {at, request.position_});
          !granted) {
        return std::unexpected(std::move(granted.error()));
      }
      for (auto const& [pool, slots] : request.uses_) {
        taken[pool] += slots;
      }
      observe_pool_grant(connection, request.position_, "caller", now);
      continue;
    }
    hold_place(request, ahead);
    ungranted.push_back(&request);
  }

  ahead.clear();
  json::writer left;
  left.begin_array();
  for (auto const* waiter : ungranted) {
    auto const& request = *waiter;
    auto const  refused = too_large(request) || request.refused_;
    auto const  blocked = !refused && !fits(request, ahead);
    if (blocked && request.activity_id_) {
      left.value(*request.activity_id_);
    }
    auto const for_slot = blocked && request.ready_;
    hold_place(request, ahead);
    if (auto marked = change(connection, R"sql(
UPDATE pool_requests
SET queued_at = coalesce(queued_at, ?1),
    waited_ms = waited_ms + CASE WHEN ?2 = 0 AND blocked_since IS NOT NULL THEN max(0, ?1 - blocked_since) ELSE 0 END,
    blocked_since = CASE WHEN ?2 = 0 THEN NULL ELSE coalesce(blocked_since, ?1) END
WHERE position = ?3 AND (queued_at IS NULL OR (blocked_since IS NOT NULL) <> ?2)
)sql",
                             {at, std::int64_t{for_slot}, request.position_});
        !marked) {
      return std::unexpected(std::move(marked.error()));
    }
  }
  if (auto moved = account(connection, at); !moved) {
    return std::unexpected(std::move(moved.error()));
  }
  auto out = left.end_array().finish();
  if (!out) {
    return std::unexpected(error(error_code::invalid_data, "the waiting activities cannot be written"));
  }
  return std::move(*out);
}

/// Why a call may not use what it names (declared in detail.cppm).
/// @param connection The connection.
/// @param run_id The run that makes the call.
/// @param retry_policy_json The call's frozen options.
/// @return The reason, nothing when it may, or a store error.
auto pool_use_refusal(sqlite3* connection, std::string_view run_id, std::string_view retry_policy_json)
    -> std::expected<std::optional<std::string>, error> {
  auto document = json::document::parse(retry_policy_json);
  if (!document) {
    return std::optional<std::string>{};
  }
  auto const uses = document->root().at_key("uses");
  if (!uses) {
    return std::optional<std::string>{};
  }
  auto const members = uses->get_object();
  if (!members) {
    return std::optional<std::string>{"uses must be an object of pool names to slots"};
  }
  auto capacities = read_capacities(connection);
  if (!capacities) {
    return std::unexpected(std::move(capacities.error()));
  }
  // The manifest of the bundle whose definition the run runs, when it is one: a child run is held to its own.
  auto bundled = false;
  auto stated  = slot_counts{};
  if (auto read = each(connection, R"sql(
SELECT stated.pool, stated.slots
FROM workflow_runs AS run
INNER JOIN workflow_bundles AS bundle ON bundle.definition_id = run.definition_id
LEFT JOIN workflow_bundle_pools AS stated ON stated.bundle_id = bundle.id
WHERE run.id = ?1
)sql",
                       {run_id},
                       [&](sqlite3_stmt* row) {
                         bundled = true;
                         if (sqlite3_column_type(row, 0) != SQLITE_NULL) {
                           stated.emplace(column_text(row, 0), sqlite3_column_int64(row, 1));
                         }
                       });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  for (auto const& member : *members) {
    auto const name  = std::string{member.key_};
    auto const slots = member.value_.get<std::int64_t>();
    if (!slots || *slots < 1) {
      return std::optional{std::format("uses.{} must be an integer of at least 1", name)};
    }
    if (!capacities->contains(name)) {
      return std::optional{std::format("there is no pool named {}", name)};
    }
    if (*slots > of(*capacities, name)) {
      return std::optional{
          std::format("uses.{} is {}, more than the pool's capacity of {}", name, *slots, of(*capacities, name))};
    }
    if (bundled && !stated.contains(name)) {
      return std::optional{std::format("the bundle's manifest states no use of pool {}", name)};
    }
    if (bundled && *slots > of(stated, name)) {
      return std::optional{
          std::format("uses.{} is {}, more than the {} the bundle's manifest states", name, *slots, of(stated, name))};
    }
  }
  return std::optional<std::string>{};
}

} // namespace detail

auto valid_pool_name(std::string_view name) noexcept -> bool {
  return !name.empty() && name.size() <= 64U && std::ranges::all_of(name, [](char letter) {
    return (letter >= 'a' && letter <= 'z') || (letter >= '0' && letter <= '9') || letter == '_' || letter == '.' ||
           letter == '-';
  });
}

auto activity_repository::mark_pool_worker_full(std::string_view worker_id) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot mark a worker of a closed database"));
  }
  auto* connection = _database->native_handle();
  auto  roomy      = false;
  // Read first: most passes find nothing to change and take no write lock.
  if (auto read = each(connection, "SELECT 1 FROM pool_workers WHERE worker_id = ?1 AND room_json <> '[]'", {worker_id},
                       [&roomy](sqlite3_stmt*) { roomy = true; });
      !read) {
    return read;
  }
  if (!roomy) {
    return {};
  }
  return change(connection, "UPDATE pool_workers SET room_json = '[]' WHERE worker_id = ?1", {worker_id});
}

auto activity_repository::settle_pools(timestamp now) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot settle the pools of a closed database"));
  }
  auto* connection = _database->native_handle();
  // Read first, so a pass over a database whose pools nothing uses takes no write lock.
  auto const busy = queue_in_use(connection);
  if (!busy) {
    return std::unexpected(busy.error());
  }
  if (!*busy) {
    return {};
  }
  return settled(connection, now, [] { return std::expected<void, error>{}; });
}

pool_repository::pool_repository(database& target) noexcept : _database(&target) {
}

auto pool_repository::configure(const std::vector<pool_definition>& pools, timestamp now) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot set the pools of a closed database"));
  }
  auto names = std::set<std::string_view>{};
  for (auto const& pool : pools) {
    if (auto const wrong = check_pool(pool.name_, pool.capacity_)) {
      return std::unexpected(error(error_code::invalid_data, *wrong));
    }
    if (!names.insert(pool.name_).second) {
      return std::unexpected(error(error_code::invalid_data, std::format("pool {} is named twice", pool.name_)));
    }
  }
  json::writer kept;
  kept.begin_array();
  for (auto const& pool : pools) {
    kept.value(pool.name_);
  }
  auto const listed = kept.end_array().finish();
  if (!listed) {
    return std::unexpected(error(error_code::invalid_data, "the pools cannot be written"));
  }
  auto* connection = _database->native_handle();
  return settled(connection, now, [&]() -> std::expected<void, error> {
    if (auto removed = change(connection, "DELETE FROM resource_pools WHERE name NOT IN (SELECT value FROM json_each(?1))",
                              {std::string_view{*listed}});
        !removed) {
      return removed;
    }
    for (auto const& pool : pools) {
      if (auto written = change(connection, R"sql(
INSERT INTO resource_pools (name, capacity) VALUES (?1, ?2)
ON CONFLICT (name) DO UPDATE SET capacity = excluded.capacity
)sql",
                                {std::string_view{pool.name_}, std::int64_t{pool.capacity_}});
          !written) {
        return written;
      }
    }
    return {};
  });
}

auto pool_repository::definitions() const -> std::expected<std::vector<pool_definition>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read the pools of a closed database"));
  }
  auto capacities = read_capacities(_database->native_handle());
  if (!capacities) {
    return std::unexpected(std::move(capacities.error()));
  }
  auto out = std::vector<pool_definition>{};
  for (auto const& [name, capacity] : *capacities) {
    out.push_back({.name_ = name, .capacity_ = static_cast<std::uint32_t>(capacity)});
  }
  return out;
}

auto pool_repository::request(const pool_request& request) -> std::expected<pool_request_state, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot ask for slots of a closed database"));
  }
  if (request.holder_id_.empty() || request.label_.size() > max_label_bytes || request.uses_.empty() ||
      request.lease_expires_at_ <= request.now_) {
    return std::unexpected(error(
        error_code::invalid_data,
        std::format("a request for slots needs an id, a use, a future lease and a label of at most {} bytes", max_label_bytes)));
  }
  auto* connection = _database->native_handle();
  auto  asked      = settled(connection, request.now_, [&]() -> std::expected<void, error> {
    auto capacities = read_capacities(connection);
    if (!capacities) {
      return std::unexpected(std::move(capacities.error()));
    }
    auto names = std::set<std::string_view>{};
    for (auto const& use : request.uses_) {
      if (auto const wrong = check_pool(use.pool_, use.slots_)) {
        return std::unexpected(error(error_code::invalid_data, *wrong));
      }
      if (!names.insert(use.pool_).second) {
        return std::unexpected(error(error_code::invalid_data, std::format("pool {} is named twice", use.pool_)));
      }
      if (!capacities->contains(use.pool_)) {
        return std::unexpected(error(error_code::not_found, std::format("there is no pool named {}", use.pool_)));
      }
      if (std::int64_t{use.slots_} > of(*capacities, use.pool_)) {
        return std::unexpected(error(error_code::invalid_data, std::format("pool {} has {} slots, fewer than the {} asked",
                                                                           use.pool_, of(*capacities, use.pool_), use.slots_)));
      }
    }
    auto const now = to_milliseconds(request.now_);
    if (auto added = change(connection, R"sql(
INSERT INTO pool_requests (holder_id, label, state, queued_at, lease_expires_at) VALUES (?1, ?2, 'waiting', ?3, ?4)
)sql",
                            {std::string_view{request.holder_id_}, std::string_view{request.label_}, now,
                             to_milliseconds(request.lease_expires_at_)});
        !added) {
      return added;
    }
    for (auto const& use : request.uses_) {
      if (auto added = change(connection, R"sql(
INSERT INTO pool_request_slots (position, pool, slots)
SELECT position, ?2, ?3 FROM pool_requests WHERE holder_id = ?1
)sql",
                              {std::string_view{request.holder_id_}, std::string_view{use.pool_}, std::int64_t{use.slots_}});
          !added) {
        return added;
      }
    }
    return {};
  });
  if (!asked) {
    return std::unexpected(std::move(asked.error()));
  }
  return read_state(connection, request.holder_id_);
}

auto pool_repository::renew(std::string_view holder_id, timestamp now, timestamp lease_expires_at)
    -> std::expected<pool_request_state, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot renew a request in a closed database"));
  }
  auto* connection = _database->native_handle();
  auto  renewed    = settled(connection, now, [&] {
    return change(connection, "UPDATE pool_requests SET lease_expires_at = ?1 WHERE holder_id = ?2",
                  {to_milliseconds(lease_expires_at), holder_id});
  });
  if (!renewed) {
    return std::unexpected(std::move(renewed.error()));
  }
  return read_state(connection, holder_id);
}

auto pool_repository::state(std::string_view holder_id) const -> std::expected<pool_request_state, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a request of a closed database"));
  }
  return read_state(_database->native_handle(), holder_id);
}

auto pool_repository::attend(std::string_view holder_id, std::chrono::milliseconds lease) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot attend a request of a closed database"));
  }
  auto* connection = _database->native_handle();
  if (auto made =
          change(connection,
                 "CREATE TEMP TABLE IF NOT EXISTS pool_attended (holder_id text primary key, lease_ms integer not null)", {});
      !made) {
    return made;
  }
  return change(connection, "INSERT OR REPLACE INTO temp.pool_attended (holder_id, lease_ms) VALUES (?1, ?2)",
                {holder_id, std::int64_t{lease.count()}});
}

auto pool_repository::abandon(std::span<const std::string> holder_ids, timestamp now) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot let go of requests of a closed database"));
  }
  auto* connection = _database->native_handle();
  // First, and outside the transaction: whether or not the rest is written, nothing extends these leases again.
  for (auto const& holder : holder_ids) {
    if (auto forgotten = forget(connection, holder); !forgotten) {
      return forgotten;
    }
  }
  return settled(connection, now, [&]() -> std::expected<void, error> {
    for (auto const& holder : holder_ids) {
      if (auto left = change(connection, "DELETE FROM pool_requests WHERE holder_id = ?1 AND state = 'waiting'",
                             {std::string_view{holder}});
          !left) {
        return left;
      }
    }
    return {};
  });
}

auto pool_repository::release(std::string_view holder_id, timestamp now) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot release slots of a closed database"));
  }
  auto* connection = _database->native_handle();
  // First, and outside the transaction: a caller that is gone has its lease as the last resort, so nothing may
  // extend it, also when the write below fails.
  if (auto forgotten = forget(connection, holder_id); !forgotten) {
    return forgotten;
  }
  return settled(connection, now, [&]() -> std::expected<void, error> {
    return change(connection, "DELETE FROM pool_requests WHERE holder_id = ?1", {holder_id});
  });
}

auto pool_repository::list(timestamp now) const -> std::expected<std::vector<pool_state>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read the pools of a closed database"));
  }
  auto* connection = _database->native_handle();
  auto  capacities = read_capacities(connection);
  if (!capacities) {
    return std::unexpected(std::move(capacities.error()));
  }
  auto pools = std::map<std::string, pool_state, std::less<>>{};
  for (auto const& [name, capacity] : *capacities) {
    pools.emplace(name, pool_state{.name_ = name, .capacity_ = static_cast<std::uint32_t>(capacity)});
  }
  if (auto read = each(connection, R"sql(
SELECT slot.pool, slot.slots, request.state, activity.run_id, request.activity_id, request.holder_id, request.label,
       CASE WHEN request.state = 'held' THEN request.granted_at ELSE coalesce(request.queued_at, ?1) END,
       request.blocked_since IS NOT NULL,
       request.waited_ms + coalesce(max(0, ?1 - request.blocked_since), 0)
FROM pool_requests AS request
INNER JOIN pool_request_slots AS slot ON slot.position = request.position
LEFT JOIN activities AS activity ON activity.id = request.activity_id
WHERE request.state IN ('waiting', 'held') AND (request.lease_expires_at IS NULL OR request.lease_expires_at > ?1)
ORDER BY slot.pool, request.position
)sql",
                       {to_milliseconds(now)},
                       [&](sqlite3_stmt* row) {
                         auto const name  = column_text(row, 0);
                         auto&      pool  = pools.try_emplace(name, pool_state{.name_ = name}).first->second;
                         auto       entry = pool_entry{
                             .run_id_         = column_optional(row, 3),
                             .activity_id_    = column_optional(row, 4),
                             .holder_id_      = column_optional(row, 5),
                             .label_          = column_optional(row, 6),
                             .slots_          = static_cast<std::uint32_t>(sqlite3_column_int64(row, 1)),
                             .since_          = from_milliseconds(sqlite3_column_int64(row, 7)),
                             .waits_for_slot_ = sqlite3_column_int(row, 8) != 0,
                             .waited_         = std::chrono::milliseconds{sqlite3_column_int64(row, 9)},
                         };
                         if (column_text(row, 2) == "held") {
                           pool.held_ += entry.slots_;
                           pool.holders_.push_back(std::move(entry));
                         } else {
                           pool.waiters_.push_back(std::move(entry));
                         }
                       });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  auto out = std::vector<pool_state>{};
  for (auto& [name, pool] : pools) {
    out.push_back(std::move(pool));
  }
  return out;
}

} // namespace centurion::engine::store
