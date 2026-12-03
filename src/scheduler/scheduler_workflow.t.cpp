// Verifies the scheduler's workflow steps: shutdown with an evaluation in flight, and waking on a
// commit notification instead of a poll (ADR-0009). Both cases moved from the workflow supervisor's
// tests.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.notify;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

#include "../workflow/workflow_testing.hpp"

using namespace centurion::engine::workflow::testing;

namespace {

template <typename T, typename E> auto expect(std::expected<T, E> value) -> T {
  INFO((value.has_value() ? std::string_view{} : value.error().message()));
  REQUIRE(value.has_value());
  return std::move(*value);
}

// What a scheduler needs beyond a workflow test's own repositories and worker: the other
// repositories, an activity worker with no handlers, and the scheduler itself. `passes_` counts
// passes through the recovery hook, which every pass calls.
struct rig {
  centurion::engine::store::run_control_repository controls_;
  centurion::engine::store::interaction_repository interactions_;
  centurion::engine::activity::activity_registry   activity_registry_;
  identifier_sequence                              ids_;
  centurion::engine::activity::activity_worker     activity_worker_;
  std::size_t                                      passes_{};
  centurion::engine::scheduler::scheduler          scheduler_;
  centurion::engine::scheduler::daemon_policy      policy_;

  rig(centurion::engine::store::database& database, centurion::engine::store::workflow_repository& workflows,
      centurion::engine::store::activity_repository& activities, centurion::engine::workflow::workflow_worker& worker,
      centurion::engine::async::executor& executor, std::chrono::milliseconds fallback,
      centurion::engine::notify::run_notifier* notifier)
      : controls_(database), interactions_(database),
        activity_worker_(expect(centurion::engine::activity::activity_worker::create(
            activities, activity_registry_,
            centurion::engine::activity::worker_config{.worker_id_          = "scheduler-tests",
                                                       .lease_duration_     = std::chrono::seconds(30),
                                                       .heartbeat_interval_ = std::chrono::seconds(10)},
            [] { return workflow_time(10); }, [this] { return ids_(); }))),
        scheduler_(expect(centurion::engine::scheduler::scheduler::create(
            centurion::engine::scheduler::parts{
                .workflows_       = &workflows,
                .activities_      = &activities,
                .controls_        = &controls_,
                .interactions_    = &interactions_,
                .workflow_worker_ = &worker,
                .activity_worker_ = &activity_worker_,
                .clock_           = [] { return workflow_time(10); },
                .identifiers_     = [this] { return ids_(); },
                .notifier_        = notifier,
                .after_recovery_  = [this](centurion::engine::store::activity_recovery) { ++passes_; },
            },
            executor))),
        policy_{.limits_ = {.workflows_ = 4, .activities_ = 4}, .fallback_interval_ = fallback} {
  }
};

auto make_rig(centurion::engine::store::database& database, centurion::engine::store::workflow_repository& workflows,
              centurion::engine::store::activity_repository& activities, centurion::engine::workflow::workflow_worker& worker,
              centurion::engine::async::executor& executor, std::chrono::milliseconds fallback,
              centurion::engine::notify::run_notifier* notifier) -> std::unique_ptr<rig> {
  return std::make_unique<rig>(database, workflows, activities, worker, executor, fallback, notifier);
}

auto capture_scheduler(centurion::engine::scheduler::scheduler& scheduler, centurion::engine::scheduler::daemon_policy policy,
                       std::shared_ptr<std::optional<std::expected<void, centurion::engine::scheduler::error>>> outcome)
    -> centurion::engine::async::task<void> {
  *outcome = co_await scheduler.run(policy);
}

} // namespace

// ADR-0016: the stop hands the run back (suspended, then resumed) instead of leaving it `running` until recovery.
TEST_CASE("stopping the scheduler hands back an in-flight evaluation's run", "[scheduler][workflow][shutdown]") {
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
  auto rig     = make_rig(database, repository, activities, *worker, executor, std::chrono::milliseconds(10), nullptr);
  auto outcome = std::make_shared<std::optional<std::expected<void, centurion::engine::scheduler::error>>>();
  centurion::engine::async::task_scope daemon_scope(executor);
  REQUIRE(daemon_scope.spawn(capture_scheduler(rig->scheduler_, rig->policy_, outcome)));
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
  CHECK((**run).status_ == centurion::engine::store::run_status::runnable);
  CHECK((**run).last_event_sequence_ == 5U);
}

// ---------------------------------------------------------------------------
// Scenario 1494 — the loop wakes before its fallback interval when a notifier
// hint arrives.  Uses manual_executor so the test drives time deterministically.
// ---------------------------------------------------------------------------
TEST_CASE("the scheduler wakes early on a notifier hint before its fallback interval", "[scheduler][workflow][notify][wake]") {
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
  // An hour's fallback: without an early wake the test would stall.
  auto rig = make_rig(database, repository, activities, *worker, executor, std::chrono::hours(1), &notifier);

  auto outcome = std::make_shared<std::optional<std::expected<void, centurion::engine::scheduler::error>>>();
  centurion::engine::async::task_scope daemon_scope(executor);
  REQUIRE(daemon_scope.spawn(capture_scheduler(rig->scheduler_, rig->policy_, outcome)));

  // Let the loop run its first pass (no pending runs yet) and go to sleep.
  executor.run_until_idle();
  CHECK(calls->load(std::memory_order_acquire) == 0U);
  CHECK(rig->passes_ == 1U);

  // Seed a pending run and publish a hint simulating the store commit hook.
  const auto run_id = seed_pending(repository);
  notifier.publish(run_id, 1U);

  // The hint's stop_callback fires synchronously, queuing the resume callback
  // on the executor.  run_until_idle() processes it: the loop wakes,
  // admits the run, dispatches the run, and completes it.
  executor.run_until_idle();
  CHECK(calls->load(std::memory_order_acquire) == 1U);
  CHECK(rig->passes_ >= 2U);

  // Stop and drain the loop.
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
