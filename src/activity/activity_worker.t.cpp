// Verifies durable activity-worker execution and recovery semantics.
// The suite exercises claim fencing, handler completion, failure mapping, cancellation, heartbeat, and restart behavior
// across `centurion.engine.activity`, `centurion.engine.async`, and the activity repository.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.store;
import std;

namespace {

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

auto worker_id(std::uint64_t value) -> std::string {
  return std::format("019b0000-0000-7000-8000-{:012x}", value);
}

auto open_database(const std::filesystem::path& path) -> centurion::engine::store::database {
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

auto execute_sql(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? "" : message));
  sqlite3_free(message);
  REQUIRE(code == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

auto prepare_running_workflow(centurion::engine::store::workflow_repository& workflows, std::string run_id,
                              std::uint64_t event_base = 2, bool insert_definition = true, std::string budget_snapshot = "{}",
                              std::string policy_snapshot = "{}") -> centurion::engine::store::workflow_run {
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

auto schedule_activity(centurion::engine::store::activity_repository& activities,
                       const centurion::engine::store::workflow_run& run, std::string activity_id, std::string activity_type,
                       centurion::engine::store::activity_effect effect,
                       std::string event_id = "019b0000-0000-7000-8000-000000000005") -> centurion::engine::store::activity {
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

auto fake_handler(centurion::engine::activity::activity_context, std::chrono::milliseconds delay,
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

auto register_fake(centurion::engine::activity::activity_registry& registry, std::string type,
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

auto make_worker(centurion::engine::store::activity_repository&  activities,
                 centurion::engine::activity::activity_registry& registry, centurion::engine::async::manual_executor& executor,
                 deterministic_ids& ids) -> centurion::engine::activity::activity_worker {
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

TEST_CASE("worker default completion evidence fits a one-byte frozen budget", "[activity][worker][budget]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(
      workflows, "019b0000-0000-7000-8000-0000000000d0", 0xd1U, true,
      R"json({"activity_concurrency":1,"attempt_ceiling":16,"evidence_bytes":1,"input_bytes":1048576,"result_bytes":1,"run_deadline_ms":1800000})json",
      R"json({"fingerprint":"06affa5ba27d0fcc2a7b6380d2b952b7105dd5d503c1062da989a0ca49981b8d","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-0000000000d1", "one-byte-success",
                                     centurion::engine::store::activity_effect::pure, "019b0000-0000-7000-8000-0000000000d6");
  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "one-byte-success", centurion::engine::store::activity_effect::pure, std::chrono::milliseconds(0),
                centurion::engine::activity::execution_result{
                    .status_        = centurion::engine::activity::execution_status::succeeded,
                    .result_json_   = "0",
                    .error_class_   = {},
                    .error_message_ = {},
                    .error_json_    = std::nullopt,
                    .retry_after_   = std::nullopt,
                });
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0xd7U);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  auto completed = activities.find(scheduled.id_);
  REQUIRE(completed.has_value());
  REQUIRE(completed->has_value());
  CHECK((**completed).status_ == centurion::engine::store::activity_status::completed);
  auto budget = activities.resource_budget(run.root_run_id_);
  REQUIRE(budget.has_value());
  REQUIRE(budget->has_value());
  CHECK((**budget).evidence_bytes_used_ == 1U);
}

auto make_supervisor(centurion::engine::store::activity_repository& activities,
                     centurion::engine::activity::activity_worker& worker, centurion::engine::async::manual_executor& executor)
    -> centurion::engine::activity::activity_supervisor {
  auto supervisor = centurion::engine::activity::activity_supervisor::create(
      activities, worker,
      centurion::engine::activity::supervisor_config{
          .max_concurrency_ = 1,
          .poll_interval_   = std::chrono::milliseconds(1),
      },
      [&executor] {
        return worker_time() + std::chrono::duration_cast<std::chrono::milliseconds>(executor.now().time_since_epoch());
      },
      executor);
  INFO((supervisor.has_value() ? std::string_view{} : supervisor.error().message()));
  REQUIRE(supervisor.has_value());
  return std::move(*supervisor);
}

auto run_supervisor(centurion::engine::activity::activity_supervisor&                       supervisor,
                    std::optional<std::expected<void, centurion::engine::activity::error>>& outcome)
    -> centurion::engine::async::task<void> {
  outcome = co_await supervisor.run();
}

auto retry_then_succeed(centurion::engine::activity::activity_context, std::shared_ptr<std::size_t> calls)
    -> centurion::engine::async::task<centurion::engine::activity::execution_result> {
  co_await centurion::engine::async::sleep_for(std::chrono::milliseconds(0));
  const auto invocation = (*calls)++;
  if (invocation == 0) {
    co_return centurion::engine::activity::execution_result{
        .status_        = centurion::engine::activity::execution_status::failed,
        .result_json_   = std::nullopt,
        .error_class_   = "unavailable",
        .error_message_ = "retry once",
        .error_json_    = R"json({"code":"unavailable","retryable":true})json",
        .retry_after_   = std::chrono::milliseconds(2),
    };
  }
  co_return centurion::engine::activity::execution_result{
      .status_        = centurion::engine::activity::execution_status::succeeded,
      .result_json_   = R"json({"attempt":2})json",
      .error_class_   = {},
      .error_message_ = {},
      .error_json_    = std::nullopt,
      .retry_after_   = std::nullopt,
  };
}

} // namespace

TEST_CASE("worker heartbeats a delayed fake activity and commits success", "[activity][worker][heartbeat][success]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000010");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000020", "fake.success",
                                     centurion::engine::store::activity_effect::pure);

  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "fake.success", centurion::engine::store::activity_effect::pure, std::chrono::milliseconds(10),
                centurion::engine::activity::execution_result{
                    .status_        = centurion::engine::activity::execution_status::succeeded,
                    .result_json_   = R"json({"value":"done"})json",
                    .error_class_   = {},
                    .error_message_ = {},
                    .error_json_    = std::nullopt,
                    .retry_after_   = std::nullopt,
                });
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(100);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  REQUIRE(executor.advance_by(std::chrono::milliseconds(3)) > 0U);
  auto heartbeated = activities.find(scheduled.id_);
  REQUIRE(heartbeated.has_value());
  REQUIRE(heartbeated->has_value());
  CHECK((**heartbeated).heartbeat_at_ == worker_time(3));
  CHECK((**heartbeated).lease_expires_at_ == worker_time(13));

  REQUIRE(executor.advance_by(std::chrono::milliseconds(7)) > 0U);
  auto joined = scope.join();
  CHECK(joined.completed_ == 2U);
  CHECK(joined.failures_.empty());
  auto completed = activities.find(scheduled.id_);
  REQUIRE(completed.has_value());
  REQUIRE(completed->has_value());
  CHECK((**completed).status_ == centurion::engine::store::activity_status::completed);
  CHECK((**completed).result_json_ == R"json({"value":"done"})json");
  auto resumed = workflows.run(run.id_);
  REQUIRE(resumed.has_value());
  REQUIRE(resumed->has_value());
  CHECK((**resumed).status_ == centurion::engine::store::run_status::runnable);
  auto events = workflows.events(run.id_);
  REQUIRE(events.has_value());
  CHECK(events->back().event_type_ == "activity.completed");
}

TEST_CASE("activity cancellation fence after the stop check exits cleanly", "[activity][worker][control][race]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000610");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000620", "fake.fenced",
                                     centurion::engine::store::activity_effect::idempotent);

  centurion::engine::activity::activity_registry registry;
  auto registered = registry.register_activity(centurion::engine::activity::activity_registration{
      .activity_type_ = "fake.fenced",
      .effect_        = centurion::engine::store::activity_effect::idempotent,
      .handler_       = [path = workspace.database_path()](centurion::engine::activity::activity_context context)
          -> centurion::engine::async::task<centurion::engine::activity::execution_result> {
        execute_sql(path, std::format(R"sql(
update workflow_runs
set status = 'cancelled', control_intent = 'cancel', control_generation = control_generation + 1,
    control_origin_run_id = id, control_requested_at = 20,
    cancellation_generation = cancellation_generation + 1, completed_at = 20, updated_at = 20
where id = '{}';
update activities
set status = 'cancelled', cancellation_generation = cancellation_generation + 1,
    lease_generation = lease_generation + 1, lease_owner = null, lease_expires_at = null,
    heartbeat_at = null, next_attempt_at = null, completed_at = 20
where id = '{}';
)sql",
                                      context.claim_.activity_.run_id_, context.claim_.activity_.id_));
        co_return centurion::engine::activity::execution_result{
            .status_        = centurion::engine::activity::execution_status::succeeded,
            .result_json_   = R"json({"late":true})json",
            .error_class_   = {},
            .error_message_ = {},
            .error_json_    = std::nullopt,
            .retry_after_   = std::nullopt,
        };
      },
  });
  REQUIRE(registered.has_value());
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(700);
  auto                                      worker     = make_worker(activities, registry, executor, ids);
  auto                                      supervisor = make_supervisor(activities, worker, executor);
  std::optional<std::expected<void, centurion::engine::activity::error>> outcome;
  centurion::engine::async::task_scope                                   daemon_scope(executor);
  REQUIRE(daemon_scope.spawn(run_supervisor(supervisor, outcome)));
  REQUIRE(executor.run_until_idle() > 0U);
  daemon_scope.request_stop();
  auto joined = daemon_scope.join();
  CHECK(joined.failures_.empty());
  REQUIRE(outcome.has_value());
  CHECK(outcome->has_value());
  auto durable = activities.find(scheduled.id_);
  REQUIRE(durable.has_value());
  REQUIRE(durable->has_value());
  CHECK((**durable).status_ == centurion::engine::store::activity_status::cancelled);
  CHECK_FALSE((**durable).result_json_.has_value());
}

TEST_CASE("worker converts a transient fake failure into a durable retry", "[activity][worker][retry]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000110");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000120", "fake.retry",
                                     centurion::engine::store::activity_effect::idempotent);

  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "fake.retry", centurion::engine::store::activity_effect::idempotent, std::chrono::milliseconds(1),
                centurion::engine::activity::execution_result{
                    .status_        = centurion::engine::activity::execution_status::failed,
                    .result_json_   = std::nullopt,
                    .error_class_   = "unavailable",
                    .error_message_ = "fake provider unavailable",
                    .error_json_    = R"json({"code":"unavailable","retryable":true})json",
                    .retry_after_   = std::chrono::milliseconds(5),
                });
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(200);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  REQUIRE(executor.advance_by(std::chrono::milliseconds(1)) > 0U);
  auto joined = scope.join();
  CHECK(joined.completed_ == 2U);
  CHECK(joined.failures_.empty());
  auto waiting = activities.find(scheduled.id_);
  REQUIRE(waiting.has_value());
  REQUIRE(waiting->has_value());
  CHECK((**waiting).status_ == centurion::engine::store::activity_status::waiting_retry);
  CHECK((**waiting).next_attempt_at_ == worker_time(6));
  auto timers = activities.timers(scheduled.id_);
  REQUIRE(timers.has_value());
  REQUIRE(timers->size() == 1U);
  CHECK(timers->front().fire_at_ == worker_time(6));
  auto events = workflows.events(run.id_);
  REQUIRE(events.has_value());
  CHECK(events->back().event_type_ == "activity.retry_scheduled");
  CHECK(events->back().payload_json_.contains(R"json("retry_at":"2026-02-02T02:40:00.006Z")json"));
}

TEST_CASE("worker terminally fails a claimed activity with no matching handler", "[activity][worker][registry]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000210");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000220", "fake.missing",
                                     centurion::engine::store::activity_effect::pure);

  centurion::engine::activity::activity_registry registry;
  centurion::engine::async::manual_executor      executor;
  deterministic_ids                              ids(300);
  auto                                           worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope           scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  auto joined = scope.join();
  CHECK(joined.completed_ == 2U);
  CHECK(joined.failures_.empty());
  auto failed = activities.find(scheduled.id_);
  REQUIRE(failed.has_value());
  REQUIRE(failed->has_value());
  CHECK((**failed).status_ == centurion::engine::store::activity_status::failed);
  CHECK((**failed).error_json_ == R"json({"code":"internal","retryable":false})json");
  auto events = workflows.events(run.id_);
  REQUIRE(events.has_value());
  CHECK(events->back().event_type_ == "activity.failed");
}

TEST_CASE("worker shutdown leaves an in-flight claim for durable lease recovery", "[activity][worker][cancellation]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000310");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000320", "fake.cancel",
                                     centurion::engine::store::activity_effect::pure);

  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "fake.cancel", centurion::engine::store::activity_effect::pure, std::chrono::hours(1),
                centurion::engine::activity::execution_result{
                    .status_        = centurion::engine::activity::execution_status::succeeded,
                    .result_json_   = "{}",
                    .error_class_   = {},
                    .error_message_ = {},
                    .error_json_    = std::nullopt,
                    .retry_after_   = std::nullopt,
                });
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(400);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  REQUIRE(scope.request_stop());
  REQUIRE(executor.run_until_idle() > 0U);
  auto joined = scope.join();
  CHECK(joined.completed_ == 2U);
  CHECK(joined.failures_.empty());
  auto interrupted = activities.find(scheduled.id_);
  REQUIRE(interrupted.has_value());
  REQUIRE(interrupted->has_value());
  CHECK((**interrupted).status_ == centurion::engine::store::activity_status::running);
  CHECK_FALSE((**interrupted).completed_at_.has_value());
  CHECK(executor.pending() == 0U);

  auto recovered = activities.recover_expired(worker_time(11));
  REQUIRE(recovered.has_value());
  CHECK(recovered->retryable_ == 1U);
  auto pending = activities.find(scheduled.id_);
  REQUIRE(pending.has_value());
  REQUIRE(pending->has_value());
  CHECK((**pending).status_ == centurion::engine::store::activity_status::pending);
}

TEST_CASE("activity registry rejects duplicate type ownership", "[activity][registry]") {
  using centurion::engine::activity::error_code;

  centurion::engine::activity::activity_registry registry;
  const auto                                     handler = [](centurion::engine::activity::activity_context context) {
    return fake_handler(std::move(context), std::chrono::milliseconds(0),
                        centurion::engine::activity::execution_result{
                            .status_        = centurion::engine::activity::execution_status::succeeded,
                            .result_json_   = "{}",
                            .error_class_   = {},
                            .error_message_ = {},
                            .error_json_    = std::nullopt,
                            .retry_after_   = std::nullopt,
                        });
  };
  REQUIRE(registry
              .register_activity(centurion::engine::activity::activity_registration{
                  .activity_type_ = "fake.duplicate",
                  .effect_        = centurion::engine::store::activity_effect::pure,
                  .handler_       = handler,
              })
              .has_value());
  auto duplicate = registry.register_activity(centurion::engine::activity::activity_registration{
      .activity_type_ = "fake.duplicate",
      .effect_        = centurion::engine::store::activity_effect::pure,
      .handler_       = handler,
  });
  REQUIRE_FALSE(duplicate.has_value());
  CHECK(duplicate.error().code() == error_code::duplicate_type);
}

TEST_CASE("supervisor fires a durable retry and dispatches it to success", "[activity][supervisor][retry]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000410");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000420", "fake.supervised-retry",
                                     centurion::engine::store::activity_effect::idempotent);

  auto                                           calls = std::make_shared<std::size_t>(0);
  centurion::engine::activity::activity_registry registry;
  REQUIRE(registry
              .register_activity(centurion::engine::activity::activity_registration{
                  .activity_type_ = "fake.supervised-retry",
                  .effect_        = centurion::engine::store::activity_effect::idempotent,
                  .handler_ =
                      [calls](centurion::engine::activity::activity_context context) {
                        return retry_then_succeed(std::move(context), calls);
                      },
              })
              .has_value());
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(500);
  auto                                      worker     = make_worker(activities, registry, executor, ids);
  auto                                      supervisor = make_supervisor(activities, worker, executor);
  centurion::engine::async::task_scope      daemon_scope(executor);
  std::optional<std::expected<void, centurion::engine::activity::error>> outcome;

  REQUIRE(daemon_scope.spawn(run_supervisor(supervisor, outcome)));
  REQUIRE(executor.run_until_idle() > 0U);
  auto first_failure = activities.find(scheduled.id_);
  REQUIRE(first_failure.has_value());
  REQUIRE(first_failure->has_value());
  CHECK((**first_failure).status_ == centurion::engine::store::activity_status::waiting_retry);
  CHECK(worker.active() == 0U);

  REQUIRE(executor.advance_by(std::chrono::milliseconds(1)) > 0U);
  CHECK(*calls == 1U);
  REQUIRE(executor.advance_by(std::chrono::milliseconds(1)) > 0U);
  CHECK(*calls == 2U);
  auto completed = activities.find(scheduled.id_);
  REQUIRE(completed.has_value());
  REQUIRE(completed->has_value());
  CHECK((**completed).status_ == centurion::engine::store::activity_status::completed);
  auto attempts = activities.attempts(scheduled.id_);
  REQUIRE(attempts.has_value());
  CHECK(attempts->size() == 2U);

  REQUIRE(daemon_scope.request_stop());
  REQUIRE(executor.run_until_idle() > 0U);
  auto joined = daemon_scope.join();
  CHECK(joined.failures_.empty());
  REQUIRE(outcome.has_value());
  CHECK(outcome->has_value());
}

TEST_CASE("supervisor recovers an expired safe claim before redispatch", "[activity][supervisor][recovery]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000510");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000520", "fake.recovered",
                                     centurion::engine::store::activity_effect::pure);
  auto abandoned = activities.claim_next(centurion::engine::store::claim_activity_request{
      .worker_id_        = "dead-worker",
      .attempt_id_       = "019b0000-0000-7000-8000-000000000521",
      .now_              = worker_time(),
      .lease_expires_at_ = worker_time(5),
  });
  REQUIRE(abandoned.has_value());
  REQUIRE(abandoned->has_value());

  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "fake.recovered", centurion::engine::store::activity_effect::pure, std::chrono::milliseconds(0),
                centurion::engine::activity::execution_result{
                    .status_        = centurion::engine::activity::execution_status::succeeded,
                    .result_json_   = R"json({"recovered":true})json",
                    .error_class_   = {},
                    .error_message_ = {},
                    .error_json_    = std::nullopt,
                    .retry_after_   = std::nullopt,
                });
  centurion::engine::async::manual_executor executor;
  REQUIRE(executor.advance_by(std::chrono::milliseconds(6)) == 0U);
  deterministic_ids                    ids(600);
  auto                                 worker     = make_worker(activities, registry, executor, ids);
  auto                                 supervisor = make_supervisor(activities, worker, executor);
  centurion::engine::async::task_scope daemon_scope(executor);
  std::optional<std::expected<void, centurion::engine::activity::error>> outcome;

  REQUIRE(daemon_scope.spawn(run_supervisor(supervisor, outcome)));
  REQUIRE(executor.run_until_idle() > 0U);
  auto completed = activities.find(scheduled.id_);
  REQUIRE(completed.has_value());
  REQUIRE(completed->has_value());
  CHECK((**completed).status_ == centurion::engine::store::activity_status::completed);
  CHECK((**completed).lease_generation_ == 2U);
  auto attempts = activities.attempts(scheduled.id_);
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 2U);
  CHECK(attempts->front().status_ == centurion::engine::store::attempt_status::abandoned);
  CHECK(attempts->back().status_ == centurion::engine::store::attempt_status::completed);

  REQUIRE(daemon_scope.request_stop());
  REQUIRE(executor.run_until_idle() > 0U);
  CHECK(daemon_scope.join().failures_.empty());
  REQUIRE(outcome.has_value());
  CHECK(outcome->has_value());
}

TEST_CASE("supervisor keeps a second pending activity outside its concurrency bound", "[activity][supervisor][bounds]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto first_run  = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000610");
  auto second_run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000710", 30, false);
  auto first      = schedule_activity(activities, first_run, "019b0000-0000-7000-8000-000000000620", "fake.bounded",
                                      centurion::engine::store::activity_effect::pure);
  auto second     = schedule_activity(activities, second_run, "019b0000-0000-7000-8000-000000000720", "fake.bounded",
                                      centurion::engine::store::activity_effect::pure, worker_id(40));

  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "fake.bounded", centurion::engine::store::activity_effect::pure, std::chrono::milliseconds(10),
                centurion::engine::activity::execution_result{
                    .status_        = centurion::engine::activity::execution_status::succeeded,
                    .result_json_   = "{}",
                    .error_class_   = {},
                    .error_message_ = {},
                    .error_json_    = std::nullopt,
                    .retry_after_   = std::nullopt,
                });
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(700);
  auto                                      worker     = make_worker(activities, registry, executor, ids);
  auto                                      supervisor = make_supervisor(activities, worker, executor);
  centurion::engine::async::task_scope      daemon_scope(executor);
  std::optional<std::expected<void, centurion::engine::activity::error>> outcome;

  REQUIRE(daemon_scope.spawn(run_supervisor(supervisor, outcome)));
  REQUIRE(executor.run_until_idle() > 0U);
  CHECK(worker.active() == 1U);
  auto first_running  = activities.find(first.id_);
  auto second_pending = activities.find(second.id_);
  REQUIRE(first_running.has_value());
  REQUIRE(first_running->has_value());
  REQUIRE(second_pending.has_value());
  REQUIRE(second_pending->has_value());
  CHECK((**first_running).status_ == centurion::engine::store::activity_status::running);
  CHECK((**second_pending).status_ == centurion::engine::store::activity_status::pending);

  REQUIRE(executor.advance_by(std::chrono::milliseconds(9)) > 0U);
  CHECK(worker.active() == 1U);
  second_pending = activities.find(second.id_);
  REQUIRE(second_pending.has_value());
  REQUIRE(second_pending->has_value());
  CHECK((**second_pending).status_ == centurion::engine::store::activity_status::pending);

  REQUIRE(executor.advance_by(std::chrono::milliseconds(1)) > 0U);
  CHECK(worker.active() == 1U);
  auto second_running = activities.find(second.id_);
  REQUIRE(second_running.has_value());
  REQUIRE(second_running->has_value());
  CHECK((**second_running).status_ == centurion::engine::store::activity_status::running);

  REQUIRE(daemon_scope.request_stop());
  REQUIRE(executor.run_until_idle() > 0U);
  CHECK(daemon_scope.join().failures_.empty());
  REQUIRE(outcome.has_value());
  CHECK(outcome->has_value());
  auto interrupted = activities.find(second.id_);
  REQUIRE(interrupted.has_value());
  REQUIRE(interrupted->has_value());
  CHECK((**interrupted).status_ == centurion::engine::store::activity_status::running);
  auto recovered = activities.recover_expired(worker_time(21));
  REQUIRE(recovered.has_value());
  CHECK(recovered->retryable_ == 1U);
  auto pending_after_shutdown = activities.find(second.id_);
  REQUIRE(pending_after_shutdown.has_value());
  REQUIRE(pending_after_shutdown->has_value());
  CHECK((**pending_after_shutdown).status_ == centurion::engine::store::activity_status::pending);
}
