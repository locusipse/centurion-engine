// Verifies durable activity-worker execution and recovery semantics.
// The suite exercises claim fencing, handler completion, failure mapping, cancellation, heartbeat, and restart behavior
// across `centurion.engine.activity`, `centurion.engine.async`, and the activity repository.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <sqlite3.h>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.store;
import std;

#include "activity_testing.hpp"

using namespace centurion::engine::activity::testing;

namespace {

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

TEST_CASE("a handler result larger than its reservation fails the activity instead of the worker", "[activity][worker][budget]") {
  // The store refuses a completion over its bounded reservation. The worker turns that into a
  // classified failure of this activity, settled like any failure, rather than a store error that stops it.
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(
      workflows, "019b0000-0000-7000-8000-0000000000e0", 0xe1U, true,
      R"json({"activity_concurrency":1,"attempt_ceiling":16,"evidence_bytes":1,"input_bytes":1048576,"result_bytes":1,"run_deadline_ms":1800000})json",
      R"json({"fingerprint":"06affa5ba27d0fcc2a7b6380d2b952b7105dd5d503c1062da989a0ca49981b8d","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-0000000000e1", "oversized-result",
                                     centurion::engine::store::activity_effect::pure, "019b0000-0000-7000-8000-0000000000e6");
  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "oversized-result", centurion::engine::store::activity_effect::pure, std::chrono::milliseconds(0),
                centurion::engine::activity::execution_result{
                    .status_        = centurion::engine::activity::execution_status::succeeded,
                    .result_json_   = "12345",
                    .error_class_   = {},
                    .error_message_ = {},
                    .error_json_    = std::nullopt,
                    .retry_after_   = std::nullopt,
                });
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0xe7U);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  CHECK(scope.join().failures_.empty());
  auto failed = activities.find(scheduled.id_);
  REQUIRE(failed.has_value());
  REQUIRE(failed->has_value());
  CHECK((**failed).status_ == centurion::engine::store::activity_status::failed);
  CHECK((**failed).error_json_.value_or("").contains("result_exceeds_reservation"));
  auto budget = activities.resource_budget(run.root_run_id_);
  REQUIRE(budget.has_value());
  REQUIRE(budget->has_value());
  CHECK((**budget).result_bytes_used_ == 0U);
  CHECK((**budget).settled_attempts_ == 1U);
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
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);
  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  scope.request_stop();
  auto joined = scope.join();
  CHECK(joined.failures_.empty());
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

TEST_CASE("a worker leaves an activity it does not serve pending", "[activity][worker][registry][served]") {
  // The worker used to claim this and failed it as unregistered_activity.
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

  CHECK_FALSE(worker.dispatch_one(scope).value());
  auto untouched = activities.find(scheduled.id_);
  REQUIRE(untouched.has_value());
  REQUIRE(untouched->has_value());
  CHECK((**untouched).status_ == centurion::engine::store::activity_status::pending);
  CHECK((**untouched).attempt_count_ == 0U);
  auto events = workflows.events(run.id_);
  REQUIRE(events.has_value());
  CHECK(events->back().event_type_ == "activity.scheduled");
}

TEST_CASE("a worker leaves an activity whose effect its registration does not declare", "[activity][worker][registry][served]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000230");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000240", "fake.effect",
                                     centurion::engine::store::activity_effect::idempotent);

  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "fake.effect", centurion::engine::store::activity_effect::pure, std::chrono::milliseconds(0),
                centurion::engine::activity::execution_result{
                    .status_        = centurion::engine::activity::execution_status::succeeded,
                    .result_json_   = "{}",
                    .error_class_   = {},
                    .error_message_ = {},
                    .error_json_    = std::nullopt,
                    .retry_after_   = std::nullopt,
                });
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(320);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);

  CHECK_FALSE(worker.dispatch_one(scope).value());
  auto untouched = activities.find(scheduled.id_);
  REQUIRE(untouched.has_value());
  REQUIRE(untouched->has_value());
  CHECK((**untouched).status_ == centurion::engine::store::activity_status::pending);
}

TEST_CASE("two workers on one database each take only the activities they serve", "[activity][worker][registry][served]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto first_run  = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000250");
  auto second_run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000260", 40, false);
  auto mine       = schedule_activity(activities, first_run, "019b0000-0000-7000-8000-000000000270", "fake.mine",
                                      centurion::engine::store::activity_effect::pure);
  auto theirs     = schedule_activity(activities, second_run, "019b0000-0000-7000-8000-000000000280", "fake.theirs",
                                      centurion::engine::store::activity_effect::pure, worker_id(50));

  auto const done = centurion::engine::activity::execution_result{
      .status_        = centurion::engine::activity::execution_status::succeeded,
      .result_json_   = "{}",
      .error_class_   = {},
      .error_message_ = {},
      .error_json_    = std::nullopt,
      .retry_after_   = std::nullopt,
  };
  centurion::engine::activity::activity_registry my_registry;
  register_fake(my_registry, "fake.mine", centurion::engine::store::activity_effect::pure, std::chrono::milliseconds(0), done);
  centurion::engine::activity::activity_registry their_registry;
  register_fake(their_registry, "fake.theirs", centurion::engine::store::activity_effect::pure, std::chrono::milliseconds(0),
                done);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         my_ids(340);
  deterministic_ids                         their_ids(360);
  auto                                      me   = make_worker(activities, my_registry, executor, my_ids);
  auto                                      them = make_worker(activities, their_registry, executor, their_ids);
  centurion::engine::async::task_scope      scope(executor);

  // Each worker claims exactly once, and only its own type, whichever was scheduled first.
  CHECK(me.dispatch_one(scope).value());
  CHECK_FALSE(me.dispatch_one(scope).value());
  CHECK(them.dispatch_one(scope).value());
  executor.run_until_idle();
  for (auto const& id : {mine.id_, theirs.id_}) {
    auto finished = activities.find(id);
    REQUIRE(finished.has_value());
    REQUIRE(finished->has_value());
    CHECK((**finished).status_ == centurion::engine::store::activity_status::completed);
  }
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

namespace {

/// Registers a handler that records its attempt's dispatch state as it starts, then fails retryably.
auto register_observing(centurion::engine::activity::activity_registry& registry,
                        centurion::engine::store::activity_repository& activities, std::string type,
                        centurion::engine::store::activity_effect effect, bool intent_before_effect,
                        std::shared_ptr<std::optional<centurion::engine::store::dispatch_state>> seen) -> void {
  auto registered = registry.register_activity(centurion::engine::activity::activity_registration{
      .activity_type_ = std::move(type),
      .effect_        = effect,
      .handler_       = [&activities, seen](centurion::engine::activity::activity_context context)
          -> centurion::engine::async::task<centurion::engine::activity::execution_result> {
        auto attempts = activities.attempts(context.claim_.activity_.id_);
        if (attempts && !attempts->empty()) {
          *seen = attempts->back().dispatch_;
        }
        co_return centurion::engine::activity::execution_result{
            .status_        = centurion::engine::activity::execution_status::failed,
            .result_json_   = std::nullopt,
            .error_class_   = "unavailable",
            .error_message_ = "the relay refused the connection before anything was sent",
            .error_json_    = R"json({"code":"unavailable","retryable":true})json",
            .retry_after_   = std::chrono::milliseconds(5),
        };
      },
      .intent_before_effect_ = intent_before_effect,
  });
  INFO((registered.has_value() ? std::string_view{} : registered.error().message()));
  REQUIRE(registered.has_value());
}

} // namespace

TEST_CASE("a handler that declares its intent first runs undispatched, and its failure before the intent retries",
          "[activity][worker][dispatch]") {
  namespace st = centurion::engine::store;
  struct shape {
    st::activity_effect effect_;
    bool                declared_;
    st::dispatch_state  seen_;
    st::activity_status settled_;
  };
  // Declared and non-repeatable: undispatched, so a failure before the intent retries. Undeclared: dispatched,
  // so the same failure parks. `idempotent` is dispatched either way, and retries because repeating it is safe.
  auto const [effect, declared, expected_seen, expected_status] = GENERATE(
      shape{st::activity_effect::at_most_once, true, st::dispatch_state::not_dispatched, st::activity_status::waiting_retry},
      shape{st::activity_effect::at_most_once, false, st::dispatch_state::dispatched,
            st::activity_status::reconciliation_required},
      shape{st::activity_effect::idempotent, true, st::dispatch_state::dispatched, st::activity_status::waiting_retry});
  CAPTURE(declared);
  worker_workspace        workspace;
  auto                    connection = open_database(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  auto                    run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000310");
  auto scheduled              = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000320", "fake.send", effect);

  centurion::engine::activity::activity_registry registry;
  auto                                           seen = std::make_shared<std::optional<st::dispatch_state>>();
  register_observing(registry, activities, "fake.send", effect, declared, seen);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(400);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);
  REQUIRE(worker.dispatch_one(scope).value());
  executor.run_until_idle();
  auto joined = scope.join();
  CHECK(joined.failures_.empty());

  CHECK(*seen == std::optional{expected_seen});
  auto settled = activities.find(scheduled.id_);
  REQUIRE(settled.has_value());
  REQUIRE(settled->has_value());
  CHECK((**settled).status_ == expected_status);
}

TEST_CASE("a registration's capacity decides whether its type is served, and caps its running attempts", "[activity][capacity]") {
  namespace act = centurion::engine::activity;
  namespace st  = centurion::engine::store;
  act::activity_registry registry;
  auto                   capacity = std::make_shared<std::atomic_size_t>(0);
  auto const add = [&registry](std::string type, std::optional<std::size_t> limit, std::function<std::size_t()> capacity_of) {
    REQUIRE(registry
                .register_activity(act::activity_registration{
                    .activity_type_ = std::move(type),
                    .effect_        = st::activity_effect::pure,
                    .handler_       = [](act::activity_context) -> centurion::engine::async::task<act::execution_result> {
                      co_return act::execution_result{.status_        = act::execution_status::abandoned,
                                                      .result_json_   = std::nullopt,
                                                      .error_class_   = {},
                                                      .error_message_ = {},
                                                      .error_json_    = std::nullopt,
                                                      .retry_after_   = std::nullopt};
                    },
                    .max_running_ = limit,
                    .capacity_    = std::move(capacity_of),
                })
                .has_value());
  };
  add("always", std::nullopt, {});
  add("capped", 2, [capacity] { return capacity->load(); });
  add("remote", std::nullopt, [capacity] { return capacity->load(); });

  // At 0 the types that report capacity aren't served, so a claim leaves their activities pending.
  CHECK(registry.served() ==
        std::vector<st::served_activity>{{.activity_type_ = "always", .effect_ = st::activity_effect::pure, .max_running_ = {}}});
  capacity->store(3);
  CHECK(registry.served() ==
        std::vector<st::served_activity>{{.activity_type_ = "always", .effect_ = st::activity_effect::pure, .max_running_ = {}},
                                         {.activity_type_ = "capped", .effect_ = st::activity_effect::pure, .max_running_ = 2},
                                         {.activity_type_ = "remote", .effect_ = st::activity_effect::pure, .max_running_ = 3}});
}

TEST_CASE("an abandoned attempt is released unsettled, and recovery decides by its effect class", "[activity][abandoned]") {
  namespace st                 = centurion::engine::store;
  auto const [effect, outcome] = GENERATE(std::pair{st::activity_effect::pure, st::activity_status::pending},
                                          std::pair{st::activity_effect::unsafe, st::activity_status::reconciliation_required});
  worker_workspace        workspace;
  auto                    connection = open_database(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  auto                    run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000110");
  auto scheduled              = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000120", "fake.lost", effect);
  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "fake.lost", effect, std::chrono::milliseconds(1),
                centurion::engine::activity::execution_result{.status_ = centurion::engine::activity::execution_status::abandoned,
                                                              .result_json_   = std::nullopt,
                                                              .error_class_   = {},
                                                              .error_message_ = {},
                                                              .error_json_    = std::nullopt,
                                                              .retry_after_   = std::nullopt});
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(300);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  REQUIRE(executor.advance_by(std::chrono::milliseconds(1)) > 0U);
  auto joined = scope.join();
  CHECK(joined.failures_.empty());

  // Nothing was settled: the attempt is still the running one, its lease already over.
  auto released = activities.find(scheduled.id_);
  REQUIRE(released.has_value());
  REQUIRE(released->has_value());
  CHECK((**released).status_ == st::activity_status::running);
  REQUIRE((**released).lease_expires_at_.has_value());
  CHECK(*(**released).lease_expires_at_ <= worker_time(1));
  auto events = workflows.events(run.id_);
  REQUIRE(events.has_value());
  CHECK(std::ranges::none_of(*events, [](auto const& event) { return event.event_type_.starts_with("activity.completed"); }));

  auto recovered = activities.recover_expired(worker_time(2));
  REQUIRE(recovered.has_value());
  auto after = activities.find(scheduled.id_);
  REQUIRE(after.has_value());
  REQUIRE(after->has_value());
  CHECK((**after).status_ == outcome);
}

namespace {

// A host that was suspended comes back with its leases over: the wall clock passed them while nothing renewed.
auto end_lease(std::filesystem::path const& database) -> void {
  execute_sql(database, "UPDATE activities SET lease_expires_at = 1 WHERE status = 'running'");
}

auto done_result() -> centurion::engine::activity::execution_result {
  return {.status_        = centurion::engine::activity::execution_status::succeeded,
          .result_json_   = "{}",
          .error_class_   = {},
          .error_message_ = {},
          .error_json_    = std::nullopt,
          .retry_after_   = std::nullopt};
}

auto failed_result() -> centurion::engine::activity::execution_result {
  return {.status_        = centurion::engine::activity::execution_status::failed,
          .result_json_   = std::nullopt,
          .error_class_   = "unavailable",
          .error_message_ = "gone",
          .error_json_    = R"json({"code":"unavailable","retryable":true})json",
          .retry_after_   = std::chrono::milliseconds(5)};
}

} // namespace

TEST_CASE("a heartbeat that finds its lease lost stops the attempt and nothing else", "[activity][worker][lease]") {
  auto const                                    taken_back = GENERATE(false, true);
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000910");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000920", "fake.lost",
                                     centurion::engine::store::activity_effect::pure);
  centurion::engine::activity::activity_registry registry;
  // Works until its own attempt is stopped.
  REQUIRE(registry
              .register_activity(centurion::engine::activity::activity_registration{
                  .activity_type_ = "fake.lost",
                  .effect_        = centurion::engine::store::activity_effect::pure,
                  .handler_       = [](centurion::engine::activity::activity_context context)
                      -> centurion::engine::async::task<centurion::engine::activity::execution_result> {
                    co_await centurion::engine::async::sleep_for(std::chrono::hours(1), context.cancellation_);
                    co_return done_result();
                  },
              })
              .has_value());
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(900);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  end_lease(workspace.database_path());
  if (taken_back) {
    REQUIRE(activities.recover_expired(worker_time(100)).has_value());
  }
  executor.advance_by(std::chrono::milliseconds(3));
  executor.run_until_idle();
  CHECK(worker.active() == 0U);
  CHECK(scope.snapshot().failures_.empty());
  auto after = activities.find(scheduled.id_);
  REQUIRE(after.has_value());
  CHECK((**after).status_ ==
        (taken_back ? centurion::engine::store::activity_status::pending : centurion::engine::store::activity_status::running));
  CHECK_FALSE((**after).result_json_.has_value());
  scope.request_stop();
  executor.run_until_idle();
  CHECK(scope.join().failures_.empty());
}

TEST_CASE("an attempt that ends after its lease was lost commits nothing and fails nothing", "[activity][worker][lease]") {
  auto const                                    succeeds   = GENERATE(false, true);
  auto const                                    taken_back = GENERATE(false, true);
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000930");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000940", "fake.late",
                                     centurion::engine::store::activity_effect::pure);
  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "fake.late", centurion::engine::store::activity_effect::pure, std::chrono::milliseconds(1),
                succeeds ? done_result() : failed_result());
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(950);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  end_lease(workspace.database_path());
  if (taken_back) {
    REQUIRE(activities.recover_expired(worker_time(100)).has_value());
  }
  executor.advance_by(std::chrono::milliseconds(1));
  executor.run_until_idle();
  CHECK(scope.snapshot().failures_.empty());
  auto after = activities.find(scheduled.id_);
  REQUIRE(after.has_value());
  CHECK((**after).status_ ==
        (taken_back ? centurion::engine::store::activity_status::pending : centurion::engine::store::activity_status::running));
  CHECK_FALSE((**after).result_json_.has_value());
  scope.request_stop();
  executor.run_until_idle();
  CHECK(scope.join().failures_.empty());
}

TEST_CASE("an attempt whose lease ran out before its handler started is not run", "[activity][worker][lease]") {
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000960");
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000970", "fake.unstarted",
                                     centurion::engine::store::activity_effect::idempotent);
  auto called    = std::make_shared<bool>(false);
  centurion::engine::activity::activity_registry registry;
  REQUIRE(registry
              .register_activity(centurion::engine::activity::activity_registration{
                  .activity_type_ = "fake.unstarted",
                  .effect_        = centurion::engine::store::activity_effect::idempotent,
                  .handler_       = [called](centurion::engine::activity::activity_context context)
                      -> centurion::engine::async::task<centurion::engine::activity::execution_result> {
                    *called = true;
                    return fake_handler(std::move(context), std::chrono::milliseconds(1), done_result());
                  },
              })
              .has_value());
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(980);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(worker.dispatch_one(scope).value());
  end_lease(workspace.database_path());
  executor.run_until_idle();
  CHECK_FALSE(*called);
  CHECK(scope.snapshot().failures_.empty());
  scope.request_stop();
  executor.run_until_idle();
  CHECK(scope.join().failures_.empty());
}
