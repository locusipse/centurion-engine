// Owned child workflow groups in the store (ADR-0015): requesting a group, starting its children within its
// concurrency, settling each item in its child's terminal transaction, and resolving the group.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.store;
import std;

#include "store_testing.hpp"

namespace {

namespace st = centurion::engine::store;

constexpr auto child_time(std::int64_t offset = 0) -> st::timestamp {
  return st::timestamp(std::chrono::milliseconds(1'792'000'000'000 + offset));
}

auto uuid(std::uint64_t value) -> std::string {
  return std::format("019f0000-0000-7000-8000-{:012x}", value);
}

auto sql(st::database& connection, std::string const& statement) -> void {
  char*      message{};
  const auto result = sqlite3_exec(connection.native_handle(), statement.c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? std::string{} : std::string{message}));
  sqlite3_free(message);
  REQUIRE(result == SQLITE_OK);
}

auto scalar(st::database& connection, std::string const& statement) -> std::string {
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(connection.native_handle(), statement.c_str(), -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  auto const* text  = reinterpret_cast<char const*>(sqlite3_column_text(query, 0));
  auto        value = text == nullptr ? std::string{"null"} : std::string{text};
  sqlite3_finalize(query);
  return value;
}

/// A database, a definition, and a root run moved to `running`, owned by one principal.
struct fixture {
  st::testing::memory_database workspace_{"children"};
  st::database                 connection_ = [this] {
    auto opened = st::database::open(st::options{.path_ = workspace_.database_path()});
    REQUIRE(opened.has_value());
    REQUIRE(st::migrate(*opened).has_value());
    return std::move(*opened);
  }();
  st::workflow_repository workflows_{connection_};
  std::uint64_t           next_id_{0x100};
  std::string             definition_id_ = uuid(1);
  std::string             root_id_       = uuid(2);

  fixture() {
    REQUIRE(workflows_
                .insert_definition(st::workflow_definition{
                    .id_                    = definition_id_,
                    .name_                  = "children-tests",
                    .version_               = 1,
                    .source_                = "return 1\n",
                    .source_sha256_         = std::string(64, 'c'),
                    .lua_version_           = "5.5",
                    .engine_version_        = "1",
                    .capabilities_json_     = "{}",
                    .default_policy_json_   = "{}",
                    .origin_                = st::workflow_origin::builtin,
                    .created_by_session_id_ = std::nullopt,
                    .created_at_            = child_time(),
                })
                .has_value());
    create(root_id_, std::nullopt, std::nullopt);
    sql(connection_, std::format("insert into run_owners (run_id, principal, lineage_kind, created_at) "
                                 "values ('{}', 'ada', 'bundle', 1)",
                                 root_id_));
    move(root_id_, st::run_status::runnable);
    move(root_id_, st::run_status::running);
  }

  auto id() -> std::string {
    return uuid(next_id_++);
  }

  auto create(std::string const& run_id, std::optional<std::string> parent, std::optional<std::string> key) -> void {
    auto created = workflows_.create_run(st::new_workflow_run{
        .id_                    = run_id,
        .definition_id_         = definition_id_,
        .parent_run_id_         = std::move(parent),
        .root_run_id_           = std::nullopt,
        .continued_from_run_id_ = std::nullopt,
        .history_generation_    = 0,
        .parent_command_key_    = std::move(key),
        .input_json_            = "{}",
        .policy_snapshot_json_  = "{}",
        .budget_snapshot_json_  = "{}",
        .auto_resume_           = true,
        .event_id_              = id(),
        .correlation_id_        = run_id,
        .started_payload_json_  = "{}",
        .created_at_            = child_time(1),
    });
    INFO((created.has_value() ? std::string_view{} : created.error().message()));
    REQUIRE(created.has_value());
  }

  auto read(std::string const& run_id) -> st::workflow_run {
    auto found = workflows_.run(run_id);
    REQUIRE(found.has_value());
    REQUIRE(found->has_value());
    return **found;
  }

  auto move(std::string const& run_id, st::run_status target) -> st::workflow_run {
    auto current = read(run_id);
    auto moved   = workflows_.transition_run(st::run_transition{
        .run_id_             = run_id,
        .expected_status_    = current.status_,
        .expected_sequence_  = current.last_event_sequence_,
        .target_status_      = target,
        .result_json_        = target == st::run_status::completed ? std::optional<std::string>{"{}"} : std::nullopt,
        .error_json_         = target == st::run_status::failed ? std::optional<std::string>{R"({"code":"boom"})"} : std::nullopt,
        .event_id_           = id(),
        .event_type_         = "workflow.status_changed",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run_id,
        .payload_json_       = "{}",
        .created_at_         = child_time(2),
    });
    INFO((moved.has_value() ? std::string_view{} : moved.error().message()));
    REQUIRE(moved.has_value());
    return *moved;
  }

  /// Runs a started child to @p end: pending, runnable, running, then @p end.
  auto finish(std::string const& child_id, st::run_status end) -> void {
    move(child_id, st::run_status::runnable);
    move(child_id, st::run_status::running);
    move(child_id, end);
  }

  auto items(std::size_t count, std::string const& prefix = "g") -> std::vector<st::child_item_request> {
    std::vector<st::child_item_request> items;
    for (std::size_t index = 0; index < count; ++index) {
      items.push_back(st::child_item_request{
          .item_key_      = std::format("{}-{:02}", prefix, index + 1),
          .workflow_ref_  = "media.gallery_ingestion",
          .definition_id_ = definition_id_,
          .input_json_    = std::format(R"({{"gallery":{}}})", index + 1),
          .refusal_json_  = std::nullopt,
      });
    }
    return items;
  }

  auto request(std::vector<st::child_item_request> items, st::child_failure_mode mode, std::uint32_t concurrency,
               std::string const& key = "ingest") -> std::expected<st::workflow_run, st::error> {
    auto parent = read(root_id_);
    return workflows_.request_children(st::request_children_request{
        .run_id_            = root_id_,
        .expected_sequence_ = parent.last_event_sequence_,
        .command_key_       = key,
        .on_failure_        = mode,
        .concurrency_       = concurrency,
        .items_             = std::move(items),
        .event_id_          = id(),
        .correlation_id_    = root_id_,
        .created_at_        = child_time(3),
    });
  }

  auto start(std::string const& key = "ingest") -> std::optional<st::child_item> {
    auto started = workflows_.start_next_child(root_id_, key, id(), id(), child_time(4));
    INFO((started.has_value() ? std::string_view{} : started.error().message()));
    REQUIRE(started.has_value());
    return *started;
  }

  auto resolve(std::string const& key = "ingest") -> std::optional<st::child_group_resolution> {
    auto resolved = workflows_.resolve_child_group(root_id_, key, id(), child_time(5));
    INFO((resolved.has_value() ? std::string_view{} : resolved.error().message()));
    REQUIRE(resolved.has_value());
    return *resolved;
  }

  auto last_event() -> st::workflow_event {
    auto history = workflows_.events(root_id_);
    REQUIRE(history.has_value());
    REQUIRE_FALSE(history->empty());
    return history->back();
  }
};

} // namespace

TEST_CASE("a running run waits on a child group, recorded with its items and one event (ADR-0015)", "[store][children]") {
  fixture at;
  auto    items           = at.items(3);
  items[1].definition_id_ = std::nullopt;
  items[1].refusal_json_  = R"({"code":"not_found","message":"no bundle media.gallery_ingestion"})";
  const auto digest       = st::child_group_digest(items);

  auto waiting = at.request(items, st::child_failure_mode::collect_all, 2);
  INFO((waiting.has_value() ? std::string_view{} : waiting.error().message()));
  REQUIRE(waiting.has_value());
  CHECK(waiting->status_ == st::run_status::waiting_children);

  auto group = at.workflows_.child_group(at.root_id_, "ingest");
  REQUIRE(group.has_value());
  REQUIRE(group->has_value());
  CHECK((**group).open_);
  CHECK((**group).item_count_ == 3U);
  CHECK((**group).concurrency_ == 2U);
  CHECK((**group).group_digest_ == digest);

  auto stored = at.workflows_.child_items(at.root_id_, "ingest");
  REQUIRE(stored.has_value());
  REQUIRE(stored->size() == 3U);
  CHECK((*stored)[0].status_ == st::child_item_status::waiting);
  // A refusal at resolution is the item's outcome at once, the group's first settlement.
  CHECK((*stored)[1].status_ == st::child_item_status::settled);
  CHECK((*stored)[1].terminal_status_ == std::optional<std::string>{"refused"});
  CHECK((*stored)[1].settle_ordinal_ == std::optional<std::uint64_t>{1});

  auto event = at.last_event();
  CHECK(event.event_type_ == "children.requested");
  CHECK(event.command_key_ == std::optional<std::string>{"ingest"});
  CHECK(event.payload_json_.contains(digest));

  // The fence: an evaluation that read an older sequence records nothing.
  auto again = at.workflows_.request_children(st::request_children_request{
      .run_id_            = at.root_id_,
      .expected_sequence_ = 1,
      .command_key_       = "other",
      .on_failure_        = st::child_failure_mode::collect_all,
      .concurrency_       = 1,
      .items_             = at.items(1),
      .event_id_          = at.id(),
      .correlation_id_    = at.root_id_,
      .created_at_        = st::timestamp{},
  });
  REQUIRE_FALSE(again.has_value());
  CHECK(again.error().code() == st::error_code::conflict);
}

TEST_CASE("children start in order within the group's concurrency, as owned runs in the parent's tree (ADR-0015)",
          "[store][children]") {
  fixture at;
  REQUIRE(at.request(at.items(3), st::child_failure_mode::collect_all, 2).has_value());

  auto first  = at.start();
  auto second = at.start();
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(first->item_key_ == "g-01");
  CHECK(second->item_key_ == "g-02");
  CHECK_FALSE(at.start().has_value()); // two live: the concurrency is full

  auto child = at.read(*first->child_run_id_);
  CHECK(child.parent_run_id_ == std::optional{at.root_id_});
  CHECK(child.root_run_id_ == at.root_id_);
  CHECK(child.parent_command_key_ == std::optional<std::string>{"ingest"});
  CHECK(child.input_json_ == R"({"gallery":1})");
  CHECK(child.status_ == st::run_status::pending);
  CHECK(scalar(at.connection_, std::format("select principal from run_owners where run_id = '{}'", child.id_)) == "ada");

  at.finish(*first->child_run_id_, st::run_status::completed);
  auto third = at.start();
  REQUIRE(third.has_value());
  CHECK(third->item_key_ == "g-03");
}

TEST_CASE("a child's terminal transition settles its item, and the group resolves once every item settled (ADR-0015)",
          "[store][children]") {
  fixture at;
  REQUIRE(at.request(at.items(2), st::child_failure_mode::collect_all, 2).has_value());
  auto first  = at.start();
  auto second = at.start();
  REQUIRE((first && second));

  at.finish(*second->child_run_id_, st::run_status::failed);
  auto items = at.workflows_.child_items(at.root_id_, "ingest");
  REQUIRE(items.has_value());
  CHECK((*items)[1].status_ == st::child_item_status::settled);
  CHECK((*items)[1].terminal_status_ == std::optional<std::string>{"failed"});
  CHECK((*items)[1].settle_ordinal_ == std::optional<std::uint64_t>{1});
  CHECK_FALSE(at.resolve().has_value()); // collect_all waits for g-01

  at.finish(*first->child_run_id_, st::run_status::completed);
  auto resolved = at.resolve();
  REQUIRE(resolved.has_value());
  CHECK_FALSE(resolved->group_.open_);
  CHECK(resolved->group_.settled_through_ == std::optional<std::uint64_t>{2});
  CHECK_FALSE(resolved->group_.triggered_by_.has_value());
  CHECK(resolved->unsettled_children_.empty());
  CHECK(resolved->parent_.status_ == st::run_status::runnable);
  auto event = at.last_event();
  CHECK(event.event_type_ == "children.resolved");
  CHECK(event.payload_json_.contains(R"("succeeded":1)"));
  CHECK(event.payload_json_.contains(R"("failed":1)"));
  CHECK(event.payload_json_.contains(R"("settled_through":2)"));
  CHECK_FALSE(at.resolve().has_value()); // once
}

TEST_CASE("a fail_fast group resolves at its first failure, skips what hasn't started, and names what to cancel (ADR-0015)",
          "[store][children]") {
  fixture at;
  REQUIRE(at.request(at.items(4), st::child_failure_mode::fail_fast, 2).has_value());
  auto first  = at.start();
  auto second = at.start();
  REQUIRE((first && second));

  at.finish(*first->child_run_id_, st::run_status::failed);
  auto resolved = at.resolve();
  REQUIRE(resolved.has_value());
  CHECK(resolved->group_.triggered_by_ == std::optional<std::string>{"g-01"});
  CHECK(resolved->group_.settled_through_ == std::optional<std::uint64_t>{1});
  CHECK(resolved->unsettled_children_ == std::vector<std::string>{*second->child_run_id_});
  auto items = at.workflows_.child_items(at.root_id_, "ingest");
  REQUIRE(items.has_value());
  CHECK((*items)[2].status_ == st::child_item_status::skipped);
  CHECK((*items)[3].status_ == st::child_item_status::skipped);

  // The cancellation the resolution asks for settles g-02 after the outcome: its ordinal is past settled_through.
  at.move(*second->child_run_id_, st::run_status::runnable);
  sql(at.connection_, std::format("update workflow_runs set status = 'cancelled', control_intent = 'cancel', "
                                  "control_origin_run_id = '{0}', control_requested_at = 9 where id = '{1}'",
                                  at.root_id_, *second->child_run_id_));
  items = at.workflows_.child_items(at.root_id_, "ingest");
  REQUIRE(items.has_value());
  CHECK((*items)[1].terminal_status_ == std::optional<std::string>{"cancelled"});
  CHECK((*items)[1].settle_ordinal_ == std::optional<std::uint64_t>{2});
}

TEST_CASE("a new root's bounded budget carries the default child ceiling of 64 (ADR-0015)", "[store][children]") {
  fixture    at;
  auto const budget = [&](std::string_view column) {
    return scalar(at.connection_, std::format("select {} from run_resource_budgets where run_id = '{}'", column, at.root_id_));
  };
  CHECK(budget("legacy_unbounded") == "0");
  CHECK(budget("child_ceiling") == "64");
  CHECK(budget("children_started") == "0");
}

TEST_CASE("past the root's child ceiling, or 8 levels deep, an item is refused instead of started (ADR-0015)",
          "[store][children]") {
  SECTION("child ceiling") {
    fixture at;
    sql(at.connection_,
        std::format("update run_resource_budgets set legacy_unbounded = 0, child_ceiling = 1 where run_id = '{}'", at.root_id_));
    REQUIRE(at.request(at.items(2), st::child_failure_mode::collect_all, 2).has_value());
    auto first  = at.start();
    auto second = at.start();
    REQUIRE((first && second));
    CHECK(first->status_ == st::child_item_status::started);
    CHECK(second->status_ == st::child_item_status::settled);
    CHECK(second->terminal_status_ == std::optional<std::string>{"refused"});
    REQUIRE(second->refusal_json_.has_value());
    CHECK(second->refusal_json_->contains("resource_exhausted"));
  }
  SECTION("depth") {
    fixture at;
    // Eight runs below the root already: a child of the deepest would sit nine levels down.
    auto parent = at.root_id_;
    for (int level = 1; level <= 8; ++level) {
      auto below = at.id();
      at.create(below, parent, std::format("level-{}", level));
      parent = below;
    }
    at.move(parent, st::run_status::runnable);
    at.move(parent, st::run_status::running);
    auto deepest = at.read(parent);
    auto waiting = at.workflows_.request_children(st::request_children_request{
        .run_id_            = parent,
        .expected_sequence_ = deepest.last_event_sequence_,
        .command_key_       = "deeper",
        .on_failure_        = st::child_failure_mode::collect_all,
        .concurrency_       = 1,
        .items_             = at.items(1),
        .event_id_          = at.id(),
        .correlation_id_    = at.root_id_,
        .created_at_        = child_time(3),
    });
    REQUIRE(waiting.has_value());
    auto refused = at.workflows_.start_next_child(parent, "deeper", at.id(), at.id(), child_time(4));
    REQUIRE(refused.has_value());
    REQUIRE(refused->has_value());
    CHECK((**refused).terminal_status_ == std::optional<std::string>{"refused"});
    CHECK((**refused).refusal_json_->contains("depth_exceeded"));
  }
}

TEST_CASE("a parent that ends skips its group's items that haven't started (ADR-0015)", "[store][children]") {
  fixture at;
  REQUIRE(at.request(at.items(3), st::child_failure_mode::collect_all, 1).has_value());
  REQUIRE(at.start().has_value());
  sql(at.connection_, std::format("update workflow_runs set status = 'cancelled', control_intent = 'cancel', "
                                  "control_origin_run_id = id, control_requested_at = 9 where id = '{}'",
                                  at.root_id_));
  auto items = at.workflows_.child_items(at.root_id_, "ingest");
  REQUIRE(items.has_value());
  CHECK((*items)[0].status_ == st::child_item_status::started);
  CHECK((*items)[1].status_ == st::child_item_status::skipped);
  CHECK((*items)[2].status_ == st::child_item_status::skipped);
  CHECK_FALSE(at.start().has_value());
}
