// Fixtures shared by the workflow worker's tests and the scheduler's workflow tests. Include after
// importing centurion.engine.async, centurion.engine.store, centurion.engine.workflow and std.
//
// A database in a temporary directory, runs seeded pending or runnable, identifier sources, and fake
// evaluators. Moved out of workflow_worker.t.cpp when the workflow supervisor's tests moved to the
// scheduler (ADR-0009).
#pragma once

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

namespace centurion::engine::workflow::testing {

class workflow_workspace {
  std::filesystem::path _path;

public:
  workflow_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-workflow-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~workflow_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  workflow_workspace(const workflow_workspace&)                    = delete;
  auto operator=(const workflow_workspace&) -> workflow_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto workflow_time(std::int64_t offset = 0) -> centurion::engine::store::timestamp {
  return centurion::engine::store::timestamp(std::chrono::milliseconds(1'790'000'000'000 + offset));
}

inline auto open_database(const std::filesystem::path& path) -> centurion::engine::store::database {
  auto database = centurion::engine::store::database::open(centurion::engine::store::options{.path_ = path});
  INFO((database.has_value() ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  auto migrations = centurion::engine::store::engine_migrations();
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->run(*database).has_value());
  return std::move(*database);
}

inline auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  // The engine's bounded defaults (Centurion's tests resolved its runtime policy with no overrides).
  auto const [policy, budget] = centurion::engine::store::default_admission_snapshots();
  return {std::string{policy}, std::string{budget}};
}

inline auto execute_sql(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? "" : message));
  sqlite3_free(message);
  REQUIRE(code == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

inline auto link_control_console(const std::filesystem::path& path, std::string_view run_id) -> void {
  // Console lineage is a run owner of kind "console" in the engine (ADR-0003).
  execute_sql(path, std::format(R"sql(
insert into run_owners (run_id, principal, lineage_kind, lineage_ref, created_at)
values ('{}', 'principal:test', 'console', '019d0000-0000-7000-8000-000000000080', 1);
)sql",
                                run_id));
}

inline auto seed_runnable(centurion::engine::store::workflow_repository& repository, std::string engine_version = "fake-1",
                          std::string source = "fake.complete(input)", bool auto_resume = true) -> std::string {
  const auto definition_id = std::string("019d0000-0000-7000-8000-000000000001");
  const auto run_id        = std::string("019d0000-0000-7000-8000-000000000010");
  REQUIRE(repository
              .insert_definition(centurion::engine::store::workflow_definition{
                  .id_                    = definition_id,
                  .name_                  = "fake-complete",
                  .version_               = 1,
                  .source_                = std::move(source),
                  .source_sha256_         = std::string(64, 'f'),
                  .lua_version_           = engine_version.starts_with("lua-") ? "5.5" : "none",
                  .engine_version_        = std::move(engine_version),
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::engine::store::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = workflow_time(),
              })
              .has_value());
  auto created = repository.create_run(centurion::engine::store::new_workflow_run{
      .id_                    = run_id,
      .definition_id_         = definition_id,
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = R"json({"value":42})json",
      .policy_snapshot_json_  = default_admission_snapshots().first,
      .budget_snapshot_json_  = default_admission_snapshots().second,
      .auto_resume_           = auto_resume,
      .event_id_              = "019d0000-0000-7000-8000-000000000011",
      .correlation_id_        = run_id,
      .started_payload_json_  = "{}",
      .created_at_            = workflow_time(1),
  });
  REQUIRE(created.has_value());
  auto runnable = repository.transition_run(centurion::engine::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::engine::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::engine::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "019d0000-0000-7000-8000-000000000012",
      .event_type_         = "workflow.runnable",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = workflow_time(2),
  });
  REQUIRE(runnable.has_value());
  return run_id;
}

// Like seed_runnable but stops at the pending state (before admission).
// Uses distinct IDs so it can coexist with seed_runnable in the same database.
inline auto seed_pending(centurion::engine::store::workflow_repository& repository, std::string engine_version = "fake-1")
    -> std::string {
  const auto definition_id = std::string("019d0000-0000-7000-8000-000000000002");
  const auto run_id        = std::string("019d0000-0000-7000-8000-000000000050");
  REQUIRE(repository
              .insert_definition(centurion::engine::store::workflow_definition{
                  .id_                    = definition_id,
                  .name_                  = "fake-pending",
                  .version_               = 1,
                  .source_                = "fake.complete(input)",
                  .source_sha256_         = std::string(64, 'e'),
                  .lua_version_           = "none",
                  .engine_version_        = std::move(engine_version),
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::engine::store::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = workflow_time(),
              })
              .has_value());
  auto created = repository.create_run(centurion::engine::store::new_workflow_run{
      .id_                    = run_id,
      .definition_id_         = definition_id,
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = R"json({"value":7})json",
      .policy_snapshot_json_  = default_admission_snapshots().first,
      .budget_snapshot_json_  = default_admission_snapshots().second,
      .auto_resume_           = true,
      .event_id_              = "019d0000-0000-7000-8000-000000000051",
      .correlation_id_        = run_id,
      .started_payload_json_  = "{}",
      .created_at_            = workflow_time(1),
  });
  REQUIRE(created.has_value());
  // Run is now in pending state (not yet admitted).
  return run_id;
}

class identifier_sequence {
  std::uint64_t _next{0x20};

public:
  auto operator()() -> std::string {
    return std::format("019d0000-0000-7000-8000-{:012x}", _next++);
  }
};

inline auto successful_evaluator(std::shared_ptr<std::atomic_size_t> calls) -> centurion::engine::workflow::evaluator {
  return [calls = std::move(calls)](centurion::engine::workflow::evaluation_context context)
             -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
    calls->fetch_add(1, std::memory_order_acq_rel);
    if (context.history_.size() != 2U) {
      throw std::runtime_error("evaluator did not receive the pre-claim history");
    }
    co_await centurion::engine::async::reschedule();
    co_return centurion::engine::workflow::evaluation_result{
        .status_            = centurion::engine::workflow::evaluation_status::completed,
        .result_json_       = context.run_.input_json_,
        .error_json_        = std::nullopt,
        .replayed_commands_ = {},
        .activity_          = std::nullopt,
    };
  };
}

inline auto scheduling_evaluator() -> centurion::engine::workflow::evaluator {
  return [](centurion::engine::workflow::evaluation_context context)
             -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
    co_return centurion::engine::workflow::evaluation_result{
        .status_            = centurion::engine::workflow::evaluation_status::schedule_activity,
        .result_json_       = std::nullopt,
        .error_json_        = std::nullopt,
        .replayed_commands_ = {},
        .activity_ =
            centurion::engine::workflow::activity_command{
                .command_key_                = "echo-once",
                .activity_type_              = "fake.echo",
                .effect_                     = centurion::engine::store::activity_effect::pure,
                .idempotency_key_            = std::nullopt,
                .reconciliation_policy_json_ = "{}",
                .late_result_policy_json_    = "{}",
                .input_json_                 = context.run_.input_json_,
                .input_sha256_               = std::string(64, 'a'),
                .retry_policy_json_          = R"json({"max_attempts":1})json",
                .timeout_at_                 = std::nullopt,
            },
    };
  };
}

} // namespace centurion::engine::workflow::testing
