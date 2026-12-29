// Tests for the engine schema (migrations/0001_engine_core): it applies and
// reverts through _engine_migrations, owns exactly the engine tables, refers
// to no consumer table, and enforces its invariants.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import std;
import centurion.engine.store;

namespace store  = centurion::engine::store;
namespace sqlite = centurion::engine::store::sqlite;

namespace {

auto open_memory() -> store::database {
  auto connection = store::database::open(store::options{.path_ = ":memory:"});
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto migrated() -> store::database {
  auto connection = open_memory();
  auto applied    = store::migrate(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  return connection;
}

auto rows(sqlite3* connection, std::string_view sql) -> std::vector<std::string> {
  sqlite::statement query;
  REQUIRE(query.prepare(connection, sql).has_value());
  std::vector<std::string> result;
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    auto const* value = sqlite3_column_text(query.get(), 0);
    result.emplace_back(value == nullptr ? "" : reinterpret_cast<char const*>(value));
  }
  return result;
}

auto run(sqlite3* connection, std::string_view sql) -> std::expected<void, store::error> {
  return sqlite::execute_sql(connection, sql, "test statement");
}

auto failure(sqlite3* connection, std::string_view sql) -> std::string {
  auto result = run(connection, sql);
  REQUIRE_FALSE(result.has_value());
  return std::string{result.error().message()};
}

std::set<std::string> const engine_tables{
    "activities",
    "activity_attempt_resource_reservations",
    "activity_attempts",
    "activity_contracts",
    "activity_effect_records",
    "bundle_run_admissions",
    "durable_timers",
    "engine_requests",
    "interactions",
    "lua_module_sources",
    "run_control_outcomes",
    "run_capability_grants",
    "run_effect_settings",
    "capability_calls",
    "activity_lua_sources",
    "activity_lua_modules",
    "activity_park_deadlines",
    "run_owners",
    "run_resource_budgets",
    "resource_pools",
    "workflow_bundle_manifests",
    "workflow_runs_before_manifests",
    "workflow_run_holds",
    "workflow_run_slots",
    "pool_requests",
    "pool_request_slots",
    "pool_workers",
    "workflow_bundle_pools",
    "workflow_child_groups",
    "workflow_child_items",
    "workflow_bundle_grants",
    "workflow_bundle_lifecycle",
    "workflow_bundles",
    "workflow_definition_modules",
    "workflow_definitions",
    "workflow_events",
    "workflow_runs",
    "workflow_signal_waits",
    "workflow_signals",
};

constexpr std::string_view definition_id = "01a2283b-86b0-7000-8000-000000000001";
constexpr std::string_view run_id        = "01a2283b-86b0-7000-8000-000000000002";

// A definition and a run, enough for the ownership tests.
auto seed_run(sqlite3* connection) -> void {
  auto seeded = run(connection, std::format(R"sql(
insert into workflow_definitions (id, name, version, source, source_sha256, lua_version, engine_version, origin, created_at)
values ('{0}', 'sample', 1, 'return 1', '{2}', '5.5', 'lua-5.5-v4', 'generated', 1);
insert into workflow_runs (id, definition_id, root_run_id, status, input_json, policy_snapshot_json, budget_snapshot_json,
  auto_resume, created_at, updated_at)
values ('{1}', '{0}', '{1}', 'pending', '{{}}', '{{}}', '{{}}', 0, 1, 1);
)sql",
                                            definition_id, run_id, std::string(64, 'a')));
  INFO((seeded.has_value() ? std::string_view{} : seeded.error().message()));
  REQUIRE(seeded.has_value());
}

} // namespace

TEST_CASE("the engine schema applies once and is recorded in _engine_migrations", "[store][schema]") {
  auto connection = open_memory();
  CHECK(store::migrate(connection).value() == 16U);
  CHECK(store::migrate(connection).value() == 0U);
  auto* raw = connection.native_handle();
  CHECK(rows(raw, "select version from _engine_migrations order by version") ==
        std::vector<std::string>{"1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15", "16"});
  CHECK(rows(raw, "select count(*) from sqlite_master where name = '_sqlx_migrations'") == std::vector<std::string>{"0"});

  auto const migrations = store::engine_migrations();
  REQUIRE(migrations.has_value());
  CHECK(migrations->table() == store::migrations_table);
  auto status = migrations->status(connection);
  REQUIRE(status.has_value());
  REQUIRE(status->size() == 16U);
  CHECK(status->front().description_ == "engine core");
  CHECK((*status)[1].description_ == "evaluation leases");
  CHECK((*status)[2].description_ == "child workflows");
  CHECK((*status)[3].description_ == "activity timeouts");
  CHECK((*status)[4].description_ == "durable timers");
  CHECK((*status)[5].description_ == "signals");
  CHECK((*status)[6].description_ == "resource reservation overruns");
  CHECK((*status)[7].description_ == "capability grants");
  CHECK((*status)[8].description_ == "lua modules");
  CHECK((*status)[9].description_ == "effect log");
  CHECK((*status)[10].description_ == "lua activities");
  CHECK((*status)[11].description_ == "child grants");
  CHECK((*status)[12].description_ == "pools");
  CHECK((*status)[13].description_ == "bundle manifests");
  CHECK((*status)[14].description_ == "held starts");
  CHECK(status->back().description_ == "run slots");
  CHECK(std::ranges::all_of(*status, [](auto const& entry) { return entry.applied_; }));
}

TEST_CASE("the engine schema owns exactly the engine tables", "[store][schema]") {
  auto connection = migrated();
  auto tables =
      rows(connection.native_handle(), "select name from sqlite_master where type = 'table' and name not like 'sqlite_%' "
                                       "and name <> '_engine_migrations' order by name");
  CHECK(std::set<std::string>(tables.begin(), tables.end()) == engine_tables);
}

TEST_CASE("no engine table or trigger refers to a consumer table", "[store][schema]") {
  auto  connection = migrated();
  auto* raw        = connection.native_handle();
  for (auto const& table : engine_tables) {
    for (auto const& parent : rows(raw, std::format("select \"table\" from pragma_foreign_key_list('{}')", table))) {
      INFO(table << " -> " << parent);
      CHECK(engine_tables.contains(parent));
    }
  }
  for (auto const& sql : rows(raw, "select sql from sqlite_master where sql is not null")) {
    for (auto const* consumer : {"rpc_requests", "console_", "agent_sessions", "agent_turns", "tool_calls", "artifacts"}) {
      INFO(sql);
      CHECK(sql.find(consumer) == std::string::npos);
    }
  }
}

TEST_CASE("reverting the engine schema removes every engine table", "[store][schema]") {
  auto connection = migrated();
  auto migrations = store::engine_migrations();
  REQUIRE(migrations.has_value());
  // 0016 first: no run holds code for a slot.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{16});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name like '%run_slot%'") ==
        std::vector<std::string>{"0"});
  // Then 0015: no start is held.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{15});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name like '%run_hold%' "
                                         "or name like '%held_start%'") == std::vector<std::string>{"0"});
  // Then 0014: bundles are held to no manifest.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{14});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name like '%manifest%'") ==
        std::vector<std::string>{"0"});
  CHECK(rows(connection.native_handle(), "select count(*) from pragma_table_info('workflow_child_items') "
                                         "where name = 'run_input_json'") == std::vector<std::string>{"0"});
  // Then 0013: the pools go.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{13});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name like '%pool%'") ==
        std::vector<std::string>{"0"});
  // Then 0012: child items no longer name their grants.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{12});
  CHECK(rows(connection.native_handle(), "select count(*) from pragma_table_info('workflow_child_items') "
                                         "where name = 'grant_names_json'") == std::vector<std::string>{"0"});
  // Then 0011: the pinned Lua activity code and the park deadlines go.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{11});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name in ('activity_lua_sources', "
                                         "'activity_lua_modules', 'activity_park_deadlines')") == std::vector<std::string>{"0"});
  // Then 0010: the effect log goes.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{10});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name in ('capability_calls', "
                                         "'run_effect_settings')") == std::vector<std::string>{"0"});
  // Then 0009: the module tables go.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{9});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name in ('lua_module_sources', "
                                         "'workflow_definition_modules')") == std::vector<std::string>{"0"});
  // Then 0008: the grant tables go.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{8});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name in ('run_capability_grants', "
                                         "'workflow_bundle_grants')") == std::vector<std::string>{"0"});
  // 0007 next: the overrun marker goes.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{7});
  CHECK(rows(connection.native_handle(), "select count(*) from pragma_table_info('activity_attempt_resource_reservations') "
                                         "where name = 'overran'") == std::vector<std::string>{"0"});
  // 0006 next: the inbox, the waits and `waiting_signal` go.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{6});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name like 'workflow_signal%'") ==
        std::vector<std::string>{"0"});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where sql like '%waiting_signal%'") ==
        std::vector<std::string>{"0"});
  // 0005 next: sleep timers and `waiting_timer` go, and a timer is again only an activity's retry.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{5});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where sql like '%waiting_timer%'") ==
        std::vector<std::string>{"0"});
  CHECK(rows(connection.native_handle(), "select count(*) from pragma_table_info('durable_timers') "
                                         "where name in ('run_id', 'command_key')") == std::vector<std::string>{"0"});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name like 'durable_timers_sleep_%'") ==
        std::vector<std::string>{"0"});
  // 0004 next: the timeout index goes.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{4});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name = 'activities_timeout_idx'") ==
        std::vector<std::string>{"0"});
  // 0003 next: the child tables, the detached-start columns and `waiting_children` go.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{3});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name like 'workflow_child%'") ==
        std::vector<std::string>{"0"});
  CHECK(rows(connection.native_handle(), "select count(*) from pragma_table_info('workflow_runs') "
                                         "where name like 'started_by_%'") == std::vector<std::string>{"0"});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where sql like '%waiting_children%'") ==
        std::vector<std::string>{"0"});
  // 0002 next: its columns, trigger and index go, and the core tables stay.
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{2});
  CHECK(rows(connection.native_handle(), "select count(*) from pragma_table_info('workflow_runs') "
                                         "where name like 'evaluation_%'") == std::vector<std::string>{"0"});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where name like '%evaluation_lease%'") ==
        std::vector<std::string>{"0"});
  CHECK(migrations->revert(connection).value() == std::optional<std::int64_t>{1});
  CHECK(rows(connection.native_handle(), "select count(*) from sqlite_master where type = 'table' and name not like 'sqlite_%' "
                                         "and name <> '_engine_migrations'") == std::vector<std::string>{"0"});
}

TEST_CASE("the engine schema coexists with a consumer's series and foreign keys", "[store][schema]") {
  auto             connection = migrated();
  std::array const consumer_files{
      sqlite::migration_file{.name_ = "0001_consumer_links.up.sql",
                             .sql_  = "create table consumer_links (id integer primary key, "
                                      "run_id text references workflow_runs (id) on delete restrict);"},
      sqlite::migration_file{.name_ = "0001_consumer_links.down.sql", .sql_ = "drop table consumer_links;"},
  };
  auto consumer = store::migrator::from_files(consumer_files, "consumer", "_consumer_migrations");
  REQUIRE(consumer.has_value());
  CHECK(consumer->run(connection).value() == 1U);
  CHECK(store::migrate(connection).value() == 0U);
}

TEST_CASE("engine_requests keeps the three-state outcome shape", "[store][schema][requests]") {
  auto       connection = migrated();
  auto*      raw        = connection.native_handle();
  auto const digest     = std::string(64, 'a');
  auto const insert     = [&](std::string_view key, std::string_view operation, std::string_view tail) {
    return run(raw, std::format("insert into engine_requests (scope, request_key, operation, operation_digest, status, "
                                "outcome_ref, error_code, error_message, created_at, completed_at) values "
                                "('principal', '{}', '{}', '{}', {})",
                                key, operation, digest, tail));
  };
  CHECK(insert("k1", "run.start", "'running', null, null, null, 1, null").has_value());
  CHECK(insert("k2", "run.start", "'completed', 'run-1', null, null, 1, 2").has_value());
  CHECK(insert("k3", "run.control", "'failed', null, 'not_found', 'no such run', 1, 2").has_value());
  // Same scope and key: one request.
  CHECK_FALSE(insert("k1", "run.start", "'running', null, null, null, 1, null").has_value());
  // Unknown operation, and outcomes inconsistent with the status.
  CHECK_FALSE(insert("k4", "run.delete", "'running', null, null, null, 1, null").has_value());
  CHECK_FALSE(insert("k5", "run.start", "'completed', null, null, null, 1, 2").has_value());
  CHECK_FALSE(insert("k6", "run.start", "'failed', 'run-1', 'x', 'y', 1, 2").has_value());
  CHECK_FALSE(insert("k7", "run.start", "'running', 'run-1', null, null, 1, null").has_value());
}

TEST_CASE("run_owners: one lineage kind per run, unique owners, immutable rows", "[store][schema][owners]") {
  auto  connection = migrated();
  auto* raw        = connection.native_handle();
  seed_run(raw);
  auto const owner = [&](std::string_view principal, std::string_view kind, std::string_view ref) {
    return run(raw, std::format("insert into run_owners (run_id, principal, lineage_kind, lineage_ref, created_at) "
                                "values ('{}', '{}', '{}', {}, 1)",
                                run_id, principal, kind, ref));
  };
  CHECK(owner("alice", "console", "'console-1'").has_value());
  CHECK_FALSE(owner("", "console", "'console-3'").has_value()); // empty principal
  CHECK(owner("alice", "console", "'console-2'").has_value());
  CHECK_FALSE(owner("alice", "console", "'console-1'").has_value()); // duplicate
  CHECK(failure(raw, std::format("insert into run_owners (run_id, principal, lineage_kind, lineage_ref, created_at) "
                                 "values ('{}', 'bob', 'bundle', null, 1)",
                                 run_id))
            .find("exactly one lineage kind") != std::string::npos);
  CHECK(failure(raw, "update run_owners set principal = 'mallory'").find("immutable") != std::string::npos);
}

TEST_CASE("run_owners: one owner per principal without a lineage ref", "[store][schema][owners]") {
  auto  connection = migrated();
  auto* raw        = connection.native_handle();
  seed_run(raw);
  auto const owner = [&](std::string_view principal) {
    return run(raw, std::format("insert into run_owners (run_id, principal, lineage_kind, lineage_ref, created_at) "
                                "values ('{}', '{}', 'bundle', null, 1)",
                                run_id, principal));
  };
  CHECK(owner("alice").has_value());
  CHECK_FALSE(owner("alice").has_value());
  CHECK(owner("bob").has_value());
}

TEST_CASE("the engine schema carries evaluation lease columns and their clearing trigger", "[store][schema][lease]") {
  auto  connection = migrated();
  auto* handle     = connection.native_handle();
  // The trigger clears a lease on any status change out of `running`, whichever path wrote it.
  REQUIRE(rows(handle, "select count(*) from sqlite_master where type = 'trigger' "
                       "and name = 'workflow_runs_clear_evaluation_lease'") == std::vector<std::string>{"1"});
  REQUIRE(rows(handle, "select count(*) from pragma_table_info('workflow_runs') where name in "
                       "('evaluation_owner', 'evaluation_lease_expires_at')") == std::vector<std::string>{"2"});
}

TEST_CASE("rebuilding workflow_runs for child workflows keeps every row, reference and trigger", "[store][schema][children]") {
  auto  connection = migrated();
  auto* raw        = connection.native_handle();
  seed_run(raw);
  std::array const consumer_files{
      sqlite::migration_file{.name_ = "0001_consumer_links.up.sql",
                             .sql_  = "create table consumer_links (id integer primary key, "
                                      "run_id text references workflow_runs (id) on delete restrict);"},
      sqlite::migration_file{.name_ = "0001_consumer_links.down.sql", .sql_ = "drop table consumer_links;"},
  };
  auto consumer = store::migrator::from_files(consumer_files, "consumer", "_consumer_migrations");
  REQUIRE(consumer.has_value());
  REQUIRE(consumer->run(connection).value() == 1U);
  constexpr std::string_view child_id = "01a2283b-86b0-7000-8000-000000000003";
  auto                       seeded   = run(raw, std::format(R"sql(
insert into workflow_runs (id, definition_id, parent_run_id, root_run_id, parent_command_key, status, input_json,
  policy_snapshot_json, budget_snapshot_json, auto_resume, created_at, updated_at)
values ('{1}', '{0}', '{2}', '{2}', 'scan', 'pending', '{{}}', '{{}}', '{{}}', 0, 2, 2);
insert into run_owners (run_id, principal, lineage_kind, created_at) values ('{2}', 'local', 'bundle', 1);
insert into consumer_links (run_id) values ('{1}');
)sql",
                                                             definition_id, child_id, run_id));
  INFO((seeded.has_value() ? std::string_view{} : seeded.error().message()));
  REQUIRE(seeded.has_value());

  auto migrations = store::engine_migrations();
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{16});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{15});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{14});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{13});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{12});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{11});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{10});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{9});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{8});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{7});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{6});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{5});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{4});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{3});
  REQUIRE(store::migrate(connection).value() == 14U);

  CHECK(rows(raw, "select count(*) from workflow_runs") == std::vector<std::string>{"2"});
  CHECK(rows(raw, std::format("select parent_run_id from workflow_runs where id = '{}'", child_id)) ==
        std::vector<std::string>{std::string(run_id)});
  CHECK(rows(raw, "select count(*) from run_owners") == std::vector<std::string>{"1"});
  CHECK(rows(raw, "select count(*) from consumer_links") == std::vector<std::string>{"1"});
  CHECK(rows(raw, "select count(*) from pragma_foreign_key_check") == std::vector<std::string>{"0"});
  // The event triggers name `workflow_runs` in their bodies: an event still advances its run's sequence.
  auto appended = run(raw, std::format(R"sql(
insert into workflow_events (id, run_id, sequence, event_type, correlation_id, payload_json, created_at)
values ('01a2283b-86b0-7000-8000-000000000004', '{}', 1, 'workflow.started', '{}', '{{}}', 3);
)sql",
                                       run_id, run_id));
  INFO((appended.has_value() ? std::string_view{} : appended.error().message()));
  REQUIRE(appended.has_value());
  CHECK(rows(raw, std::format("select last_event_sequence from workflow_runs where id = '{}'", run_id)) ==
        std::vector<std::string>{"1"});
  // And a run can now wait on children.
  CHECK(run(raw, std::format("update workflow_runs set status = 'waiting_children' where id = '{}'", run_id)).has_value());
}

TEST_CASE("reverting durable timers refuses a run still asleep, and keeps rows and references otherwise",
          "[store][schema][timer]") {
  auto  connection = migrated();
  auto* raw        = connection.native_handle();
  seed_run(raw);
  auto migrations = store::engine_migrations();
  REQUIRE(migrations.has_value());

  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{16});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{15});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{14});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{13});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{12});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{11});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{10});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{9});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{8});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{7});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{6});
  REQUIRE(run(raw, std::format("update workflow_runs set status = 'waiting_timer' where id = '{}'", run_id)).has_value());
  CHECK_FALSE(migrations->revert(connection).has_value());
  // Refused as a whole: 0005 is still applied and the run still sleeps.
  CHECK(rows(raw, "select max(version) from _engine_migrations") == std::vector<std::string>{"5"});
  CHECK(rows(raw, std::format("select status from workflow_runs where id = '{}'", run_id)) ==
        std::vector<std::string>{"waiting_timer"});

  REQUIRE(run(raw, std::format("update workflow_runs set status = 'runnable' where id = '{}'", run_id)).has_value());
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{5});
  REQUIRE(store::migrate(connection).value() == 12U);
  CHECK(rows(raw, "select count(*) from workflow_runs") == std::vector<std::string>{"1"});
  CHECK(rows(raw, "select count(*) from pragma_foreign_key_check") == std::vector<std::string>{"0"});
  CHECK(run(raw, std::format("update workflow_runs set status = 'waiting_timer' where id = '{}'", run_id)).has_value());
}

TEST_CASE("reverting signals refuses a run still waiting on one, and keeps rows and references otherwise",
          "[store][schema][signal]") {
  auto  connection = migrated();
  auto* raw        = connection.native_handle();
  seed_run(raw);
  auto migrations = store::engine_migrations();
  REQUIRE(migrations.has_value());

  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{16});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{15});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{14});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{13});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{12});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{11});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{10});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{9});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{8});
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{7});
  REQUIRE(run(raw, std::format("update workflow_runs set status = 'waiting_signal' where id = '{}'", run_id)).has_value());
  CHECK_FALSE(migrations->revert(connection).has_value());
  CHECK(rows(raw, "select max(version) from _engine_migrations") == std::vector<std::string>{"6"});

  REQUIRE(run(raw, std::format("update workflow_runs set status = 'runnable' where id = '{}'", run_id)).has_value());
  REQUIRE(migrations->revert(connection).value() == std::optional<std::int64_t>{6});
  REQUIRE(store::migrate(connection).value() == 11U);
  CHECK(rows(raw, "select count(*) from workflow_runs") == std::vector<std::string>{"1"});
  CHECK(rows(raw, "select count(*) from pragma_foreign_key_check") == std::vector<std::string>{"0"});
}
