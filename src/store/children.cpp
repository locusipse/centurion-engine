/// @file
/// @brief Implements owned child workflow groups in the workflow repository.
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

constexpr std::size_t   maximum_items       = 10'000;
constexpr std::uint32_t maximum_concurrency = 256;
constexpr std::size_t   maximum_depth       = 8;

auto failure_mode_name(child_failure_mode mode) noexcept -> std::string_view {
  return mode == child_failure_mode::fail_fast ? "fail_fast" : "collect_all";
}

auto parse_item_status(std::string_view value) -> std::expected<child_item_status, error> {
  if (value == "waiting")
    return child_item_status::waiting;
  if (value == "started")
    return child_item_status::started;
  if (value == "settled")
    return child_item_status::settled;
  if (value == "skipped")
    return child_item_status::skipped;
  return std::unexpected(error(error_code::sqlite, std::format("unknown child item status {}", value)));
}

auto optional_integer(sqlite3_stmt* row, int column) -> std::optional<std::uint64_t> {
  return sqlite3_column_type(row, column) == SQLITE_NULL
             ? std::nullopt
             : std::optional{static_cast<std::uint64_t>(sqlite3_column_int64(row, column))};
}

constexpr std::string_view group_columns = "parent_run_id, command_key, on_failure, concurrency, item_count, group_digest, "
                                           "status, settled_through, triggered_by, created_at, resolved_at";

auto read_group_row(sqlite3_stmt* row) -> std::expected<child_group, error> {
  auto parent = required_text(row, 0, "workflow_child_groups.parent_run_id");
  auto key    = required_text(row, 1, "workflow_child_groups.command_key");
  auto mode   = required_text(row, 2, "workflow_child_groups.on_failure");
  auto digest = required_text(row, 5, "workflow_child_groups.group_digest");
  auto status = required_text(row, 6, "workflow_child_groups.status");
  if (!parent || !key || !mode || !digest || !status)
    return std::unexpected(error(error_code::sqlite, "workflow child group row is malformed"));
  return child_group{
      .parent_run_id_   = std::move(*parent),
      .command_key_     = std::move(*key),
      .on_failure_      = *mode == "fail_fast" ? child_failure_mode::fail_fast : child_failure_mode::collect_all,
      .concurrency_     = static_cast<std::uint32_t>(sqlite3_column_int64(row, 3)),
      .item_count_      = static_cast<std::uint32_t>(sqlite3_column_int64(row, 4)),
      .group_digest_    = std::move(*digest),
      .open_            = *status == "open",
      .settled_through_ = optional_integer(row, 7),
      .triggered_by_    = optional_text(row, 8),
      .created_at_      = from_milliseconds(sqlite3_column_int64(row, 9)),
      .resolved_at_     = sqlite3_column_type(row, 10) == SQLITE_NULL
                              ? std::nullopt
                              : std::optional{from_milliseconds(sqlite3_column_int64(row, 10))},
  };
}

constexpr std::string_view item_columns =
    "parent_run_id, command_key, item_key, ordinal, workflow_ref, definition_id, input_json, input_sha256, "
    "child_run_id, status, settle_ordinal, terminal_status, refusal_json";

auto read_item_row(sqlite3_stmt* row) -> std::expected<child_item, error> {
  auto parent   = required_text(row, 0, "workflow_child_items.parent_run_id");
  auto key      = required_text(row, 1, "workflow_child_items.command_key");
  auto item_key = required_text(row, 2, "workflow_child_items.item_key");
  auto workflow = required_text(row, 4, "workflow_child_items.workflow_ref");
  auto input    = required_text(row, 6, "workflow_child_items.input_json");
  auto digest   = required_text(row, 7, "workflow_child_items.input_sha256");
  auto status   = required_text(row, 9, "workflow_child_items.status");
  if (!parent || !key || !item_key || !workflow || !input || !digest || !status)
    return std::unexpected(error(error_code::sqlite, "workflow child item row is malformed"));
  auto parsed = parse_item_status(*status);
  if (!parsed)
    return std::unexpected(std::move(parsed.error()));
  return child_item{
      .parent_run_id_   = std::move(*parent),
      .command_key_     = std::move(*key),
      .item_key_        = std::move(*item_key),
      .ordinal_         = static_cast<std::uint32_t>(sqlite3_column_int64(row, 3)),
      .workflow_ref_    = std::move(*workflow),
      .definition_id_   = optional_text(row, 5),
      .input_json_      = std::move(*input),
      .input_sha256_    = std::move(*digest),
      .child_run_id_    = optional_text(row, 8),
      .status_          = *parsed,
      .settle_ordinal_  = optional_integer(row, 10),
      .terminal_status_ = optional_text(row, 11),
      .refusal_json_    = optional_text(row, 12),
  };
}

auto read_group(sqlite3* connection, std::string_view parent_run_id, std::string_view command_key)
    -> std::expected<std::optional<child_group>, error> {
  statement query;
  if (auto prepared = query.prepare(
          connection,
          std::format("SELECT {} FROM workflow_child_groups WHERE parent_run_id = ?1 AND command_key = ?2", group_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, parent_run_id, "bind child group parent"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, command_key, "bind child group key"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<child_group>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read child group"));
  auto group = read_group_row(query.get());
  if (!group)
    return std::unexpected(std::move(group.error()));
  return std::optional{std::move(*group)};
}

auto read_items(sqlite3* connection, std::string_view parent_run_id, std::string_view command_key)
    -> std::expected<std::vector<child_item>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, std::format("SELECT {} FROM workflow_child_items WHERE parent_run_id = ?1 "
                                                            "AND command_key = ?2 ORDER BY ordinal",
                                                            item_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, parent_run_id, "bind child items parent"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, command_key, "bind child items key"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<child_item> items;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return items;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read child items"));
    auto item = read_item_row(query.get());
    if (!item)
      return std::unexpected(std::move(item.error()));
    items.push_back(std::move(*item));
  }
}

// Settles an item `refused`, with its group's next settlement ordinal.
auto refuse_item(sqlite3* connection, std::string_view parent_run_id, std::string_view command_key, std::string_view item_key,
                 std::string_view refusal_json) -> std::expected<void, error> {
  statement refuse;
  if (auto prepared = refuse.prepare(connection, R"sql(
UPDATE workflow_child_items
SET status = 'settled', terminal_status = 'refused', refusal_json = ?4,
    settle_ordinal = (
      SELECT coalesce(max(sibling.settle_ordinal), 0) + 1 FROM workflow_child_items AS sibling
      WHERE sibling.parent_run_id = ?1 AND sibling.command_key = ?2
    )
WHERE parent_run_id = ?1 AND command_key = ?2 AND item_key = ?3 AND status = 'waiting'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array values{parent_run_id, command_key, item_key, refusal_json};
  for (int index = 0; auto value : values) {
    if (auto bound = bind_text(connection, refuse.get(), ++index, value, "bind refused child item"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(refuse.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(sqlite_error(connection, "refuse child item"));
  return {};
}

// A JSON string literal for @p text.
auto json_string(std::string_view text) -> std::string {
  std::string out{"\""};
  for (const char byte : text) {
    switch (byte) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    default:
      if (static_cast<unsigned char>(byte) < 0x20)
        out += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(byte)));
      else
        out += byte;
    }
  }
  out += '"';
  return out;
}

auto refusal(std::string_view code, std::string_view message) -> std::string {
  return std::format(R"json({{"code":{},"message":{},"schema_version":1}})json", json_string(code), json_string(message));
}

// The parent's grants of the named capabilities, with the parent's limits; or the first name the parent
// doesn't hold.
auto narrow_grants(std::vector<capability_grant> held, std::span<const std::string> names)
    -> std::expected<std::vector<capability_grant>, std::string> {
  for (auto const& name : names) {
    if (!std::ranges::contains(held, name, &capability_grant::capability_))
      return std::unexpected(name);
  }
  std::erase_if(held, [&](const capability_grant& grant) { return !std::ranges::contains(names, grant.capability_); });
  return held;
}

auto not_granted(std::string_view name) -> std::string {
  return refusal("capability_not_granted",
                 std::format("the child names {}, a capability its parent doesn't hold; a child holds at most its parent's "
                             "grants",
                             name));
}

// The canonical JSON array of grant names.
auto names_json(std::span<const std::string> names) -> std::string {
  std::string out = "[";
  for (auto const& name : names) {
    if (out.size() > 1U)
      out += ',';
    out += json_string(name);
  }
  return out + "]";
}

// An item key: 1 to 128 bytes of letters, digits, `.`, `:`, `_` and `-`.
auto valid_item_key(std::string_view key) noexcept -> bool {
  return !key.empty() && key.size() <= 128 && std::ranges::all_of(key, [](char byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '.' ||
           byte == ':' || byte == '_' || byte == '-';
  });
}

} // namespace

auto child_group_digest(std::span<const child_item_request> items) -> std::string {
  std::string material;
  for (auto const& item : items) {
    material += item.item_key_;
    material += '\n';
    material += item.workflow_ref_;
    material += '\n';
    material += crypto::sha256_hex(item.input_json_);
    material += '\n';
    // Named grants join the digest only when present, so a group without them keeps its digest.
    if (item.grant_names_) {
      auto names = *item.grant_names_;
      std::ranges::sort(names);
      material += "grants:";
      material += names_json(names);
      material += '\n';
    }
  }
  return crypto::sha256_hex(material);
}

auto workflow_repository::request_children(const request_children_request& request) -> std::expected<workflow_run, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot request child workflows in a closed database"));
  if (request.items_.empty() || request.items_.size() > maximum_items || request.concurrency_ == 0 ||
      request.concurrency_ > maximum_concurrency || request.command_key_.empty())
    return std::unexpected(error(error_code::invalid_data, "a child group needs 1 to 10,000 items, a concurrency of 1 to 256 "
                                                           "and a command key"));
  for (auto const& item : request.items_) {
    if (item.definition_id_.has_value() == item.refusal_json_.has_value())
      return std::unexpected(error(error_code::invalid_data, "a child item is either resolved or refused"));
    if (!valid_item_key(item.item_key_))
      return std::unexpected(error(error_code::invalid_data, "a child item key is 1 to 128 bytes of letters, digits, '.', "
                                                             "':', '_' and '-'"));
  }
  auto expected_sequence = sqlite_integer(request.expected_sequence_, "expected workflow sequence");
  if (!expected_sequence)
    return std::unexpected(std::move(expected_sequence.error()));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin child group request"); !begun)
    return std::unexpected(std::move(begun.error()));

  statement update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'waiting_children', replay_count = replay_count + 1, updated_at = ?1
WHERE id = ?2 AND status = 'running' AND last_event_sequence = ?3 AND control_intent IS NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.created_at_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind child group time"));
  if (auto bound = bind_text(connection, update_run.get(), 2, request.run_id_, "bind child group parent"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update_run.get(), 3, *expected_sequence) != SQLITE_OK || sqlite3_step(update_run.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "move a run to waiting_children"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "workflow run changed before its child group was recorded"));

  const auto digest = child_group_digest(request.items_);
  statement  group;
  if (auto prepared = group.prepare(connection, R"sql(
INSERT INTO workflow_child_groups (parent_run_id, command_key, on_failure, concurrency, item_count, group_digest, status,
  created_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, 'open', ?7)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, group.get(), 1, request.run_id_, "bind child group parent"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, group.get(), 2, request.command_key_, "bind child group key"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, group.get(), 3, failure_mode_name(request.on_failure_), "bind child group mode"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, group.get(), 6, digest, "bind child group digest"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(group.get(), 4, request.concurrency_) != SQLITE_OK ||
      sqlite3_bind_int64(group.get(), 5, static_cast<std::int64_t>(request.items_.size())) != SQLITE_OK ||
      sqlite3_bind_int64(group.get(), 7, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(group.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert child group"));

  for (std::size_t ordinal = 0; ordinal < request.items_.size(); ++ordinal) {
    auto const& item = request.items_[ordinal];
    statement   insert;
    if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO workflow_child_items (parent_run_id, command_key, item_key, ordinal, workflow_ref, definition_id, input_json,
  input_sha256, status, grant_names_json, run_input_json)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 'waiting', ?9, ?10)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    const auto input_digest = crypto::sha256_hex(item.input_json_);
    if (auto bound = bind_text(connection, insert.get(), 1, request.run_id_, "bind child item parent"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, insert.get(), 2, request.command_key_, "bind child item group"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, insert.get(), 3, item.item_key_, "bind child item key"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, insert.get(), 5, item.workflow_ref_, "bind child item workflow"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_optional_text(connection, insert.get(), 6, item.definition_id_, "bind child item definition"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, insert.get(), 7, item.input_json_, "bind child item input"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, insert.get(), 8, input_digest, "bind child item input digest"); !bound)
      return std::unexpected(std::move(bound.error()));
    std::optional<std::string> names;
    if (item.grant_names_) {
      auto sorted = *item.grant_names_;
      std::ranges::sort(sorted);
      sorted.erase(std::ranges::unique(sorted).begin(), sorted.end());
      names = names_json(sorted);
    }
    if (auto bound = bind_optional_text(connection, insert.get(), 9, names, "bind child item grants"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_optional_text(connection, insert.get(), 10, item.run_input_json_, "bind child item run input"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(insert.get(), 4, static_cast<std::int64_t>(ordinal)) != SQLITE_OK ||
        sqlite3_step(insert.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(connection, "insert child item"));
    if (item.refusal_json_) {
      if (auto refused = refuse_item(connection, request.run_id_, request.command_key_, item.item_key_, *item.refusal_json_);
          !refused)
        return std::unexpected(std::move(refused.error()));
    }
  }

  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.run_id_,
      .sequence_           = request.expected_sequence_ + 1U,
      .event_type_         = "children.requested",
      .command_key_        = request.command_key_,
      .activity_id_        = std::nullopt,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = std::format(R"json({{"command_key":{},"concurrency":{},"group_digest":"{}","item_count":{},)json"
                                         R"json("on_failure":"{}","schema_version":1}})json",
                                         json_string(request.command_key_), request.concurrency_, digest, request.items_.size(),
                                         failure_mode_name(request.on_failure_)),
      .created_at_         = request.created_at_,
  };
  if (auto inserted = insert_event(connection, event); !inserted)
    return std::unexpected(std::move(inserted.error()));
  if (auto committed = transaction.commit("commit child group request"); !committed)
    return std::unexpected(std::move(committed.error()));
  _notify(request.run_id_, event.sequence_);
  auto updated = run(request.run_id_);
  if (!updated)
    return std::unexpected(std::move(updated.error()));
  if (!*updated)
    return std::unexpected(error(error_code::sqlite, "a run waiting on children cannot be read back"));
  return std::move(**updated);
}

auto workflow_repository::child_group(std::string_view parent_run_id, std::string_view command_key) const
    -> std::expected<std::optional<store::child_group>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read a child group in a closed database"));
  return read_group(_database->native_handle(), parent_run_id, command_key);
}

auto workflow_repository::child_items(std::string_view parent_run_id, std::string_view command_key) const
    -> std::expected<std::vector<child_item>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read child items in a closed database"));
  return read_items(_database->native_handle(), parent_run_id, command_key);
}

auto workflow_repository::open_child_groups() const -> std::expected<std::vector<store::child_group>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot list child groups in a closed database"));
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, std::format(R"sql(
SELECT {} FROM workflow_child_groups AS g
WHERE g.status = 'open' AND EXISTS (
  SELECT 1 FROM workflow_runs AS parent WHERE parent.id = g.parent_run_id AND parent.status = 'waiting_children'
)
ORDER BY g.created_at, g.parent_run_id, g.command_key
)sql",
                                                            group_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  std::vector<store::child_group> groups;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return groups;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "list open child groups"));
    auto group = read_group_row(query.get());
    if (!group)
      return std::unexpected(std::move(group.error()));
    groups.push_back(std::move(*group));
  }
}

auto workflow_repository::start_next_child(std::string_view parent_run_id, std::string_view command_key,
                                           std::string_view child_run_id, std::string_view event_id, timestamp now)
    -> std::expected<std::optional<child_item>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot start a child workflow in a closed database"));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin child start"); !begun)
    return std::unexpected(std::move(begun.error()));
  const auto nothing = [&]() -> std::expected<std::optional<child_item>, error> {
    if (auto committed = transaction.commit("end child start"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::optional<child_item>{};
  };

  auto parent = run(parent_run_id);
  if (!parent)
    return std::unexpected(std::move(parent.error()));
  if (!*parent || (**parent).status_ != run_status::waiting_children || (**parent).control_intent_)
    return nothing();
  auto group = read_group(connection, parent_run_id, command_key);
  if (!group)
    return std::unexpected(std::move(group.error()));
  if (!*group || !(**group).open_)
    return nothing();
  auto items = read_items(connection, parent_run_id, command_key);
  if (!items)
    return std::unexpected(std::move(items.error()));
  const auto live = std::ranges::count(*items, child_item_status::started, &child_item::status_);
  const auto next = std::ranges::find(*items, child_item_status::waiting, &child_item::status_);
  if (next == items->end() || static_cast<std::uint32_t>(live) >= (**group).concurrency_)
    return nothing();

  const auto settle_refused = [&](std::string_view code,
                                  std::string_view message) -> std::expected<std::optional<child_item>, error> {
    auto json = refusal(code, message);
    if (auto refused = refuse_item(connection, parent_run_id, command_key, next->item_key_, json); !refused)
      return std::unexpected(std::move(refused.error()));
    if (auto committed = transaction.commit("commit refused child"); !committed)
      return std::unexpected(std::move(committed.error()));
    auto reread = read_items(connection, parent_run_id, command_key);
    if (!reread)
      return std::unexpected(std::move(reread.error()));
    return std::optional{(*reread)[next->ordinal_]};
  };

  // Depth: the parent's ancestors, plus the parent, plus the child, must stay within 8 levels below the root.
  statement depth;
  if (auto prepared = depth.prepare(connection, R"sql(
WITH RECURSIVE up(id, parent, depth) AS (
  SELECT id, parent_run_id, 0 FROM workflow_runs WHERE id = ?1
  UNION ALL
  SELECT r.id, r.parent_run_id, up.depth + 1 FROM workflow_runs AS r JOIN up ON r.id = up.parent
)
SELECT max(depth) FROM up
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, depth.get(), 1, parent_run_id, "bind child depth parent"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(depth.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "measure child depth"));
  if (static_cast<std::size_t>(sqlite3_column_int64(depth.get(), 0)) + 1U > maximum_depth)
    return settle_refused("depth_exceeded", "a child may sit at most 8 levels below its root");

  // The root's child ceiling counts every owned child started over the tree's life.
  statement budget;
  if (auto prepared = budget.prepare(connection, R"sql(
SELECT child_ceiling, children_started FROM run_resource_budgets WHERE run_id = ?1 AND legacy_unbounded = 0
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, budget.get(), 1, (**parent).root_run_id_, "bind child budget root"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto budget_step = sqlite3_step(budget.get());
  if (budget_step == SQLITE_ROW && sqlite3_column_type(budget.get(), 0) != SQLITE_NULL &&
      sqlite3_column_int64(budget.get(), 1) >= sqlite3_column_int64(budget.get(), 0))
    return settle_refused("resource_exhausted", "the run tree has started as many children as its child ceiling allows");
  if (budget_step != SQLITE_ROW && budget_step != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "read child budget"));
  sqlite3_reset(budget.get());

  // An item that names its grants holds only the parent's grants of those capabilities.
  std::optional<std::vector<capability_grant>> child_grants;
  statement                                    named;
  if (auto prepared = named.prepare(connection, R"sql(
SELECT names.value FROM workflow_child_items AS item, json_each(item.grant_names_json) AS names
WHERE item.parent_run_id = ?1 AND item.command_key = ?2 AND item.item_key = ?3
UNION ALL
SELECT NULL FROM workflow_child_items
WHERE parent_run_id = ?1 AND command_key = ?2 AND item_key = ?3 AND grant_names_json IS NOT NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array named_values{parent_run_id, command_key, std::string_view(next->item_key_)};
  for (int index = 0; auto value : named_values) {
    if (auto bound = bind_text(connection, named.get(), ++index, value, "bind child grant names"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  std::optional<std::vector<std::string>> names;
  while (true) {
    const auto step = sqlite3_step(named.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read child grant names"));
    if (!names)
      names.emplace();
    if (auto name = optional_text(named.get(), 0))
      names->push_back(std::move(*name));
  }
  if (names) {
    auto held = grants(parent_run_id);
    if (!held)
      return std::unexpected(std::move(held.error()));
    auto narrowed = narrow_grants(std::move(*held), *names);
    if (!narrowed) {
      auto json = not_granted(narrowed.error());
      if (auto refused = refuse_item(connection, parent_run_id, command_key, next->item_key_, json); !refused)
        return std::unexpected(std::move(refused.error()));
      if (auto committed = transaction.commit("commit refused child"); !committed)
        return std::unexpected(std::move(committed.error()));
      auto reread = read_items(connection, parent_run_id, command_key);
      if (!reread)
        return std::unexpected(std::move(reread.error()));
      return std::optional{(*reread)[next->ordinal_]};
    }
    child_grants = std::move(*narrowed);
  }

  // What the script gave, unless resolving the child filled it in.
  statement given;
  if (auto prepared = given.prepare(connection, R"sql(
SELECT coalesce(run_input_json, input_json) FROM workflow_child_items
WHERE parent_run_id = ?1 AND command_key = ?2 AND item_key = ?3
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (int index = 0; auto value : named_values) {
    if (auto bound = bind_text(connection, given.get(), ++index, value, "bind child input"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(given.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read child input"));
  auto child_input = optional_text(given.get(), 0);
  if (!child_input)
    return std::unexpected(error(error_code::invalid_data, "a child item has no input"));
  sqlite3_reset(given.get());

  auto created = create_run(new_workflow_run{
      .id_                    = std::string(child_run_id),
      .definition_id_         = *next->definition_id_,
      .parent_run_id_         = std::string(parent_run_id),
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::string(command_key),
      .input_json_            = std::move(*child_input),
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = (**parent).auto_resume_,
      .event_id_              = std::string(event_id),
      .correlation_id_        = (**parent).root_run_id_,
      .started_payload_json_  = std::format(R"json({{"command_key":{},"item_key":{},"parent_run_id":{},)json"
                                            R"json("schema_version":1}})json",
                                            json_string(command_key), json_string(next->item_key_), json_string(parent_run_id)),
      .created_at_            = now,
      .grants_                = std::move(child_grants),
  });
  if (!created)
    return std::unexpected(std::move(created.error()));

  statement owners;
  if (auto prepared = owners.prepare(connection, R"sql(
INSERT INTO run_owners (run_id, principal, lineage_kind, lineage_ref, created_at)
SELECT ?1, principal, lineage_kind, lineage_ref, ?3 FROM run_owners WHERE run_id = ?2 ORDER BY id
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, owners.get(), 1, child_run_id, "bind child owner run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, owners.get(), 2, (**parent).root_run_id_, "bind child owner root"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(owners.get(), 3, to_milliseconds(now)) != SQLITE_OK || sqlite3_step(owners.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "copy child owners"));

  statement started;
  if (auto prepared = started.prepare(connection, R"sql(
UPDATE workflow_child_items SET status = 'started', child_run_id = ?4
WHERE parent_run_id = ?1 AND command_key = ?2 AND item_key = ?3 AND status = 'waiting'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array values{parent_run_id, command_key, std::string_view(next->item_key_), child_run_id};
  for (int index = 0; auto value : values) {
    if (auto bound = bind_text(connection, started.get(), ++index, value, "bind started child item"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(started.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "child item changed while its run was started"));

  statement counted;
  if (auto prepared = counted.prepare(connection, R"sql(
UPDATE run_resource_budgets SET children_started = children_started + 1 WHERE run_id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, counted.get(), 1, (**parent).root_run_id_, "bind child count root"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(counted.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "count a started child"));

  if (auto committed = transaction.commit("commit child start"); !committed)
    return std::unexpected(std::move(committed.error()));
  _notify(child_run_id, 1U);
  auto reread = read_items(connection, parent_run_id, command_key);
  if (!reread)
    return std::unexpected(std::move(reread.error()));
  return std::optional{(*reread)[next->ordinal_]};
}

auto workflow_repository::resolve_child_group(std::string_view parent_run_id, std::string_view command_key,
                                              std::string_view event_id, timestamp now)
    -> std::expected<std::optional<child_group_resolution>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot resolve a child group in a closed database"));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin child group resolution"); !begun)
    return std::unexpected(std::move(begun.error()));
  const auto nothing = [&]() -> std::expected<std::optional<child_group_resolution>, error> {
    if (auto committed = transaction.commit("end child group resolution"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::optional<child_group_resolution>{};
  };

  auto parent = run(parent_run_id);
  if (!parent)
    return std::unexpected(std::move(parent.error()));
  if (!*parent || (**parent).status_ != run_status::waiting_children)
    return nothing();
  auto group = read_group(connection, parent_run_id, command_key);
  if (!group)
    return std::unexpected(std::move(group.error()));
  if (!*group || !(**group).open_)
    return nothing();
  auto items = read_items(connection, parent_run_id, command_key);
  if (!items)
    return std::unexpected(std::move(items.error()));

  const auto unsettled = std::ranges::any_of(*items, [](child_item const& item) {
    return item.status_ == child_item_status::waiting || item.status_ == child_item_status::started;
  });
  // Under fail_fast, the first settlement that isn't a completion resolves the group.
  std::optional<child_item> trigger;
  if ((**group).on_failure_ == child_failure_mode::fail_fast) {
    for (auto const& item : *items) {
      if (item.status_ == child_item_status::settled && item.terminal_status_ != "completed" &&
          (!trigger || *item.settle_ordinal_ < *trigger->settle_ordinal_))
        trigger = item;
    }
  }
  if (unsettled && !trigger)
    return nothing();

  std::uint64_t settled_through = 0;
  std::size_t   succeeded = 0, failed = 0, cancelled = 0, skipped = 0;
  for (auto const& item : *items) {
    if (item.status_ != child_item_status::settled) {
      ++skipped;
      continue;
    }
    settled_through = std::max(settled_through, *item.settle_ordinal_);
    if (item.terminal_status_ == "completed")
      ++succeeded;
    else if (item.terminal_status_ == "cancelled")
      ++cancelled;
    else
      ++failed;
  }
  std::vector<std::string> unsettled_children;
  if (trigger) {
    for (auto const& item : *items) {
      if (item.status_ == child_item_status::started)
        unsettled_children.push_back(*item.child_run_id_);
    }
    statement skip;
    if (auto prepared = skip.prepare(connection, R"sql(
UPDATE workflow_child_items SET status = 'skipped'
WHERE parent_run_id = ?1 AND command_key = ?2 AND status = 'waiting'
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, skip.get(), 1, parent_run_id, "bind skipped parent"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, skip.get(), 2, command_key, "bind skipped group"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(skip.get()) != SQLITE_DONE)
      return std::unexpected(sqlite_error(connection, "skip waiting child items"));
  }

  statement resolve;
  if (auto prepared = resolve.prepare(connection, R"sql(
UPDATE workflow_child_groups SET status = 'resolved', settled_through = ?3, triggered_by = ?4, resolved_at = ?5
WHERE parent_run_id = ?1 AND command_key = ?2 AND status = 'open'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, resolve.get(), 1, parent_run_id, "bind resolved parent"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, resolve.get(), 2, command_key, "bind resolved group"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound =
          bind_optional_text(connection, resolve.get(), 4,
                             trigger ? std::optional{trigger->item_key_} : std::optional<std::string>{}, "bind resolving item");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(resolve.get(), 3, static_cast<std::int64_t>(settled_through)) != SQLITE_OK ||
      sqlite3_bind_int64(resolve.get(), 5, to_milliseconds(now)) != SQLITE_OK || sqlite3_step(resolve.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "child group changed while it was resolved"));

  statement wake;
  if (auto prepared = wake.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = CASE WHEN control_intent = 'pause' THEN status ELSE 'runnable' END, updated_at = ?2
WHERE id = ?1 AND status = 'waiting_children' AND last_event_sequence = ?3
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, wake.get(), 1, parent_run_id, "bind woken parent"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(wake.get(), 2, to_milliseconds(now)) != SQLITE_OK ||
      sqlite3_bind_int64(wake.get(), 3, static_cast<std::int64_t>((**parent).last_event_sequence_)) != SQLITE_OK ||
      sqlite3_step(wake.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "parent run changed while its child group was resolved"));

  auto event = workflow_event{
      .id_                 = std::string(event_id),
      .run_id_             = std::string(parent_run_id),
      .sequence_           = (**parent).last_event_sequence_ + 1U,
      .event_type_         = "children.resolved",
      .command_key_        = std::string(command_key),
      .activity_id_        = std::nullopt,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = (**parent).root_run_id_,
      .payload_json_ = std::format(R"json({{"cancelled":{},"command_key":{},"failed":{},"schema_version":1,)json"
                                   R"json("settled_through":{},"skipped":{},"succeeded":{},"total":{},"triggered_by":{}}})json",
                                   cancelled, json_string(command_key), failed, settled_through, skipped, succeeded,
                                   items->size(), trigger ? json_string(trigger->item_key_) : std::string{"null"}),
      .created_at_   = now,
  };
  if (auto inserted = insert_event(connection, event); !inserted)
    return std::unexpected(std::move(inserted.error()));
  if (auto committed = transaction.commit("commit child group resolution"); !committed)
    return std::unexpected(std::move(committed.error()));
  _notify(parent_run_id, event.sequence_);

  auto resolved = read_group(connection, parent_run_id, command_key);
  auto woken    = run(parent_run_id);
  if (!resolved || !*resolved || !woken || !*woken)
    return std::unexpected(error(error_code::sqlite, "a resolved child group cannot be read back"));
  return std::optional{child_group_resolution{
      .group_              = std::move(**resolved),
      .parent_             = std::move(**woken),
      .unsettled_children_ = std::move(unsettled_children),
  }};
}

auto workflow_repository::settled_children(std::string_view parent_run_id, std::string_view command_key) const
    -> std::expected<std::vector<settled_child>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read settled children in a closed database"));
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT i.item_key, i.ordinal, i.settle_ordinal, i.terminal_status, i.child_run_id,
       CASE WHEN i.terminal_status = 'refused' THEN i.refusal_json
            WHEN i.terminal_status = 'completed' THEN r.result_json
            ELSE r.error_json END
FROM workflow_child_items AS i
JOIN workflow_child_groups AS g ON g.parent_run_id = i.parent_run_id AND g.command_key = i.command_key
LEFT JOIN workflow_runs AS r ON r.id = i.child_run_id
WHERE i.parent_run_id = ?1 AND i.command_key = ?2 AND g.status = 'resolved' AND i.status = 'settled'
  AND i.settle_ordinal <= g.settled_through
ORDER BY i.ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, parent_run_id, "bind settled children parent"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, command_key, "bind settled children group"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<settled_child> settled;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return settled;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read settled children"));
    auto key    = required_text(query.get(), 0, "workflow_child_items.item_key");
    auto status = required_text(query.get(), 3, "workflow_child_items.terminal_status");
    if (!key || !status)
      return std::unexpected(error(error_code::sqlite, "settled child item row is malformed"));
    settled.push_back(settled_child{
        .item_key_        = std::move(*key),
        .ordinal_         = static_cast<std::uint32_t>(sqlite3_column_int64(query.get(), 1)),
        .settle_ordinal_  = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 2)),
        .terminal_status_ = std::move(*status),
        .child_run_id_    = optional_text(query.get(), 4),
        .body_json_       = optional_text(query.get(), 5),
    });
  }
}

auto workflow_repository::start_detached(const start_detached_request& original) -> std::expected<workflow_run, error> {
  // A copy, so a start whose named grants the parent doesn't hold can be recorded as refused.
  auto request = original;
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot start a detached run in a closed database"));
  if (request.definition_id_.has_value() == request.refusal_json_.has_value() || request.command_key_.empty())
    return std::unexpected(
        error(error_code::invalid_data, "a detached start has a command key and is either resolved or refused"));
  auto expected_sequence = sqlite_integer(request.expected_sequence_, "expected workflow sequence");
  if (!expected_sequence)
    return std::unexpected(std::move(expected_sequence.error()));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin detached start"); !begun)
    return std::unexpected(std::move(begun.error()));

  auto parent = run(request.run_id_);
  if (!parent)
    return std::unexpected(std::move(parent.error()));
  if (!*parent || (**parent).status_ != run_status::running || (**parent).last_event_sequence_ != request.expected_sequence_ ||
      (**parent).control_intent_)
    return std::unexpected(error(error_code::conflict, "workflow run changed before its detached start was recorded"));

  // A detached run is a new root, and holds what the run that started it holds, or the part it names. A
  // name the parent doesn't hold refuses the start.
  std::vector<capability_grant> held;
  if (request.definition_id_) {
    auto inherited = grants(request.run_id_);
    if (!inherited)
      return std::unexpected(std::move(inherited.error()));
    held = std::move(*inherited);
    if (request.grant_names_) {
      auto narrowed = narrow_grants(std::move(held), *request.grant_names_);
      if (narrowed) {
        held = std::move(*narrowed);
      } else {
        request.definition_id_ = std::nullopt;
        request.refusal_json_  = not_granted(narrowed.error());
      }
    }
  }
  if (request.definition_id_) {
    auto root = run((**parent).root_run_id_);
    if (!root)
      return std::unexpected(std::move(root.error()));
    if (!*root)
      return std::unexpected(error(error_code::sqlite, "the parent's root run cannot be read"));
    auto created = create_run(new_workflow_run{
        .id_                    = request.child_run_id_,
        .definition_id_         = *request.definition_id_,
        .parent_run_id_         = std::nullopt,
        .root_run_id_           = std::nullopt,
        .continued_from_run_id_ = std::nullopt,
        .history_generation_    = 0,
        .parent_command_key_    = std::nullopt,
        .input_json_            = request.run_input_json_.value_or(request.input_json_),
        .policy_snapshot_json_  = (**root).policy_snapshot_json_,
        .budget_snapshot_json_  = (**root).budget_snapshot_json_,
        .auto_resume_           = (**parent).auto_resume_,
        .event_id_              = request.child_event_id_,
        .correlation_id_        = request.child_run_id_,
        .started_payload_json_ =
            std::format(R"json({{"schema_version":1,"started_by_command_key":{},"started_by_run_id":{}}})json",
                        json_string(request.command_key_), json_string(request.run_id_)),
        .created_at_ = request.created_at_,
        .grants_     = std::move(held),
    });
    if (!created)
      return std::unexpected(std::move(created.error()));
    // It is a new root, so nothing copies these by lineage: they go on to it with what the start gave.
    if (auto copied = copy_run_slots(connection, request.run_id_, request.child_run_id_); !copied)
      return std::unexpected(std::move(copied.error()));

    statement provenance;
    if (auto prepared = provenance.prepare(connection, R"sql(
UPDATE workflow_runs SET started_by_run_id = ?2, started_by_command_key = ?3 WHERE id = ?1
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    const std::array values{std::string_view(request.child_run_id_), std::string_view(request.run_id_),
                            std::string_view(request.command_key_)};
    for (int index = 0; auto value : values) {
      if (auto bound = bind_text(connection, provenance.get(), ++index, value, "bind detached provenance"); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(provenance.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
      return std::unexpected(constraint_error(connection, "record a detached run's provenance"));

    statement owners;
    if (auto prepared = owners.prepare(connection, R"sql(
INSERT INTO run_owners (run_id, principal, lineage_kind, lineage_ref, created_at)
SELECT ?1, principal, lineage_kind, lineage_ref, ?3 FROM run_owners WHERE run_id = ?2 ORDER BY id
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, owners.get(), 1, request.child_run_id_, "bind detached owner run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, owners.get(), 2, (**parent).root_run_id_, "bind detached owner root"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(owners.get(), 3, to_milliseconds(request.created_at_)) != SQLITE_OK ||
        sqlite3_step(owners.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(connection, "copy detached owners"));
  }

  statement wake;
  if (auto prepared = wake.prepare(connection, R"sql(
UPDATE workflow_runs SET status = 'runnable', replay_count = replay_count + 1, updated_at = ?2
WHERE id = ?1 AND status = 'running' AND last_event_sequence = ?3 AND control_intent IS NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, wake.get(), 1, request.run_id_, "bind detached parent"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(wake.get(), 2, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(wake.get(), 3, *expected_sequence) != SQLITE_OK || sqlite3_step(wake.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "make a parent runnable after a detached start"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "workflow run changed before its detached start was recorded"));

  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.run_id_,
      .sequence_           = request.expected_sequence_ + 1U,
      .event_type_         = "child.started",
      .command_key_        = request.command_key_,
      .activity_id_        = std::nullopt,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = (**parent).root_run_id_,
      .payload_json_       = std::format(
          R"json({{"command_key":{},"definition_id":{},"input_sha256":"{}","refusal":{},"run_id":{},)json"
          R"json("schema_version":1,"workflow":{}}})json",
          json_string(request.command_key_), request.definition_id_ ? json_string(*request.definition_id_) : std::string{"null"},
          crypto::sha256_hex(request.input_json_), request.refusal_json_.value_or("null"),
          request.definition_id_ ? json_string(request.child_run_id_) : std::string{"null"}, json_string(request.workflow_ref_)),
      .created_at_ = request.created_at_,
  };
  if (auto inserted = insert_event(connection, event); !inserted)
    return std::unexpected(std::move(inserted.error()));
  if (auto committed = transaction.commit("commit detached start"); !committed)
    return std::unexpected(std::move(committed.error()));
  _notify(request.run_id_, event.sequence_);
  if (request.definition_id_)
    _notify(request.child_run_id_, 1U);
  auto updated = run(request.run_id_);
  if (!updated)
    return std::unexpected(std::move(updated.error()));
  if (!*updated)
    return std::unexpected(error(error_code::sqlite, "a parent after a detached start cannot be read back"));
  return std::move(**updated);
}

auto workflow_repository::live_children(std::string_view run_id) const -> std::expected<std::size_t, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot count children in a closed database"));
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT count(*) FROM workflow_runs
WHERE parent_run_id = ?1 AND status NOT IN ('completed', 'failed', 'cancelled', 'nondeterministic')
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind live children parent"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "count live children"));
  return static_cast<std::size_t>(sqlite3_column_int64(query.get(), 0));
}

auto workflow_repository::close_run(const close_run_request& request) -> std::expected<workflow_run, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot close a run in a closed database"));
  if (request.completed_ != request.result_json_.has_value() || request.completed_ == request.error_json_.has_value())
    return std::unexpected(error(error_code::invalid_data, "a closing run carries a result or an error"));
  auto expected_sequence = sqlite_integer(request.expected_sequence_, "expected workflow sequence");
  if (!expected_sequence)
    return std::unexpected(std::move(expected_sequence.error()));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin run closing"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto current = run(request.run_id_);
  if (!current)
    return std::unexpected(std::move(current.error()));
  if (!*current)
    return std::unexpected(error(error_code::not_found, "a closing run doesn't exist"));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs SET status = 'waiting_children', updated_at = ?2
WHERE id = ?1 AND status = 'running' AND last_event_sequence = ?3 AND control_intent IS NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, request.run_id_, "bind closing run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 3, *expected_sequence) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "hold a closing run"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "workflow run changed before it could close"));
  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.run_id_,
      .sequence_           = request.expected_sequence_ + 1U,
      .event_type_         = "workflow.closing",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = (**current).root_run_id_,
      .payload_json_ =
          request.completed_
              ? std::format(R"json({{"outcome":"completed","result":{},"schema_version":1}})json", *request.result_json_)
              : std::format(R"json({{"error":{},"outcome":"failed","schema_version":1}})json", *request.error_json_),
      .created_at_ = request.created_at_,
  };
  if (auto inserted = insert_event(connection, event); !inserted)
    return std::unexpected(std::move(inserted.error()));
  if (auto committed = transaction.commit("commit run closing"); !committed)
    return std::unexpected(std::move(committed.error()));
  _notify(request.run_id_, event.sequence_);
  auto updated = run(request.run_id_);
  if (!updated || !*updated)
    return std::unexpected(error(error_code::sqlite, "a closing run cannot be read back"));
  return std::move(**updated);
}

auto workflow_repository::closing_runs() const -> std::expected<std::vector<std::string>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot list closing runs in a closed database"));
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT r.id FROM workflow_runs AS r
WHERE r.status = 'waiting_children'
  AND EXISTS (SELECT 1 FROM workflow_events AS e WHERE e.run_id = r.id AND e.event_type = 'workflow.closing')
ORDER BY r.updated_at, r.id
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  std::vector<std::string> runs;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return runs;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "list closing runs"));
    auto id = required_text(query.get(), 0, "workflow_runs.id");
    if (!id)
      return std::unexpected(std::move(id.error()));
    runs.push_back(std::move(*id));
  }
}

auto workflow_repository::finish_closing(std::string_view run_id, std::string_view event_id, timestamp now)
    -> std::expected<std::optional<workflow_run>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot finish a closing run in a closed database"));
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin closing finish"); !begun)
    return std::unexpected(std::move(begun.error()));
  const auto nothing = [&]() -> std::expected<std::optional<workflow_run>, error> {
    if (auto committed = transaction.commit("end closing finish"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::optional<workflow_run>{};
  };
  auto current = run(run_id);
  if (!current)
    return std::unexpected(std::move(current.error()));
  if (!*current || (**current).status_ != run_status::waiting_children)
    return nothing();
  auto live = live_children(run_id);
  if (!live)
    return std::unexpected(std::move(live.error()));
  if (*live != 0U)
    return nothing();
  statement closing;
  if (auto prepared = closing.prepare(connection, R"sql(
SELECT json_extract(payload_json, '$.outcome'), json(json_extract(payload_json, '$.result')),
       json(json_extract(payload_json, '$.error'))
FROM workflow_events WHERE run_id = ?1 AND event_type = 'workflow.closing'
ORDER BY sequence DESC LIMIT 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, closing.get(), 1, run_id, "bind closing outcome run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(closing.get()) != SQLITE_ROW)
    return nothing();
  const auto completed = optional_text(closing.get(), 0) == std::optional<std::string>{"completed"};
  auto       result    = optional_text(closing.get(), 1);
  auto       failure   = optional_text(closing.get(), 2);
  sqlite3_reset(closing.get());
  // transition_run opens its own transaction, fenced on the status and sequence read here. No owned child can become
  // live in between: a closing run has no open group, and a detached start is not owned.
  if (auto committed = transaction.commit("end closing read"); !committed)
    return std::unexpected(std::move(committed.error()));
  auto ended = transition_run(run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = run_status::waiting_children,
      .expected_sequence_  = (**current).last_event_sequence_,
      .target_status_      = completed ? run_status::completed : run_status::failed,
      .result_json_        = completed ? std::move(result) : std::nullopt,
      .error_json_         = completed ? std::nullopt : std::move(failure),
      .event_id_           = std::string(event_id),
      .event_type_         = completed ? "workflow.completed" : "workflow.failed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = (**current).root_run_id_,
      .payload_json_       = R"json({"reason":"owned_children_ended","schema_version":1})json",
      .created_at_         = now,
  });
  if (!ended)
    return std::unexpected(std::move(ended.error()));
  return std::optional{std::move(*ended)};
}

auto workflow_repository::children_to_cancel() const -> std::expected<std::vector<child_to_cancel>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot list children to cancel in a closed database"));
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT c.id, c.last_event_sequence,
       (SELECT o.principal FROM run_owners AS o WHERE o.run_id = c.id ORDER BY o.id LIMIT 1),
       (SELECT o.lineage_ref FROM run_owners AS o WHERE o.run_id = c.id ORDER BY o.id LIMIT 1)
FROM workflow_runs AS c
JOIN workflow_runs AS p ON p.id = c.parent_run_id
WHERE c.status NOT IN ('completed', 'failed', 'cancelled', 'nondeterministic')
  AND c.control_intent IS NOT 'cancel'
  AND (
    EXISTS (
      SELECT 1 FROM workflow_child_items AS i
      JOIN workflow_child_groups AS g ON g.parent_run_id = i.parent_run_id AND g.command_key = i.command_key
      WHERE i.child_run_id = c.id AND i.status = 'started' AND g.status = 'resolved' AND g.on_failure = 'fail_fast'
    )
    OR (p.status = 'waiting_children'
        AND EXISTS (SELECT 1 FROM workflow_events AS e WHERE e.run_id = p.id AND e.event_type = 'workflow.closing'))
  )
ORDER BY c.created_at, c.id
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  std::vector<child_to_cancel> children;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return children;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "list children to cancel"));
    auto id = required_text(query.get(), 0, "workflow_runs.id");
    if (!id)
      return std::unexpected(std::move(id.error()));
    children.push_back(child_to_cancel{
        .run_id_              = std::move(*id),
        .last_event_sequence_ = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 1)),
        .principal_           = optional_text(query.get(), 2),
        .lineage_ref_         = optional_text(query.get(), 3),
    });
  }
}

auto workflow_repository::run_principals(std::string_view run_id) const -> std::expected<std::vector<std::string>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read run owners in a closed database"));
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT principal FROM run_owners WHERE run_id = ?1 GROUP BY principal ORDER BY min(id)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind run owner run"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<std::string> principals;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return principals;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read run owners"));
    auto principal = required_text(query.get(), 0, "run_owners.principal");
    if (!principal)
      return std::unexpected(std::move(principal.error()));
    principals.push_back(std::move(*principal));
  }
}

} // namespace centurion::engine::store
