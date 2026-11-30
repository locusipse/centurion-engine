// Fixtures shared by the activity worker's tests and the scheduler's activity tests. Include after
// importing centurion.engine.activity, centurion.engine.async, centurion.engine.store and std.
//
// A database in a temporary directory, a running workflow to schedule against, fake handlers, and a
// worker whose clock follows a manual executor's time. Moved out of activity_worker.t.cpp when the
// activity supervisor's tests moved to the scheduler (ADR-0009).
#pragma once

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

namespace centurion::engine::activity::testing {

class worker_workspace {
  std::filesystem::path _path;

public:
  worker_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-worker-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~worker_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  worker_workspace(const worker_workspace&)                    = delete;
  auto operator=(const worker_workspace&) -> worker_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto worker_time(std::int64_t offset = 0) -> centurion::engine::store::timestamp {
  return centurion::engine::store::timestamp(std::chrono::milliseconds(1'770'000'000'000 + offset));
}

inline auto worker_id(std::uint64_t value) -> std::string {
  return std::format("019b0000-0000-7000-8000-{:012x}", value);
}

inline auto open_database(const std::filesystem::path& path) -> centurion::engine::store::database {
  auto connection = centurion::engine::store::database::open(centurion::engine::store::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  auto migrations = centurion::engine::store::engine_migrations();
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(*connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  return std::move(*connection);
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

inline auto prepare_running_workflow(centurion::engine::store::workflow_repository& workflows, std::string run_id,
                                     std::uint64_t event_base = 2, bool insert_definition = true,
                                     std::string budget_snapshot = "{}", std::string policy_snapshot = "{}")
    -> centurion::engine::store::workflow_run {
  if (insert_definition) {
    REQUIRE(workflows
                .insert_definition(centurion::engine::store::workflow_definition{
                    .id_                    = "019b0000-0000-7000-8000-000000000001",
                    .name_                  = "worker-tests",
                    .version_               = 1,
                    .source_                = "return worker.run()\n",
                    .source_sha256_         = std::string(64, 'a'),
                    .lua_version_           = "5.5",
                    .engine_version_        = "1",
                    .capabilities_json_     = "{}",
                    .default_policy_json_   = "{}",
                    .origin_                = centurion::engine::store::workflow_origin::builtin,
                    .created_by_session_id_ = std::nullopt,
                    .created_at_            = worker_time(),
                })
                .has_value());
  }
  auto created = workflows.create_run(centurion::engine::store::new_workflow_run{
      .id_                    = run_id,
      .definition_id_         = "019b0000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = std::move(policy_snapshot),
      .budget_snapshot_json_  = std::move(budget_snapshot),
      .auto_resume_           = true,
      .event_id_              = worker_id(event_base),
      .correlation_id_        = run_id,
      .started_payload_json_  = "{}",
      .created_at_            = worker_time(1),
  });
  REQUIRE(created.has_value());
  auto runnable = workflows.transition_run(centurion::engine::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::engine::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::engine::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = worker_id(event_base + 1),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = worker_time(2),
  });
  REQUIRE(runnable.has_value());
  auto running = workflows.transition_run(centurion::engine::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::engine::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::engine::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = worker_id(event_base + 2),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = worker_time(3),
  });
  REQUIRE(running.has_value());
  return std::move(*running);
}

inline auto schedule_activity(centurion::engine::store::activity_repository& activities,
                              const centurion::engine::store::workflow_run& run, std::string activity_id,
                              std::string activity_type, centurion::engine::store::activity_effect effect,
                              std::string event_id = "019b0000-0000-7000-8000-000000000005")
    -> centurion::engine::store::activity {
  auto scheduled = activities.schedule(centurion::engine::store::schedule_activity_request{
      .id_                         = std::move(activity_id),
      .run_id_                     = run.id_,
      .command_key_                = "worker-command",
      .activity_type_              = std::move(activity_type),
      .effect_                     = effect,
      .idempotency_key_            = "worker-idempotency",
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"value":42})json",
      .input_sha256_               = std::string(64, 'b'),
      .retry_policy_json_          = R"json({"max_attempts":3})json",
      .timeout_at_                 = worker_time(1'000),
      .expected_run_status_        = centurion::engine::store::run_status::running,
      .expected_run_sequence_      = run.last_event_sequence_,
      .event_id_                   = std::move(event_id),
      .correlation_id_             = run.id_,
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = worker_time(4),
  });
  INFO((scheduled.has_value() ? std::string_view{} : scheduled.error().message()));
  REQUIRE(scheduled.has_value());
  return std::move(*scheduled);
}

inline auto fake_handler(centurion::engine::activity::activity_context, std::chrono::milliseconds delay,
                         centurion::engine::activity::execution_result result)
    -> centurion::engine::async::task<centurion::engine::activity::execution_result> {
  const auto waited = co_await centurion::engine::async::sleep_for(delay);
  if (waited == centurion::engine::async::wait_status::cancelled) {
    co_return centurion::engine::activity::execution_result{
        .status_        = centurion::engine::activity::execution_status::failed,
        .result_json_   = std::nullopt,
        .error_class_   = "cancelled",
        .error_message_ = "fake activity cancelled",
        .error_json_    = R"json({"code":"cancelled","retryable":false})json",
        .retry_after_   = std::nullopt,
    };
  }
  co_return result;
}

inline auto register_fake(centurion::engine::activity::activity_registry& registry, std::string type,
                          centurion::engine::store::activity_effect effect, std::chrono::milliseconds delay,
                          centurion::engine::activity::execution_result result) -> void {
  auto registered = registry.register_activity(centurion::engine::activity::activity_registration{
      .activity_type_ = std::move(type),
      .effect_        = effect,
      .handler_ =
          [delay, result = std::move(result)](centurion::engine::activity::activity_context context) mutable {
            return fake_handler(std::move(context), delay, result);
          },
  });
  INFO((registered.has_value() ? std::string_view{} : registered.error().message()));
  REQUIRE(registered.has_value());
}

class deterministic_ids {
  std::uint64_t _next;

public:
  explicit deterministic_ids(std::uint64_t first) : _next(first) {
  }

  auto operator()() -> std::string {
    return worker_id(_next++);
  }
};

inline auto make_worker(centurion::engine::store::activity_repository&  activities,
                        centurion::engine::activity::activity_registry& registry,
                        centurion::engine::async::manual_executor& executor, deterministic_ids& ids)
    -> centurion::engine::activity::activity_worker {
  auto worker = centurion::engine::activity::activity_worker::create(
      activities, registry,
      centurion::engine::activity::worker_config{
          .worker_id_          = "worker-one",
          .lease_duration_     = std::chrono::milliseconds(10),
          .heartbeat_interval_ = std::chrono::milliseconds(3),
      },
      [&executor] {
        return worker_time() + std::chrono::duration_cast<std::chrono::milliseconds>(executor.now().time_since_epoch());
      },
      [&ids] { return ids(); });
  INFO((worker.has_value() ? std::string_view{} : worker.error().message()));
  REQUIRE(worker.has_value());
  return std::move(*worker);
}

} // namespace centurion::engine::activity::testing
