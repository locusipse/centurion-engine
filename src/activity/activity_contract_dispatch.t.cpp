// Verifies that durable dispatch resolves an activity's recorded implementation contract exactly.
// The suite covers reopening a run against its pinned contract, refusing dispatch when the recorded contract is
// absent or incompatible, and refusing to let a legacy contract-less activity adopt a registered extension
// contract. Every refusal is asserted to leave the attempt undispatched and the handler uninvoked.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.store;
import std;

namespace {

class contract_workspace {
  std::filesystem::path _path;

public:
  contract_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-contract-dispatch-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~contract_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  contract_workspace(const contract_workspace&)                    = delete;
  auto operator=(const contract_workspace&) -> contract_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto contract_time(std::int64_t offset = 0) -> centurion::engine::store::timestamp {
  return centurion::engine::store::timestamp(std::chrono::milliseconds(1'780'000'000'000 + offset));
}

auto contract_uuid(std::uint64_t value) -> std::string {
  return std::format("019c0000-0000-7000-8000-{:012x}", value);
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

auto shipping_contract(std::string digest = std::string(64, 'a')) -> centurion::engine::store::activity_contract_identity {
  return centurion::engine::store::activity_contract_identity{
      .namespace_                  = "acme",
      .name_                       = "ship",
      .version_                    = 2,
      .qualified_name_             = "acme.ship@2",
      .input_schema_digest_        = std::move(digest),
      .result_schema_digest_       = std::string(64, 'b'),
      .result_nullable_            = false,
      .effect_                     = centurion::engine::store::activity_effect::pure,
      .required_capabilities_json_ = R"json(["network.outbound"])json",
      .max_concurrent_attempts_    = 2,
  };
}

auto record_contract(centurion::engine::store::activity_repository&       activities,
                     centurion::engine::store::activity_contract_identity identity, std::uint64_t id)
    -> centurion::engine::store::activity_contract {
  auto recorded = activities.record_contract(centurion::engine::store::record_activity_contract_request{
      .id_ = contract_uuid(id), .identity_ = std::move(identity), .recorded_at_ = contract_time()});
  INFO((recorded.has_value() ? std::string_view{} : recorded.error().message()));
  REQUIRE(recorded.has_value());
  return std::move(*recorded);
}

auto prepare_running_workflow(centurion::engine::store::workflow_repository& workflows, const std::string& run_id,
                              std::uint64_t event_base, bool insert_definition, bool granted = true)
    -> centurion::engine::store::workflow_run {
  if (insert_definition) {
    REQUIRE(workflows
                .insert_definition(centurion::engine::store::workflow_definition{
                    .id_                    = contract_uuid(1),
                    .name_                  = "contract-dispatch-tests",
                    .version_               = 1,
                    .source_                = "return worker.run()\n",
                    .source_sha256_         = std::string(64, 'a'),
                    .lua_version_           = "5.5",
                    .engine_version_        = "1",
                    .capabilities_json_     = "{}",
                    .default_policy_json_   = "{}",
                    .origin_                = centurion::engine::store::workflow_origin::builtin,
                    .created_by_session_id_ = std::nullopt,
                    .created_at_            = contract_time(),
                })
                .has_value());
  }
  auto created = workflows.create_run(centurion::engine::store::new_workflow_run{
      .id_                    = run_id,
      .definition_id_         = contract_uuid(1),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = contract_uuid(event_base),
      .correlation_id_        = run_id,
      .started_payload_json_  = "{}",
      .created_at_            = contract_time(1),
      // The shipping contract requires network.outbound, a grant the run must hold (ADR-0030 §5).
      .grants_ = granted ? std::vector<centurion::engine::store::capability_grant>{{.capability_ = "network.outbound"}}
                         : std::vector<centurion::engine::store::capability_grant>{},
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
  for (const auto& [from, to, offset] :
       std::array{std::tuple{centurion::engine::store::run_status::pending, centurion::engine::store::run_status::runnable, 1},
                  std::tuple{centurion::engine::store::run_status::runnable, centurion::engine::store::run_status::running, 2}}) {
    auto moved = workflows.transition_run(centurion::engine::store::run_transition{
        .run_id_             = run_id,
        .expected_status_    = from,
        .expected_sequence_  = static_cast<std::uint64_t>(offset),
        .target_status_      = to,
        .result_json_        = std::nullopt,
        .error_json_         = std::nullopt,
        .event_id_           = contract_uuid(event_base + static_cast<std::uint64_t>(offset)),
        .event_type_         = "workflow.status_changed",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run_id,
        .payload_json_       = "{}",
        .created_at_         = contract_time(1 + offset),
    });
    INFO((moved.has_value() ? std::string_view{} : moved.error().message()));
    REQUIRE(moved.has_value());
    if (to == centurion::engine::store::run_status::running) {
      return std::move(*moved);
    }
  }
  FAIL("workflow run did not reach running");
  return {};
}

auto schedule_pinned(centurion::engine::store::activity_repository& activities, const centurion::engine::store::workflow_run& run,
                     std::uint64_t activity_id, std::string activity_type, std::optional<std::string> contract_id,
                     std::uint64_t event_id) -> centurion::engine::store::activity {
  auto scheduled = activities.schedule(centurion::engine::store::schedule_activity_request{
      .id_                         = contract_uuid(activity_id),
      .run_id_                     = run.id_,
      .command_key_                = "contract-command",
      .activity_type_              = std::move(activity_type),
      .effect_                     = centurion::engine::store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"value":42})json",
      .input_sha256_               = std::string(64, 'b'),
      .retry_policy_json_          = R"json({"max_attempts":1})json",
      .timeout_at_                 = std::nullopt,
      .expected_run_status_        = centurion::engine::store::run_status::running,
      .expected_run_sequence_      = run.last_event_sequence_,
      .event_id_                   = contract_uuid(event_id),
      .correlation_id_             = run.id_,
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = contract_time(4),
      .contract_id_                = std::move(contract_id),
  });
  INFO((scheduled.has_value() ? std::string_view{} : scheduled.error().message()));
  REQUIRE(scheduled.has_value());
  return std::move(*scheduled);
}

auto counting_handler(std::shared_ptr<std::size_t> invocations)
    -> centurion::engine::async::task<centurion::engine::activity::execution_result> {
  ++*invocations;
  co_await centurion::engine::async::sleep_for(std::chrono::milliseconds(0));
  co_return centurion::engine::activity::execution_result{
      .status_        = centurion::engine::activity::execution_status::succeeded,
      .result_json_   = R"json({"shipped":true})json",
      .error_class_   = {},
      .error_message_ = {},
      .error_json_    = std::nullopt,
      .retry_after_   = std::nullopt,
  };
}

auto register_contract_handler(centurion::engine::activity::activity_registry& registry, std::string type,
                               std::optional<centurion::engine::store::activity_contract_identity> contract,
                               std::shared_ptr<std::size_t>                                        invocations) -> void {
  auto registered = registry.register_activity(centurion::engine::activity::activity_registration{
      .activity_type_ = std::move(type),
      .effect_        = centurion::engine::store::activity_effect::pure,
      .handler_       = [invocations](centurion::engine::activity::activity_context) { return counting_handler(invocations); },
      .contract_      = std::move(contract),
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
    return contract_uuid(_next++);
  }
};

auto make_worker(centurion::engine::store::activity_repository&  activities,
                 centurion::engine::activity::activity_registry& registry, centurion::engine::async::manual_executor& executor,
                 deterministic_ids& ids, std::function<std::vector<std::string>()> resolvable)
    -> centurion::engine::activity::activity_worker {
  auto worker = centurion::engine::activity::activity_worker::create(
      activities, registry,
      centurion::engine::activity::worker_config{
          .worker_id_            = "contract-worker",
          .lease_duration_       = std::chrono::milliseconds(10),
          .heartbeat_interval_   = std::chrono::milliseconds(3),
          .resolvable_contracts_ = std::move(resolvable),
      },
      [&executor] {
        return contract_time() + std::chrono::duration_cast<std::chrono::milliseconds>(executor.now().time_since_epoch());
      },
      [&ids] { return ids(); });
  INFO((worker.has_value() ? std::string_view{} : worker.error().message()));
  REQUIRE(worker.has_value());
  return std::move(*worker);
}

auto only_attempt(centurion::engine::store::activity_repository& activities, const std::string& activity_id)
    -> std::vector<centurion::engine::store::activity_attempt> {
  auto attempts = activities.attempts(activity_id);
  INFO((attempts.has_value() ? std::string_view{} : attempts.error().message()));
  REQUIRE(attempts.has_value());
  return std::move(*attempts);
}

} // namespace

TEST_CASE("a reopened run resolves its recorded contract and reuses the committed result", "[activity][contract][SCN-2656]") {
  contract_workspace                            workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run      = prepare_running_workflow(workflows, contract_uuid(0x10), 0x20, true);
  const auto                                    contract = record_contract(activities, shipping_contract(), 0x30);
  auto pinned = schedule_pinned(activities, run, 0x40, "acme.ship@2", contract.id_, 0x50);

  auto                                           first_invocations = std::make_shared<std::size_t>(0);
  centurion::engine::activity::activity_registry first_registry;
  register_contract_handler(first_registry, "acme.ship@2", shipping_contract(), first_invocations);
  centurion::engine::async::manual_executor first_executor;
  deterministic_ids                         first_ids(0x60);
  auto                                      first_worker =
      make_worker(activities, first_registry, first_executor, first_ids, [id = contract.id_] { return std::vector{id}; });
  centurion::engine::async::task_scope first_scope(first_executor);
  REQUIRE(first_worker.dispatch_one(first_scope).value());
  REQUIRE(first_executor.run_until_idle() > 0U);

  auto completed = activities.find(pinned.id_);
  REQUIRE(completed.has_value());
  REQUIRE(completed->has_value());
  CHECK((**completed).status_ == centurion::engine::store::activity_status::completed);
  CHECK((**completed).result_json_ == R"json({"shipped":true})json");
  CHECK((**completed).contract_id_ == contract.id_);
  CHECK(*first_invocations == 1U);

  // Reopening the run in a second host must resolve the same recorded contract and consume the durable
  // result instead of dispatching the implementation again.
  auto second_invocations = std::make_shared<std::size_t>(0);
  auto reopened           = activities.find_contract(*(**completed).contract_id_);
  REQUIRE(reopened.has_value());
  REQUIRE(reopened->has_value());
  CHECK((**reopened).identity_ == shipping_contract());

  centurion::engine::activity::activity_registry second_registry;
  register_contract_handler(second_registry, "acme.ship@2", shipping_contract(), second_invocations);
  centurion::engine::async::manual_executor second_executor;
  deterministic_ids                         second_ids(0x80);
  auto                                      second_worker =
      make_worker(activities, second_registry, second_executor, second_ids, [id = contract.id_] { return std::vector{id}; });
  centurion::engine::async::task_scope second_scope(second_executor);
  CHECK_FALSE(second_worker.dispatch_one(second_scope).value());
  CHECK(*second_invocations == 0U);
  auto replayed = activities.find(pinned.id_);
  REQUIRE(replayed.has_value());
  REQUIRE(replayed->has_value());
  CHECK((**replayed).result_json_ == R"json({"shipped":true})json");
  CHECK(only_attempt(activities, pinned.id_).size() == 1U);
}

TEST_CASE("an absent recorded contract is never claimed while an unrelated compatible run proceeds",
          "[activity][contract][SCN-2657]") {
  contract_workspace                            workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto blocked_run    = prepare_running_workflow(workflows, contract_uuid(0x10), 0x20, true);
  auto compatible_run = prepare_running_workflow(workflows, contract_uuid(0x11), 0x28, false);

  auto absent_identity            = shipping_contract();
  absent_identity.version_        = 9;
  absent_identity.qualified_name_ = "acme.ship@9";
  const auto absent               = record_contract(activities, absent_identity, 0x30);
  const auto compatible           = record_contract(activities, shipping_contract(), 0x31);
  auto       stranded             = schedule_pinned(activities, blocked_run, 0x40, "acme.ship@9", absent.id_, 0x50);
  auto       runnable             = schedule_pinned(activities, compatible_run, 0x41, "acme.ship@2", compatible.id_, 0x51);

  auto                                           invocations = std::make_shared<std::size_t>(0);
  centurion::engine::activity::activity_registry registry;
  register_contract_handler(registry, "acme.ship@2", shipping_contract(), invocations);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x60);
  auto worker = make_worker(activities, registry, executor, ids, [id = compatible.id_] { return std::vector{id}; });
  centurion::engine::async::task_scope scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  CHECK_FALSE(worker.dispatch_one(scope).value());
  CHECK(*invocations == 1U);

  auto proceeded = activities.find(runnable.id_);
  REQUIRE(proceeded.has_value());
  CHECK((**proceeded).status_ == centurion::engine::store::activity_status::completed);

  // The stranded activity keeps its durable intent: no attempt, no lease, no effect.
  auto untouched = activities.find(stranded.id_);
  REQUIRE(untouched.has_value());
  CHECK((**untouched).status_ == centurion::engine::store::activity_status::pending);
  CHECK((**untouched).attempt_count_ == 0U);
  CHECK_FALSE((**untouched).lease_owner_.has_value());
  CHECK(only_attempt(activities, stranded.id_).empty());

  auto unavailable = activities.unavailable_contracts({compatible.id_});
  REQUIRE(unavailable.has_value());
  REQUIRE(unavailable->size() == 1U);
  CHECK(unavailable->front().contract_.id_ == absent.id_);
  CHECK(unavailable->front().contract_.identity_.qualified_name_ == "acme.ship@9");
  CHECK(unavailable->front().blocked_activities_ == 1U);
  CHECK(unavailable->front().blocked_runs_ == 1U);
}

TEST_CASE("a claimed activity whose recorded digest differs refuses dispatch without an effect",
          "[activity][contract][SCN-2657]") {
  contract_workspace                            workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, contract_uuid(0x10), 0x20, true);
  const auto recorded                               = record_contract(activities, shipping_contract(std::string(64, 'a')), 0x30);
  auto       pinned                                 = schedule_pinned(activities, run, 0x40, "acme.ship@2", recorded.id_, 0x50);

  // The live implementation kept the name and effect but changed its input schema, so it is a different
  // contract than the one this activity recorded.
  auto                                           invocations = std::make_shared<std::size_t>(0);
  centurion::engine::activity::activity_registry registry;
  register_contract_handler(registry, "acme.ship@2", shipping_contract(std::string(64, 'c')), invocations);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x60);
  // A host that lists the recorded row as resolvable although its registration differs: the claim takes
  // it (ADR-0010 filters on the list), and the worker's own contract check is what refuses it.
  auto worker = make_worker(activities, registry, executor, ids, [id = recorded.id_] { return std::vector{id}; });
  centurion::engine::async::task_scope scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  CHECK(*invocations == 0U);

  const auto attempts = only_attempt(activities, pinned.id_);
  REQUIRE(attempts.size() == 1U);
  CHECK(attempts.front().dispatch_ == centurion::engine::store::dispatch_state::not_dispatched);
  REQUIRE(attempts.front().error_class_.has_value());
  CHECK(*attempts.front().error_class_ == "unavailable_contract");
  auto refused = activities.find(pinned.id_);
  REQUIRE(refused.has_value());
  CHECK((**refused).status_ != centurion::engine::store::activity_status::completed);
}

TEST_CASE("a legacy activity never adopts a registered extension contract", "[activity][contract][SCN-2658]") {
  contract_workspace                            workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, contract_uuid(0x10), 0x20, true);
  auto legacy                                       = schedule_pinned(activities, run, 0x40, "acme.ship@2", std::nullopt, 0x50);

  auto                                           invocations = std::make_shared<std::size_t>(0);
  centurion::engine::activity::activity_registry registry;
  register_contract_handler(registry, "acme.ship@2", shipping_contract(), invocations);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x60);
  auto                                      worker = make_worker(activities, registry, executor, ids, {});
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  CHECK(*invocations == 0U);
  const auto attempts = only_attempt(activities, legacy.id_);
  REQUIRE(attempts.size() == 1U);
  CHECK(attempts.front().dispatch_ == centurion::engine::store::dispatch_state::not_dispatched);
  REQUIRE(attempts.front().error_class_.has_value());
  CHECK(*attempts.front().error_class_ == "unavailable_contract");
}

TEST_CASE("a pinned activity is never served by a contract-less registration", "[activity][contract][SCN-2658]") {
  contract_workspace                            workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run      = prepare_running_workflow(workflows, contract_uuid(0x10), 0x20, true);
  const auto                                    recorded = record_contract(activities, shipping_contract(), 0x30);
  auto pinned = schedule_pinned(activities, run, 0x40, "acme.ship@2", recorded.id_, 0x50);

  auto                                           invocations = std::make_shared<std::size_t>(0);
  centurion::engine::activity::activity_registry registry;
  register_contract_handler(registry, "acme.ship@2", std::nullopt, invocations);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x60);
  // As above: the host lists the row, so only the worker's contract check stands between it and the handler.
  auto worker = make_worker(activities, registry, executor, ids, [id = recorded.id_] { return std::vector{id}; });
  centurion::engine::async::task_scope scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  CHECK(*invocations == 0U);
  const auto attempts = only_attempt(activities, pinned.id_);
  REQUIRE(attempts.size() == 1U);
  CHECK(attempts.front().dispatch_ == centurion::engine::store::dispatch_state::not_dispatched);
}

TEST_CASE("a pinned activity stays pending for a worker that cannot resolve its contract", "[activity][contract][served]") {
  contract_workspace                            workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run      = prepare_running_workflow(workflows, contract_uuid(0x10), 0x20, true);
  const auto                                    recorded = record_contract(activities, shipping_contract(), 0x30);
  auto pinned = schedule_pinned(activities, run, 0x40, "acme.ship@2", recorded.id_, 0x50);

  // The type is registered, but this host resolves no contract rows: before ADR-0010 it claimed the
  // activity and refused it; now it leaves it for a host that resolves the contract.
  auto                                           invocations = std::make_shared<std::size_t>(0);
  centurion::engine::activity::activity_registry registry;
  register_contract_handler(registry, "acme.ship@2", shipping_contract(), invocations);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x60);
  auto                                      worker = make_worker(activities, registry, executor, ids, {});
  centurion::engine::async::task_scope      scope(executor);

  CHECK_FALSE(worker.dispatch_one(scope).value());
  CHECK(*invocations == 0U);
  CHECK(only_attempt(activities, pinned.id_).empty());
  auto untouched = activities.find(pinned.id_);
  REQUIRE(untouched.has_value());
  CHECK((**untouched).status_ == centurion::engine::store::activity_status::pending);
}

TEST_CASE("a contract's required capability the run holds no grant for fails the attempt unrun (ADR-0030 §5)",
          "[activity][contract][grant]") {
  contract_workspace                            workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, contract_uuid(0x10), 0x20, true, false);
  const auto                                    contract = record_contract(activities, shipping_contract(), 0x30);
  auto pinned = schedule_pinned(activities, run, 0x40, "acme.ship@2", contract.id_, 0x50);
  CHECK(activities.missing_grants(pinned.id_).value() == std::vector<std::string>{"network.outbound"});

  auto                                           invocations = std::make_shared<std::size_t>(0);
  centurion::engine::activity::activity_registry registry;
  register_contract_handler(registry, "acme.ship@2", shipping_contract(), invocations);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x60);
  auto worker = make_worker(activities, registry, executor, ids, [id = contract.id_] { return std::vector{id}; });
  centurion::engine::async::task_scope scope(executor);
  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);

  CHECK(*invocations == 0U);
  auto failed = activities.find(pinned.id_);
  REQUIRE(failed.has_value());
  REQUIRE(failed->has_value());
  CHECK((**failed).status_ == centurion::engine::store::activity_status::failed);
  REQUIRE((**failed).error_json_.has_value());
  CHECK((**failed).error_json_->find(R"("code":"capability_not_granted")") != std::string::npos);
  CHECK((**failed).error_json_->find(R"("capabilities":["network.outbound"])") != std::string::npos);
  CHECK((**failed).error_json_->find(R"("retryable":false)") != std::string::npos);
}
