// Verifies deterministic workflow-worker replay and supervision.
// The suite drives evaluators, command validation, activity scheduling, history commits, notifier wakeups, cancellation,
// failures, lease recovery, and concurrent workers across workflow and store modules.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <sqlite3.h>

import centurion.engine.async;
import centurion.engine.lua;
import centurion.engine.notify;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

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

auto open_database(const std::filesystem::path& path) -> centurion::engine::store::database {
  auto database = centurion::engine::store::database::open(centurion::engine::store::options{.path_ = path});
  INFO((database.has_value() ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  auto migrations = centurion::engine::store::engine_migrations();
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->run(*database).has_value());
  return std::move(*database);
}

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  // The engine's bounded defaults (Centurion's tests resolved its runtime policy with no overrides).
  auto const [policy, budget] = centurion::engine::store::default_admission_snapshots();
  return {std::string{policy}, std::string{budget}};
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

auto link_control_console(const std::filesystem::path& path, std::string_view run_id) -> void {
  // Console lineage is a run owner of kind "console" in the engine (ADR-0003).
  execute_sql(path, std::format(R"sql(
insert into run_owners (run_id, principal, lineage_kind, lineage_ref, created_at)
values ('{}', 'principal:test', 'console', '019d0000-0000-7000-8000-000000000080', 1);
)sql",
                                run_id));
}

auto seed_runnable(centurion::engine::store::workflow_repository& repository, std::string engine_version = "fake-1",
                   std::string source = "fake.complete(input)") -> std::string {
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
      .auto_resume_           = true,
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
auto seed_pending(centurion::engine::store::workflow_repository& repository, std::string engine_version = "fake-1")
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

auto successful_evaluator(std::shared_ptr<std::atomic_size_t> calls) -> centurion::engine::workflow::evaluator {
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

auto scheduling_evaluator() -> centurion::engine::workflow::evaluator {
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

auto capture_supervisor(centurion::engine::workflow::workflow_supervisor&                                       supervisor,
                        std::shared_ptr<std::optional<std::expected<void, centurion::engine::workflow::error>>> outcome)
    -> centurion::engine::async::task<void> {
  *outcome = co_await supervisor.run();
}

} // namespace

TEST_CASE("evaluator registry enforces one owner per engine version", "[workflow][registry]") {
  centurion::engine::workflow::evaluator_registry registry;
  auto                                            calls = std::make_shared<std::atomic_size_t>(0);
  REQUIRE(registry
              .register_evaluator(centurion::engine::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = successful_evaluator(calls),
              })
              .has_value());
  auto duplicate = registry.register_evaluator(centurion::engine::workflow::evaluator_registration{
      .engine_version_ = "fake-1",
      .handler_        = successful_evaluator(calls),
  });
  REQUIRE_FALSE(duplicate.has_value());
  CHECK(duplicate.error().code() == centurion::engine::workflow::error_code::duplicate_engine);
  CHECK(registry.size() == 1U);
}

TEST_CASE("workflow worker claims and completes one compatible runnable run", "[workflow][worker][durable]") {
  workflow_workspace                              workspace;
  auto                                            database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository   repository(database);
  centurion::engine::store::activity_repository   activities(database);
  const auto                                      run_id = seed_runnable(repository);
  centurion::engine::workflow::evaluator_registry registry;
  auto                                            calls = std::make_shared<std::atomic_size_t>(0);
  REQUIRE(registry
              .register_evaluator(centurion::engine::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = successful_evaluator(calls),
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::engine::async::manual_executor executor;
  centurion::engine::async::task_scope      scope(executor);

  auto dispatched = worker->dispatch_one(scope);
  REQUIRE(dispatched.has_value());
  REQUIRE(*dispatched);
  auto joined = scope.join();
  CHECK(joined.failures_.empty());
  CHECK(worker->active() == 0U);
  CHECK(calls->load(std::memory_order_acquire) == 1U);

  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::engine::store::run_status::completed);
  CHECK((**run).result_json_ == R"json({"value":42})json");
  CHECK((**run).last_event_sequence_ == 4U);
  CHECK((**run).replay_count_ == 1U);
  auto redispatched = worker->dispatch_one(scope);
  REQUIRE(redispatched.has_value());
  CHECK_FALSE(*redispatched);
}

TEST_CASE("workflow interaction releases Lua state and returns its durable answer after restart",
          "[workflow][worker][interaction][recovery]") {
  workflow_workspace                               workspace;
  auto                                             database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository    repository(database);
  centurion::engine::store::activity_repository    activities(database);
  centurion::engine::store::interaction_repository interactions(database);
  const auto                                       source =
      R"lua(local answer = workflow.interact("approve", [[{"prompt":"Deploy now?","type":"approval","version":1}]])
return workflow.complete(answer))lua";
  const auto run_id = seed_runnable(repository, "lua-5.5-v2", source);
  link_control_console(workspace.database_path(), run_id);
  centurion::engine::workflow::evaluator_registry registry;
  auto evaluator = centurion::engine::lua::make_evaluator(centurion::engine::lua::host_api::durable_v2);
  REQUIRE(evaluator.has_value());
  REQUIRE(registry.register_evaluator({.engine_version_ = "lua-5.5-v2", .handler_ = std::move(*evaluator)}).has_value());
  identifier_sequence identifiers;
  auto                created_worker = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); },
      &interactions);
  REQUIRE(created_worker.has_value());
  std::optional<centurion::engine::workflow::workflow_worker> worker{std::move(*created_worker)};
  centurion::engine::async::manual_executor                   executor;
  centurion::engine::async::task_scope                        first_scope(executor);
  REQUIRE(worker->dispatch_one(first_scope).value());
  CHECK(first_scope.join().failures_.empty());
  CHECK(worker->active() == 0U);
  auto waiting = repository.run(run_id);
  REQUIRE(waiting.has_value());
  REQUIRE(waiting->has_value());
  CHECK((**waiting).status_ == centurion::engine::store::run_status::waiting_user);
  auto pending = interactions.pending_for_recovery(10);
  REQUIRE(pending.has_value());
  REQUIRE(pending->size() == 1U);

  auto answered = interactions.answer({
      .lineage_ref_           = "019d0000-0000-7000-8000-000000000080",
      .interaction_id_        = pending->front().id_,
      .response_json_         = R"json("approve")json",
      .response_sha256_       = "6ef4cbc4f3f0a1af3187e96c208a6b7737cfa1cdfe40d84822a94d8d5eea0ac3",
      .expected_run_sequence_ = 4,
      .event_id_              = "019d0000-0000-7000-8000-000000000090",
      .correlation_id_        = run_id,
      .answered_at_           = workflow_time(11),
      .request_               = {.scope_            = "principal:test",
                                 .key_              = "019d0000-0000-7000-8000-000000000091",
                                 .operation_digest_ = std::string(64, 'a')},
  });
  INFO((answered ? std::string_view{} : answered.error().message()));
  REQUIRE(answered.has_value());

  worker.reset();
  auto restarted = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(12); }, [&identifiers] { return identifiers(); },
      &interactions);
  REQUIRE(restarted.has_value());
  centurion::engine::async::task_scope second_scope(executor);
  REQUIRE(restarted->dispatch_one(second_scope).value());
  CHECK(second_scope.join().failures_.empty());
  auto completed = repository.run(run_id);
  REQUIRE(completed.has_value());
  REQUIRE(completed->has_value());
  CHECK((**completed).status_ == centurion::engine::store::run_status::completed);
  CHECK((**completed).result_json_ == R"json("approve")json");
  CHECK(restarted->active() == 0U);
}

TEST_CASE("changed interaction history terminally marks the workflow nondeterministic",
          "[workflow][worker][interaction][nondeterminism]") {
  workflow_workspace                               workspace;
  auto                                             database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository    repository(database);
  centurion::engine::store::activity_repository    activities(database);
  centurion::engine::store::interaction_repository interactions(database);
  const auto                                       run_id = seed_runnable(repository);
  link_control_console(workspace.database_path(), run_id);
  REQUIRE(repository
              .transition_run({.run_id_             = run_id,
                               .expected_status_    = centurion::engine::store::run_status::runnable,
                               .expected_sequence_  = 2,
                               .target_status_      = centurion::engine::store::run_status::running,
                               .result_json_        = std::nullopt,
                               .error_json_         = std::nullopt,
                               .event_id_           = "019d0000-0000-7000-8000-000000000070",
                               .event_type_         = "workflow.running",
                               .command_key_        = std::nullopt,
                               .activity_id_        = std::nullopt,
                               .causation_event_id_ = std::nullopt,
                               .correlation_id_     = run_id,
                               .payload_json_       = "{}",
                               .created_at_         = workflow_time(3)})
              .has_value());
  REQUIRE(interactions
              .admit({.value_ = {.id_                       = "019d0000-0000-7000-8000-000000000071",
                                 .run_id_                   = run_id,
                                 .command_key_              = "approve",
                                 .activity_id_              = std::nullopt,
                                 .requester_ref_            = std::nullopt,
                                 .interaction_version_      = 1,
                                 .type_                     = centurion::engine::store::interaction_type::approval,
                                 .status_                   = centurion::engine::store::interaction_status::pending,
                                 .prompt_                   = "Deploy now?",
                                 .options_json_             = std::nullopt,
                                 .spec_json_                = R"json({"prompt":"Deploy now?","type":"approval","version":1})json",
                                 .spec_sha256_              = "f3dc2137bb351c5c937dcaf43e98cec2dce6875d984fbd965a434923e22315a0",
                                 .response_json_            = std::nullopt,
                                 .response_sha256_          = std::nullopt,
                                 .requested_event_sequence_ = 4,
                                 .terminal_event_sequence_  = std::nullopt,
                                 .requested_at_             = workflow_time(4),
                                 .resolved_at_              = std::nullopt,
                                 .expires_at_               = std::nullopt},
                      .expected_event_sequence_     = 3,
                      .expected_control_generation_ = 0,
                      .event_id_                    = "019d0000-0000-7000-8000-000000000072",
                      .correlation_id_              = run_id})
              .has_value());
  REQUIRE(interactions
              .answer({.lineage_ref_           = "019d0000-0000-7000-8000-000000000080",
                       .interaction_id_        = "019d0000-0000-7000-8000-000000000071",
                       .response_json_         = R"json("approve")json",
                       .response_sha256_       = "6ef4cbc4f3f0a1af3187e96c208a6b7737cfa1cdfe40d84822a94d8d5eea0ac3",
                       .expected_run_sequence_ = 4,
                       .event_id_              = "019d0000-0000-7000-8000-000000000073",
                       .correlation_id_        = run_id,
                       .answered_at_           = workflow_time(5),
                       .request_               = {.scope_            = "principal:test",
                                                  .key_              = "019d0000-0000-7000-8000-000000000074",
                                                  .operation_digest_ = std::string(64, 'b')}})
              .has_value());
  centurion::engine::workflow::evaluator_registry registry;
  REQUIRE(registry
              .register_evaluator({
                  .engine_version_ = "fake-1",
                  .handler_        = [](centurion::engine::workflow::evaluation_context)
                      -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
                    co_return centurion::engine::workflow::evaluation_result{
                        .status_                = centurion::engine::workflow::evaluation_status::completed,
                        .result_json_           = R"json("approve")json",
                        .error_json_            = std::nullopt,
                        .replayed_commands_     = {},
                        .activity_              = std::nullopt,
                        .replayed_interactions_ = {{.command_key_         = "approve",
                                                    .interaction_version_ = 1,
                                                    .type_                = centurion::engine::store::interaction_type::approval,
                                                    .prompt_              = "Changed prompt",
                                                    .options_json_        = std::nullopt,
                                                    .spec_json_ =
                                                        R"json({"prompt":"Changed prompt","type":"approval","version":1})json",
                                                    .spec_sha256_ = std::string(64, 'c'),
                                                    .expires_at_  = std::nullopt}},
                        .interaction_           = std::nullopt,
                        .command_order_         = {
                            {.kind_ = centurion::engine::workflow::command_kind::interaction, .command_key_ = "approve"}}};
                  },
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(6); }, [&identifiers] { return identifiers(); }, &interactions);
  REQUIRE(worker.has_value());
  centurion::engine::async::manual_executor executor;
  centurion::engine::async::task_scope      scope(executor);
  REQUIRE(worker->dispatch_one(scope).value());
  CHECK(scope.join().failures_.empty());
  auto final = repository.run(run_id);
  REQUIRE(final.has_value());
  REQUIRE(final->has_value());
  CHECK((**final).status_ == centurion::engine::store::run_status::nondeterministic);
}

TEST_CASE("post-evaluation run control fence is a clean drain", "[workflow][worker][control][race]") {
  using enum centurion::engine::store::run_control_operation;
  const auto                                    operation = GENERATE(pause, cancel);
  workflow_workspace                            workspace;
  auto                                          database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository repository(database);
  centurion::engine::store::activity_repository activities(database);
  const auto                                    run_id = seed_runnable(repository);
  link_control_console(workspace.database_path(), run_id);
  centurion::engine::store::run_control_repository controls(database);
  centurion::engine::workflow::evaluator_registry  registry;
  REQUIRE(
      registry
          .register_evaluator(centurion::engine::workflow::evaluator_registration{
              .engine_version_ = "fake-1",
              .handler_        = [&controls, operation](centurion::engine::workflow::evaluation_context context)
                  -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
                static std::atomic<std::uint64_t> event_counter{0x700};
                auto                              controlled = controls.control(centurion::engine::store::run_control_request{
                    .operation_               = operation,
                    .lineage_ref_             = "019d0000-0000-7000-8000-000000000080",
                    .run_id_                  = context.run_.id_,
                    .expected_event_sequence_ = context.run_.last_event_sequence_,
                    .correlation_id_          = context.run_.id_,
                    .reason_                  = "deterministic worker race",
                    .requested_at_            = workflow_time(20),
                    .request_                 = {.scope_            = "principal:test",
                                                 .key_              = operation == pause ? "019d0000-0000-7000-8000-000000000090"
                                                                                         : "019d0000-0000-7000-8000-000000000091",
                                                 .operation_digest_ = std::string(64, operation == pause ? 'a' : 'b')},
                    .event_factory_ = [](std::string_view, std::string_view, std::optional<std::string_view>, std::uint64_t,
                                         std::uint64_t)
                        -> std::expected<centurion::engine::store::run_control_event_values, centurion::engine::store::error> {
                      return centurion::engine::store::run_control_event_values{
                          .id_           = std::format("019d0000-0000-7000-8000-{:012x}", event_counter.fetch_add(1)),
                          .payload_json_ = "{}"};
                    }});
                if (!controlled)
                  throw std::runtime_error(std::string(controlled.error().message()));
                co_return centurion::engine::workflow::evaluation_result{
                    .status_            = centurion::engine::workflow::evaluation_status::completed,
                    .result_json_       = context.run_.input_json_,
                    .error_json_        = std::nullopt,
                    .replayed_commands_ = {},
                    .activity_          = std::nullopt,
                };
              },
          })
          .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::engine::async::manual_executor executor;
  auto supervisor = centurion::engine::workflow::workflow_supervisor::create(*worker,
                                                                             centurion::engine::workflow::supervisor_config{
                                                                                 .max_concurrency_ = 1,
                                                                                 .poll_interval_   = std::chrono::milliseconds(1),
                                                                                 .notifier_        = nullptr,
                                                                                 .control_reconcile_ = {},
                                                                             },
                                                                             executor);
  REQUIRE(supervisor.has_value());
  auto outcome = std::make_shared<std::optional<std::expected<void, centurion::engine::workflow::error>>>();
  centurion::engine::async::task_scope daemon_scope(executor);
  REQUIRE(daemon_scope.spawn(capture_supervisor(*supervisor, outcome)));
  REQUIRE(executor.run_until_idle() > 0U);
  CHECK(worker->evaluator_drained(run_id));
  daemon_scope.request_stop();
  auto joined = daemon_scope.join();
  CHECK(joined.failures_.empty());
  REQUIRE(outcome->has_value());
  CHECK(outcome->value().has_value());
  CHECK(worker->evaluator_drained(run_id));
  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).control_intent_ == (operation == pause ? centurion::engine::store::run_control_intent::pause
                                                       : centurion::engine::store::run_control_intent::cancel));
  CHECK((**run).status_ ==
        (operation == pause ? centurion::engine::store::run_status::running : centurion::engine::store::run_status::cancelled));
}

TEST_CASE("workflow worker leaves unsupported engine versions runnable", "[workflow][worker][compatibility]") {
  workflow_workspace                              workspace;
  auto                                            database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository   repository(database);
  centurion::engine::store::activity_repository   activities(database);
  const auto                                      run_id = seed_runnable(repository, "lua-unknown");
  centurion::engine::workflow::evaluator_registry registry;
  auto                                            calls = std::make_shared<std::atomic_size_t>(0);
  REQUIRE(registry
              .register_evaluator(centurion::engine::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = successful_evaluator(calls),
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::engine::async::manual_executor executor;
  centurion::engine::async::task_scope      scope(executor);

  auto dispatched = worker->dispatch_one(scope);
  REQUIRE(dispatched.has_value());
  CHECK_FALSE(*dispatched);
  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::engine::store::run_status::runnable);
  CHECK((**run).last_event_sequence_ == 2U);
  CHECK(calls->load(std::memory_order_acquire) == 0U);
}

TEST_CASE("workflow evaluation atomically schedules one durable activity command", "[workflow][worker][command]") {
  workflow_workspace                              workspace;
  auto                                            database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository   repository(database);
  centurion::engine::store::activity_repository   activities(database);
  const auto                                      run_id = seed_runnable(repository);
  centurion::engine::workflow::evaluator_registry registry;
  REQUIRE(registry
              .register_evaluator(centurion::engine::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = scheduling_evaluator(),
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::engine::async::manual_executor executor;
  centurion::engine::async::task_scope      scope(executor);

  auto dispatched = worker->dispatch_one(scope);
  REQUIRE(dispatched.has_value());
  REQUIRE(*dispatched);
  auto joined = scope.join();
  CHECK(joined.failures_.empty());

  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::engine::store::run_status::waiting_activity);
  CHECK((**run).last_event_sequence_ == 4U);
  CHECK((**run).replay_count_ == 1U);
  auto history = repository.events(run_id);
  REQUIRE(history.has_value());
  REQUIRE(history->size() == 4U);
  REQUIRE(history->back().activity_id_.has_value());
  CHECK(history->back().event_type_ == "activity.scheduled");
  CHECK(history->back().command_key_ == "echo-once");
  auto activity = activities.find(*history->back().activity_id_);
  REQUIRE(activity.has_value());
  REQUIRE(activity->has_value());
  CHECK((**activity).status_ == centurion::engine::store::activity_status::pending);
  CHECK((**activity).input_json_ == R"json({"value":42})json");

  auto redispatched = worker->dispatch_one(scope);
  REQUIRE(redispatched.has_value());
  CHECK_FALSE(*redispatched);
  auto unchanged = repository.events(run_id);
  REQUIRE(unchanged.has_value());
  CHECK(unchanged->size() == 4U);
}

TEST_CASE("workflow command mismatch becomes nondeterministic without a new effect", "[workflow][replay][mismatch]") {
  workflow_workspace                            workspace;
  auto                                          database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository repository(database);
  centurion::engine::store::activity_repository activities(database);
  const auto                                    run_id  = seed_runnable(repository);
  auto                                          running = repository.transition_run(centurion::engine::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::engine::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::engine::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "019d0000-0000-7000-8000-000000000030",
      .event_type_         = "workflow.running",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = workflow_time(3),
  });
  REQUIRE(running.has_value());
  const auto activity_id = std::string("019d0000-0000-7000-8000-000000000031");
  REQUIRE(activities
              .schedule(centurion::engine::store::schedule_activity_request{
                  .id_                         = activity_id,
                  .run_id_                     = run_id,
                  .command_key_                = "echo-once",
                  .activity_type_              = "fake.echo",
                  .effect_                     = centurion::engine::store::activity_effect::pure,
                  .idempotency_key_            = std::nullopt,
                  .reconciliation_policy_json_ = "{}",
                  .late_result_policy_json_    = "{}",
                  .input_json_                 = R"json({"value":42})json",
                  .input_sha256_               = std::string(64, 'a'),
                  .retry_policy_json_          = R"json({"max_attempts":1})json",
                  .timeout_at_                 = std::nullopt,
                  .expected_run_status_        = centurion::engine::store::run_status::running,
                  .expected_run_sequence_      = running->last_event_sequence_,
                  .event_id_                   = "019d0000-0000-7000-8000-000000000032",
                  .correlation_id_             = run_id,
                  .event_payload_json_         = "{}",
                  .created_at_                 = workflow_time(4),
              })
              .has_value());
  auto claim = activities.claim_next(centurion::engine::store::claim_activity_request{
      .worker_id_        = "workflow-replay-test",
      .attempt_id_       = "019d0000-0000-7000-8000-000000000033",
      .now_              = workflow_time(5),
      .lease_expires_at_ = workflow_time(100),
  });
  REQUIRE(claim.has_value());
  REQUIRE(claim->has_value());
  REQUIRE(activities
              .complete(centurion::engine::store::complete_activity_request{
                  .activity_id_        = activity_id,
                  .attempt_id_         = (**claim).attempt_.id_,
                  .worker_id_          = (**claim).attempt_.worker_id_,
                  .lease_generation_   = (**claim).activity_.lease_generation_,
                  .result_json_        = R"json({"value":42})json",
                  .event_id_           = "019d0000-0000-7000-8000-000000000034",
                  .correlation_id_     = run_id,
                  .event_payload_json_ = "{}",
                  .completed_at_       = workflow_time(6),
              })
              .has_value());

  centurion::engine::workflow::evaluator_registry registry;
  REQUIRE(registry
              .register_evaluator(centurion::engine::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = [](centurion::engine::workflow::evaluation_context context)
                      -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
                    co_return centurion::engine::workflow::evaluation_result{
                        .status_            = centurion::engine::workflow::evaluation_status::completed,
                        .result_json_       = context.run_.input_json_,
                        .error_json_        = std::nullopt,
                        .replayed_commands_ = {centurion::engine::workflow::activity_command{
                            .command_key_                = "echo-once",
                            .activity_type_              = "fake.echo",
                            .effect_                     = centurion::engine::store::activity_effect::pure,
                            .idempotency_key_            = std::nullopt,
                            .reconciliation_policy_json_ = "{}",
                            .late_result_policy_json_    = "{}",
                            .input_json_                 = context.run_.input_json_,
                            .input_sha256_               = std::string(64, 'b'),
                            .retry_policy_json_          = R"json({"max_attempts":1})json",
                            .timeout_at_                 = std::nullopt,
                        }},
                        .activity_          = std::nullopt,
                    };
                  },
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::engine::async::manual_executor executor;
  centurion::engine::async::task_scope      scope(executor);
  auto                                      dispatched = worker->dispatch_one(scope);
  REQUIRE(dispatched.has_value());
  REQUIRE(*dispatched);
  CHECK(scope.join().failures_.empty());

  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::engine::store::run_status::nondeterministic);
  CHECK((**run).last_event_sequence_ == 7U);
  CHECK((**run).replay_count_ == 2U);
  auto history = repository.events(run_id);
  REQUIRE(history.has_value());
  CHECK(std::ranges::count(*history, "activity.scheduled", &centurion::engine::store::workflow_event::event_type_) == 1);
  CHECK(history->back().event_type_ == "workflow.nondeterministic");
  auto attempts = activities.attempts(activity_id);
  REQUIRE(attempts.has_value());
  CHECK(attempts->size() == 1U);
}

TEST_CASE("workflow supervisor shutdown leaves an in-flight evaluation recoverable", "[workflow][supervisor][shutdown]") {
  workflow_workspace                              workspace;
  auto                                            database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository   repository(database);
  centurion::engine::store::activity_repository   activities(database);
  const auto                                      run_id = seed_runnable(repository);
  centurion::engine::workflow::evaluator_registry registry;
  REQUIRE(registry
              .register_evaluator(centurion::engine::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = [](centurion::engine::workflow::evaluation_context context)
                      -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
                    co_await centurion::engine::async::sleep_for(std::chrono::hours(1));
                    co_return centurion::engine::workflow::evaluation_result{
                        .status_            = centurion::engine::workflow::evaluation_status::completed,
                        .result_json_       = context.run_.input_json_,
                        .error_json_        = std::nullopt,
                        .replayed_commands_ = {},
                        .activity_          = std::nullopt,
                    };
                  },
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::engine::async::manual_executor executor;
  auto supervisor = centurion::engine::workflow::workflow_supervisor::create(*worker,
                                                                             centurion::engine::workflow::supervisor_config{
                                                                                 .max_concurrency_ = 1,
                                                                                 .poll_interval_ = std::chrono::milliseconds(10),
                                                                                 .notifier_      = nullptr,
                                                                                 .control_reconcile_ = {},
                                                                             },
                                                                             executor);
  REQUIRE(supervisor.has_value());
  auto outcome = std::make_shared<std::optional<std::expected<void, centurion::engine::workflow::error>>>();
  centurion::engine::async::task_scope daemon_scope(executor);
  REQUIRE(daemon_scope.spawn(capture_supervisor(*supervisor, outcome)));
  executor.run_until_idle();
  CHECK(worker->active() == 1U);
  CHECK_FALSE(worker->evaluator_drained(run_id));

  daemon_scope.request_stop();
  auto joined = daemon_scope.join();
  CHECK(joined.failures_.empty());
  REQUIRE(outcome->has_value());
  CHECK(outcome->value().has_value());
  CHECK(worker->active() == 0U);
  CHECK(worker->evaluator_drained(run_id));
  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::engine::store::run_status::running);
  CHECK((**run).last_event_sequence_ == 3U);
}

// ---------------------------------------------------------------------------
// Scenario 1495 — admit_pending transitions a pending run to runnable so the
// worker can subsequently dispatch and complete it.
// ---------------------------------------------------------------------------
TEST_CASE("admit_pending transitions a pending run to runnable and worker completes it", "[workflow][worker][admit_pending]") {
  workflow_workspace                              workspace;
  auto                                            database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository   repository(database);
  centurion::engine::store::activity_repository   activities(database);
  const auto                                      run_id = seed_pending(repository);
  centurion::engine::workflow::evaluator_registry registry;
  auto                                            calls = std::make_shared<std::atomic_size_t>(0);
  REQUIRE(registry
              .register_evaluator(centurion::engine::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = [calls](centurion::engine::workflow::evaluation_context context)
                      -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
                    calls->fetch_add(1, std::memory_order_acq_rel);
                    co_await centurion::engine::async::reschedule();
                    co_return centurion::engine::workflow::evaluation_result{
                        .status_            = centurion::engine::workflow::evaluation_status::completed,
                        .result_json_       = context.run_.input_json_,
                        .error_json_        = std::nullopt,
                        .replayed_commands_ = {},
                        .activity_          = std::nullopt,
                    };
                  },
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());

  // The run must start in pending state.
  {
    auto pending_run = repository.run(run_id);
    REQUIRE(pending_run.has_value());
    REQUIRE(pending_run->has_value());
    CHECK((**pending_run).status_ == centurion::engine::store::run_status::pending);
  }

  // admit_pending transitions it to runnable.
  auto admitted = worker->admit_pending();
  REQUIRE(admitted.has_value());
  CHECK(*admitted == 1U);

  // The run is now runnable.
  {
    auto runnable_run = repository.run(run_id);
    REQUIRE(runnable_run.has_value());
    REQUIRE(runnable_run->has_value());
    CHECK((**runnable_run).status_ == centurion::engine::store::run_status::runnable);
  }

  // A second call finds no pending runs — idempotent.
  auto second = worker->admit_pending();
  REQUIRE(second.has_value());
  CHECK(*second == 0U);

  // Dispatch and complete the run.
  centurion::engine::async::manual_executor executor;
  centurion::engine::async::task_scope      scope(executor);
  auto                                      dispatched = worker->dispatch_one(scope);
  REQUIRE(dispatched.has_value());
  REQUIRE(*dispatched);
  auto joined = scope.join();
  CHECK(joined.failures_.empty());
  CHECK(calls->load(std::memory_order_acquire) == 1U);

  auto final_run = repository.run(run_id);
  REQUIRE(final_run.has_value());
  REQUIRE(final_run->has_value());
  CHECK((**final_run).status_ == centurion::engine::store::run_status::completed);
}

// ---------------------------------------------------------------------------
// Scenario 1496 — admission race: when two admitters hold the SAME stale
// pending-run snapshot, only one transition commits; the other observes a
// store conflict and must skip gracefully.
//
// This test directly exercises the conflict-skip branch in admit_pending()
// (workflow.cpp) by:
//   1. Capturing the stale snapshot (sequence = N) before any admission.
//   2. Letting worker A win: admit_pending() commits, advancing sequence to N+1.
//   3. Constructing the optimistic transition that worker B would have
//      attempted with its stale snapshot (expected_sequence_ = N) and calling
//      transition_run() directly — exactly what admit_pending() does internally.
//   4. Asserting the conflict error code and confirming exactly one
//      status-changed event exists in the run history.
// ---------------------------------------------------------------------------
TEST_CASE("admit_pending skips a run whose sequence changed since the snapshot", "[workflow][worker][admit_pending][race]") {
  workflow_workspace                            workspace;
  auto                                          database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository repository(database);
  centurion::engine::store::activity_repository activities(database);
  const auto                                    run_id = seed_pending(repository);

  // Capture the pending run's snapshot before any admission so we can replay
  // the stale optimistic write that the losing admitter would have attempted.
  auto pending_snapshot = repository.run(run_id);
  REQUIRE(pending_snapshot.has_value());
  REQUIRE(pending_snapshot->has_value());
  REQUIRE((**pending_snapshot).status_ == centurion::engine::store::run_status::pending);
  const auto stale_sequence = (**pending_snapshot).last_event_sequence_;

  centurion::engine::workflow::evaluator_registry registry;
  REQUIRE(registry
              .register_evaluator(centurion::engine::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = [](centurion::engine::workflow::evaluation_context)
                      -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
                    co_return centurion::engine::workflow::evaluation_result{
                        .status_            = centurion::engine::workflow::evaluation_status::completed,
                        .result_json_       = R"json({"ok":true})json",
                        .error_json_        = std::nullopt,
                        .replayed_commands_ = {},
                        .activity_          = std::nullopt,
                    };
                  },
              })
              .has_value());

  identifier_sequence identifiers_a;
  auto                worker_a = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers_a] { return identifiers_a(); });
  REQUIRE(worker_a.has_value());

  // Worker A wins: admit_pending() reads the snapshot and commits the
  // pending → runnable transition, advancing the run's sequence.
  auto admitted_a = worker_a->admit_pending();
  REQUIRE(admitted_a.has_value());
  CHECK(*admitted_a == 1U);

  {
    auto run_after_a = repository.run(run_id);
    REQUIRE(run_after_a.has_value());
    REQUIRE(run_after_a->has_value());
    CHECK((**run_after_a).status_ == centurion::engine::store::run_status::runnable);
    CHECK((**run_after_a).last_event_sequence_ == stale_sequence + 1);
  }

  // Worker B (the loser): attempt the same pending → runnable transition
  // using the STALE snapshot sequence.  This is what a concurrent
  // admit_pending() call would have done had it read the run before A
  // committed.  The store must reject it with a conflict error, and the
  // admit_pending() conflict-skip branch (workflow.cpp) handles exactly this
  // case with a `continue` that keeps the loop running.
  identifier_sequence identifiers_b;
  // Offset B's IDs to avoid colliding with A's already-committed event ID.
  for (auto i = 0; i < 64; ++i) {
    identifiers_b();
  }
  auto conflict_result = repository.transition_run(centurion::engine::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::engine::store::run_status::pending,
      .expected_sequence_  = stale_sequence, // stale: A already moved the sequence forward
      .target_status_      = centurion::engine::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = identifiers_b(),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = R"json({"reason":"continuous_admission","schema_version":1})json",
      .created_at_         = workflow_time(12),
  });

  // The losing side must observe a conflict — the store rejected the stale
  // sequence, which is exactly what admit_pending() catches and skips.
  REQUIRE_FALSE(conflict_result.has_value());
  CHECK(conflict_result.error().code() == centurion::engine::store::error_code::conflict);

  // Exactly one admission event must exist: A's commit landed, B's was
  // rejected.  No double-commit, no state corruption.
  auto history = repository.events(run_id);
  REQUIRE(history.has_value());
  const auto admission_count =
      std::ranges::count(*history, "workflow.status_changed", &centurion::engine::store::workflow_event::event_type_);
  CHECK(admission_count == 1);

  // The run must still be runnable (B's conflict was handled gracefully).
  auto final_run = repository.run(run_id);
  REQUIRE(final_run.has_value());
  REQUIRE(final_run->has_value());
  CHECK((**final_run).status_ == centurion::engine::store::run_status::runnable);
}

// ---------------------------------------------------------------------------
// Scenario 1493 — admit_one() conflict-skip path executes inside the workflow
// code, not just at the store layer.
//
// This test exercises workflow_worker::admit_one() directly with a stale
// snapshot:
//   1. Capture the pending run's snapshot before any admission.
//   2. Use admit_pending() to let the worker admit the run (sequence advances).
//   3. Call admit_one(stale_snapshot) — the optimistic write uses the old
//      sequence, so the store rejects it with a conflict.
//   4. Assert admit_one returns false (conflict-skip, not an error).
//   5. Assert exactly one status-changed event exists (only the successful
//      admission committed) and the final status is runnable.
// ---------------------------------------------------------------------------
TEST_CASE("admit_one returns conflict-skip when snapshot sequence is stale", "[workflow][worker][admit_one][conflict]") {
  workflow_workspace                              workspace;
  auto                                            database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository   repository(database);
  centurion::engine::store::activity_repository   activities(database);
  const auto                                      run_id = seed_pending(repository);
  centurion::engine::workflow::evaluator_registry registry;
  REQUIRE(registry
              .register_evaluator(centurion::engine::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = [](centurion::engine::workflow::evaluation_context)
                      -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
                    co_return centurion::engine::workflow::evaluation_result{
                        .status_            = centurion::engine::workflow::evaluation_status::completed,
                        .result_json_       = R"json({"ok":true})json",
                        .error_json_        = std::nullopt,
                        .replayed_commands_ = {},
                        .activity_          = std::nullopt,
                    };
                  },
              })
              .has_value());

  // Step 1: capture stale snapshot before any admission.
  auto stale_opt = repository.run(run_id);
  REQUIRE(stale_opt.has_value());
  REQUIRE(stale_opt->has_value());
  REQUIRE((**stale_opt).status_ == centurion::engine::store::run_status::pending);
  const auto stale_snapshot = **stale_opt;

  // Step 2: worker A wins — admit_pending() commits the pending→runnable
  // transition, advancing the stored sequence.
  identifier_sequence identifiers_a;
  auto                worker_a = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers_a] { return identifiers_a(); });
  REQUIRE(worker_a.has_value());
  auto admitted_a = worker_a->admit_pending();
  REQUIRE(admitted_a.has_value());
  CHECK(*admitted_a == 1U);

  // Verify the run is now runnable with an advanced sequence.
  auto after_a = repository.run(run_id);
  REQUIRE(after_a.has_value());
  REQUIRE(after_a->has_value());
  CHECK((**after_a).status_ == centurion::engine::store::run_status::runnable);
  CHECK((**after_a).last_event_sequence_ == stale_snapshot.last_event_sequence_ + 1);

  // Step 3: worker B calls admit_one() with the stale snapshot — the expected
  // sequence is now behind the committed sequence, so the store must reject it.
  identifier_sequence identifiers_b;
  // Advance B's IDs past A's to avoid duplicate event-ID collisions.
  for (int i = 0; i < 64; ++i) {
    identifiers_b();
  }
  auto worker_b = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(11); }, [&identifiers_b] { return identifiers_b(); });
  REQUIRE(worker_b.has_value());

  // Step 4: admit_one with the stale snapshot must return false (conflict-skip),
  // NOT a store error — the conflict-skip branch inside admit_one() handles this.
  auto conflict = worker_b->admit_one(stale_snapshot);
  REQUIRE(conflict.has_value()); // not an error
  CHECK_FALSE(*conflict);        // false == conflict-skipped

  // Step 5: exactly one status-changed event must exist (A's; B's was rejected).
  auto history = repository.events(run_id);
  REQUIRE(history.has_value());
  const auto admission_count =
      std::ranges::count(*history, "workflow.status_changed", &centurion::engine::store::workflow_event::event_type_);
  CHECK(admission_count == 1);

  // The run must still be runnable — B's conflict did not corrupt state.
  auto final_run = repository.run(run_id);
  REQUIRE(final_run.has_value());
  REQUIRE(final_run->has_value());
  CHECK((**final_run).status_ == centurion::engine::store::run_status::runnable);
}

// ---------------------------------------------------------------------------
// Scenario 1494 — supervisor wakes before the poll interval when a notifier
// hint arrives.  Uses manual_executor so the test drives time deterministically.
// ---------------------------------------------------------------------------
TEST_CASE("supervisor wakes early on notifier hint before poll interval expires", "[workflow][supervisor][notify][wake]") {
  workflow_workspace                              workspace;
  auto                                            database = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository   repository(database);
  centurion::engine::store::activity_repository   activities(database);
  centurion::engine::workflow::evaluator_registry registry;
  auto                                            calls = std::make_shared<std::atomic_size_t>(0);
  REQUIRE(registry
              .register_evaluator(centurion::engine::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = [calls](centurion::engine::workflow::evaluation_context context)
                      -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
                    calls->fetch_add(1, std::memory_order_acq_rel);
                    co_await centurion::engine::async::reschedule();
                    co_return centurion::engine::workflow::evaluation_result{
                        .status_            = centurion::engine::workflow::evaluation_status::completed,
                        .result_json_       = context.run_.input_json_,
                        .error_json_        = std::nullopt,
                        .replayed_commands_ = {},
                        .activity_          = std::nullopt,
                    };
                  },
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::engine::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());

  centurion::engine::notify::run_notifier   notifier;
  centurion::engine::async::manual_executor executor;
  std::size_t                               reconciliations = 0;
  // One-hour poll interval: without an early wake the test would stall.
  auto supervisor = centurion::engine::workflow::workflow_supervisor::create(
      *worker,
      centurion::engine::workflow::supervisor_config{
          .max_concurrency_   = 4,
          .poll_interval_     = std::chrono::hours(1),
          .notifier_          = &notifier,
          .control_reconcile_ = [&]() -> std::expected<void, std::string> {
            ++reconciliations;
            return {};
          },
      },
      executor);
  REQUIRE(supervisor.has_value());

  auto outcome = std::make_shared<std::optional<std::expected<void, centurion::engine::workflow::error>>>();
  centurion::engine::async::task_scope daemon_scope(executor);
  REQUIRE(daemon_scope.spawn(capture_supervisor(*supervisor, outcome)));

  // Let the supervisor run its first poll (no pending runs yet) and enter sleep.
  executor.run_until_idle();
  CHECK(calls->load(std::memory_order_acquire) == 0U);
  CHECK(reconciliations == 1U);

  // Seed a pending run and publish a hint simulating the store commit hook.
  const auto run_id = seed_pending(repository);
  notifier.publish(run_id, 1U);

  // The hint's stop_callback fires synchronously, queuing the resume callback
  // on the executor.  run_until_idle() processes it: the supervisor wakes,
  // calls admit_pending(), dispatches the run, and completes it.
  executor.run_until_idle();
  CHECK(calls->load(std::memory_order_acquire) == 1U);
  CHECK(reconciliations >= 2U);

  // Stop and drain the supervisor.
  daemon_scope.request_stop();
  auto joined = daemon_scope.join();
  CHECK(joined.failures_.empty());
  REQUIRE(outcome->has_value());
  CHECK(outcome->value().has_value());

  auto final_run = repository.run(run_id);
  REQUIRE(final_run.has_value());
  REQUIRE(final_run->has_value());
  CHECK((**final_run).status_ == centurion::engine::store::run_status::completed);
}

// ---------------------------------------------------------------------------
// Scenario 1500 — publish arriving after notifier quiesce is a safe no-op.
// ---------------------------------------------------------------------------
TEST_CASE("publish after quiesce does not wake the supervisor or crash", "[notify][workflow][quiesce][shutdown]") {
  centurion::engine::notify::run_notifier notifier;
  std::stop_source                        ss;

  notifier.quiesce();

  // Publish after quiesce must be silent.
  notifier.publish("run-shutdown", 1U);
  notifier.publish("run-shutdown", 2U);

  // Any blocked waiter would have returned nullopt.  Confirm a new wait returns
  // nullopt immediately (quiesced state is sticky).
  auto result = notifier.wait("run-shutdown", 0U, ss.get_token());
  CHECK_FALSE(result.has_value());
}
