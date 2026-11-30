// Verifies the scheduler's activity steps: lease recovery, retry timers, the activity concurrency
// limit, and the wakes that replace the activity supervisor's polling (ADR-0009). The first three
// cases moved from the activity supervisor's tests; each runs with the old 1 ms poll as the fallback
// and again with an hour, where only a commit, a finished child or the next deadline can wake it.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.notify;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

#include "../store/store_testing.hpp"

#include "../activity/activity_testing.hpp"

using namespace centurion::engine::activity::testing;

namespace {

template <typename T, typename E> auto expect(std::expected<T, E> value) -> T {
  INFO((value.has_value() ? std::string_view{} : value.error().message()));
  REQUIRE(value.has_value());
  return std::move(*value);
}

// What a scheduler needs beyond an activity test's own repositories and worker: the other
// repositories, a workflow worker with no evaluators, and the scheduler itself.
struct rig {
  centurion::engine::store::run_control_repository controls_;
  centurion::engine::store::interaction_repository interactions_;
  centurion::engine::workflow::evaluator_registry  evaluators_;
  deterministic_ids                                ids_{0x900};
  centurion::engine::workflow::workflow_worker     workflow_worker_;
  centurion::engine::scheduler::scheduler          scheduler_;
  centurion::engine::scheduler::daemon_policy      policy_;

  rig(centurion::engine::store::database& connection, centurion::engine::store::workflow_repository& workflows,
      centurion::engine::store::activity_repository& activities, centurion::engine::activity::activity_worker& worker,
      centurion::engine::async::manual_executor& executor, std::chrono::milliseconds fallback,
      centurion::engine::notify::run_notifier* notifier)
      : controls_(connection), interactions_(connection),
        workflow_worker_(expect(centurion::engine::workflow::workflow_worker::create(
            workflows, activities, evaluators_, clock(executor), [this] { return ids_(); }, &interactions_))),
        scheduler_(expect(centurion::engine::scheduler::scheduler::create(
            centurion::engine::scheduler::parts{
                .workflows_       = &workflows,
                .activities_      = &activities,
                .controls_        = &controls_,
                .interactions_    = &interactions_,
                .workflow_worker_ = &workflow_worker_,
                .activity_worker_ = &worker,
                .clock_           = clock(executor),
                .identifiers_     = [this] { return ids_(); },
                .notifier_        = notifier,
            },
            executor))),
        policy_{.limits_ = {.workflows_ = 1, .activities_ = 1}, .fallback_interval_ = fallback} {
  }

  // The activity tests' clock: worker time advanced by the manual executor's time.
  static auto clock(centurion::engine::async::manual_executor& executor) -> centurion::engine::scheduler::clock_source {
    return [&executor] {
      return worker_time() + std::chrono::duration_cast<std::chrono::milliseconds>(executor.now().time_since_epoch());
    };
  }
};

auto make_rig(centurion::engine::store::database& connection, centurion::engine::store::workflow_repository& workflows,
              centurion::engine::store::activity_repository& activities, centurion::engine::activity::activity_worker& worker,
              centurion::engine::async::manual_executor& executor, std::chrono::milliseconds fallback,
              centurion::engine::notify::run_notifier* notifier = nullptr) -> std::unique_ptr<rig> {
  return std::make_unique<rig>(connection, workflows, activities, worker, executor, fallback, notifier);
}

auto run_scheduler(centurion::engine::scheduler::scheduler& scheduler, centurion::engine::scheduler::daemon_policy policy,
                   std::optional<std::expected<void, centurion::engine::scheduler::error>>& outcome)
    -> centurion::engine::async::task<void> {
  outcome = co_await scheduler.run(policy);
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

TEST_CASE("the scheduler fires a durable retry and dispatches it to success", "[scheduler][activity][retry]") {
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
  // 1 ms is the supervisor's old poll. With an hour, only the wakes and deadlines can move the run.
  const auto        fallback = GENERATE(as<std::chrono::milliseconds>{}, std::chrono::milliseconds(1), std::chrono::hours(1));
  deterministic_ids ids(500);
  auto              worker = make_worker(activities, registry, executor, ids);
  auto              rig    = make_rig(connection, workflows, activities, worker, executor, fallback);
  centurion::engine::async::task_scope                                    daemon_scope(executor);
  std::optional<std::expected<void, centurion::engine::scheduler::error>> outcome;

  REQUIRE(daemon_scope.spawn(run_scheduler(rig->scheduler_, rig->policy_, outcome)));
  REQUIRE(executor.run_until_idle() > 0U);
  auto first_failure = activities.find(scheduled.id_);
  REQUIRE(first_failure.has_value());
  REQUIRE(first_failure->has_value());
  CHECK((**first_failure).status_ == centurion::engine::store::activity_status::waiting_retry);
  CHECK(worker.active() == 0U);

  // The retry is due 2 ms after the failure. The 1 ms poll scans in between and finds nothing; the
  // hour-long fallback sleeps straight to the timer. Either way, the retry runs when it is due.
  executor.advance_by(std::chrono::milliseconds(1));
  CHECK(*calls == 1U);
  executor.advance_by(std::chrono::milliseconds(1));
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

TEST_CASE("the scheduler recovers an expired safe claim before redispatch", "[scheduler][activity][recovery]") {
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
      .served_           = centurion::engine::store::testing::every_effect("fake.recovered")});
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
  // 1 ms is the supervisor's old poll. With an hour, only the wakes and deadlines can move the run.
  const auto fallback = GENERATE(as<std::chrono::milliseconds>{}, std::chrono::milliseconds(1), std::chrono::hours(1));
  REQUIRE(executor.advance_by(std::chrono::milliseconds(6)) == 0U);
  deterministic_ids                    ids(600);
  auto                                 worker = make_worker(activities, registry, executor, ids);
  auto                                 rig    = make_rig(connection, workflows, activities, worker, executor, fallback);
  centurion::engine::async::task_scope daemon_scope(executor);
  std::optional<std::expected<void, centurion::engine::scheduler::error>> outcome;

  REQUIRE(daemon_scope.spawn(run_scheduler(rig->scheduler_, rig->policy_, outcome)));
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

TEST_CASE("the scheduler keeps a second pending activity outside its concurrency bound", "[scheduler][activity][bounds]") {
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
  // 1 ms is the supervisor's old poll. With an hour, only the wakes and deadlines can move the run.
  const auto        fallback = GENERATE(as<std::chrono::milliseconds>{}, std::chrono::milliseconds(1), std::chrono::hours(1));
  deterministic_ids ids(700);
  auto              worker = make_worker(activities, registry, executor, ids);
  auto              rig    = make_rig(connection, workflows, activities, worker, executor, fallback);
  centurion::engine::async::task_scope                                    daemon_scope(executor);
  std::optional<std::expected<void, centurion::engine::scheduler::error>> outcome;

  REQUIRE(daemon_scope.spawn(run_scheduler(rig->scheduler_, rig->policy_, outcome)));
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

TEST_CASE("an activity scheduled while the loop sleeps is claimed on its commit", "[scheduler][activity][notify][wake]") {
  // The activity supervisor never listened for commits: it waited out its poll. The scheduler wakes.
  worker_workspace                              workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::notify::run_notifier       notifier;
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(
      connection, [&notifier](std::string_view run_id, std::uint64_t sequence) { notifier.publish(run_id, sequence); });
  auto run = prepare_running_workflow(workflows, "019b0000-0000-7000-8000-000000000810");

  centurion::engine::activity::activity_registry registry;
  register_fake(registry, "fake.woken", centurion::engine::store::activity_effect::pure, std::chrono::milliseconds(0),
                centurion::engine::activity::execution_result{
                    .status_        = centurion::engine::activity::execution_status::succeeded,
                    .result_json_   = R"json({"woken":true})json",
                    .error_class_   = {},
                    .error_message_ = {},
                    .error_json_    = std::nullopt,
                    .retry_after_   = std::nullopt,
                });
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(800);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  auto rig = make_rig(connection, workflows, activities, worker, executor, std::chrono::hours(1), &notifier);
  centurion::engine::async::task_scope                                    daemon_scope(executor);
  std::optional<std::expected<void, centurion::engine::scheduler::error>> outcome;

  REQUIRE(daemon_scope.spawn(run_scheduler(rig->scheduler_, rig->policy_, outcome)));
  executor.run_until_idle();
  auto scheduled = schedule_activity(activities, run, "019b0000-0000-7000-8000-000000000820", "fake.woken",
                                     centurion::engine::store::activity_effect::pure);
  executor.run_until_idle();

  // No time passed: the commit alone woke the loop, which claimed and completed the activity.
  auto completed = activities.find(scheduled.id_);
  REQUIRE(completed.has_value());
  REQUIRE(completed->has_value());
  CHECK((**completed).status_ == centurion::engine::store::activity_status::completed);

  REQUIRE(daemon_scope.request_stop());
  executor.run_until_idle();
  CHECK(daemon_scope.join().failures_.empty());
  REQUIRE(outcome.has_value());
  CHECK(outcome->has_value());
}
