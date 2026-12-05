// Verifies extension outcome, exception, cancellation, and uncertain-effect reconciliation
// through the real durable activity worker.
// The predecessors of this suite proved the store and the value-typed view in isolation. This one
// deliberately does not re-assert them: every case here drives `centurion::engine::activity`'s actual
// worker, lets a real handler publish evidence through `extension::evidence_publisher`, and then
// takes the host away -- by stopping the owning scope, expiring the lease, cancelling the run out
// of band, or reopening the database -- to see what the runtime concludes afterwards.
// The load-bearing claim throughout is asymmetric. Evidence proves that something happened; its
// absence proves nothing. Only a missing admitted intent proves absence, so only that shape may
// lead to a repeat.
#include <catch2/catch_test_macros.hpp>
#include <unistd.h>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.store;
import std;

#include "../store/store_testing.hpp"

namespace {

namespace act = centurion::engine::activity;
namespace ext = centurion::engine::extension;
namespace st  = centurion::engine::store;

constexpr auto at(std::int64_t offset) -> st::timestamp {
  return st::timestamp(std::chrono::milliseconds(1'793'000'000'000 + offset));
}

auto uuid(std::uint64_t value) -> std::string {
  return std::format("019f1000-0000-7000-8000-{:012x}", value);
}

constexpr std::string_view budgeted_snapshot =
    R"json({"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000})json";

constexpr std::string_view budgeted_policy =
    R"json({"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json";

class recovery_workspace {
  std::filesystem::path _path;

public:
  explicit recovery_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-ext-recovery-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~recovery_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  recovery_workspace(const recovery_workspace&)                    = delete;
  auto operator=(const recovery_workspace&) -> recovery_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

auto open_migrated(const std::filesystem::path& path) -> st::database {
  auto connection = st::database::open(st::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  auto applied = st::migrate(*connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  return std::move(*connection);
}

/** @brief Drive a definition and run to `running` so an activity can be scheduled against it. */
auto prepare_run(st::workflow_repository& workflows, bool budgeted) -> std::string {
  const auto run_id = uuid(0x50);
  REQUIRE(workflows
              .insert_definition(st::workflow_definition{
                  .id_                    = uuid(0x40),
                  .name_                  = "extension-recovery-tests",
                  .version_               = 1,
                  .source_                = "return activity.run()\n",
                  .source_sha256_         = std::string(64, 'c'),
                  .lua_version_           = "5.5",
                  .engine_version_        = "1",
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = st::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = at(0),
              })
              .has_value());
  auto created = workflows.create_run(st::new_workflow_run{
      .id_                    = run_id,
      .definition_id_         = uuid(0x40),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = budgeted ? std::string(budgeted_policy) : std::string("{}"),
      .budget_snapshot_json_  = budgeted ? std::string(budgeted_snapshot) : std::string("{}"),
      .auto_resume_           = true,
      .event_id_              = uuid(0x41),
      .correlation_id_        = run_id,
      .started_payload_json_  = "{}",
      .created_at_            = at(1),
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
  const auto advance = [&](st::run_status from, st::run_status to, std::uint64_t sequence, std::uint64_t event) {
    REQUIRE(workflows
                .transition_run(st::run_transition{
                    .run_id_             = run_id,
                    .expected_status_    = from,
                    .expected_sequence_  = sequence,
                    .target_status_      = to,
                    .result_json_        = std::nullopt,
                    .error_json_         = std::nullopt,
                    .event_id_           = uuid(event),
                    .event_type_         = "workflow.status_changed",
                    .command_key_        = std::nullopt,
                    .activity_id_        = std::nullopt,
                    .causation_event_id_ = std::nullopt,
                    .correlation_id_     = run_id,
                    .payload_json_       = "{}",
                    .created_at_         = at(2),
                })
                .has_value());
  };
  advance(st::run_status::pending, st::run_status::runnable, 1, 0x42);
  advance(st::run_status::runnable, st::run_status::running, 2, 0x43);
  return run_id;
}

auto schedule_effectful(st::activity_repository& activities, const std::string& run_id, st::activity_effect effect)
    -> st::activity {
  auto scheduled = activities.schedule(st::schedule_activity_request{
      .id_                         = uuid(0x10),
      .run_id_                     = run_id,
      .command_key_                = "command-1",
      .activity_type_              = "acme.spawn",
      .effect_                     = effect,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"value":1})json",
      .input_sha256_               = std::string(64, 'd'),
      .retry_policy_json_          = R"json({"max_attempts":3})json",
      .timeout_at_                 = std::nullopt,
      .expected_run_status_        = st::run_status::running,
      .expected_run_sequence_      = 3,
      .event_id_                   = uuid(0x44),
      .correlation_id_             = run_id,
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = at(3),
      .contract_id_                = std::nullopt,
  });
  INFO((scheduled.has_value() ? std::string_view{} : scheduled.error().message()));
  REQUIRE(scheduled.has_value());
  return std::move(*scheduled);
}

class deterministic_ids {
  std::uint64_t _next;

public:
  explicit deterministic_ids(std::uint64_t first) : _next(first) {
  }

  auto operator()() -> std::string {
    return uuid(_next++);
  }
};

auto make_worker(st::activity_repository& activities, act::activity_registry& registry,
                 centurion::engine::async::manual_executor& executor, deterministic_ids& ids,
                 std::optional<std::size_t> reservation = std::nullopt) -> act::activity_worker {
  auto worker = act::activity_worker::create(
      activities, registry,
      act::worker_config{
          .worker_id_                  = "recovery-worker",
          .lease_duration_             = std::chrono::milliseconds(10),
          .heartbeat_interval_         = std::chrono::milliseconds(3),
          .result_bytes_reservation_   = reservation,
          .evidence_bytes_reservation_ = reservation,
      },
      [&executor] { return at(0) + std::chrono::duration_cast<std::chrono::milliseconds>(executor.now().time_since_epoch()); },
      [&ids] { return ids(); });
  INFO((worker.has_value() ? std::string_view{} : worker.error().message()));
  REQUIRE(worker.has_value());
  return std::move(*worker);
}

/** @brief How a handler behaves once it has admitted its effect. */
enum class handler_behavior {
  prove_then_lose_caller, /**< Publish terminal evidence, then block until the host is taken away. */
  admit_then_throw,       /**< Publish an intent and throw before anything observes the effect. */
  admit_then_lose_caller, /**< Publish an intent and block; nothing is ever heard about the effect. */
  admit_then_prove_late,  /**< Publish an intent, wait for a fence change, then prove the outcome. */
  succeed_immediately,    /**< Publish an intent and terminal evidence, then return success at once. */
  succeed_without_proof,  /**< Publish an intent, perform the effect, and report success proving nothing. */
};

constexpr std::string_view proven_result = R"json({"exit_code":0})json";

struct handler_state {
  st::activity_repository* repository_{};
  handler_behavior         behavior_{};
  std::size_t              invocations_{};
  std::size_t              effects_performed_{};
};

auto spawn_handler(handler_state& shared, act::activity_context context)
    -> centurion::engine::async::task<act::execution_result> {
  ++shared.invocations_;
  // Record identifiers must stay unique across attempts, exactly as a real host's UUIDv7 source is.
  ext::evidence_publisher publisher(*shared.repository_, context, [n = shared.invocations_ * 16U]() mutable {
    return std::format("019f2000-0000-7000-8000-{:012x}", n++);
  });

  // ADR-0045's ordering rule: the intent commits before the effect starts, which is the only reason
  // its absence later proves the effect never started.
  auto intent = publisher.publish_intent("spawn:build", R"json({"argv":["build"]})json", at(20));
  INFO((intent.has_value() ? std::string_view{} : intent.error().message()));
  REQUIRE(intent.has_value());
  ++shared.effects_performed_; // The externally visible effect happens here, after the intent.

  if (shared.behavior_ == handler_behavior::admit_then_throw) {
    throw std::runtime_error("the spawned build reported a broken toolchain");
  }
  if (shared.behavior_ == handler_behavior::succeed_immediately) {
    auto proof = publisher.publish_evidence("spawn:build/exit", std::string(proven_result), true, std::nullopt, at(30));
    INFO((proof.has_value() ? std::string_view{} : proof.error().message()));
    REQUIRE(proof.has_value());
    co_return act::execution_result{
        .status_        = act::execution_status::succeeded,
        .result_json_   = std::string(proven_result),
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
  if (shared.behavior_ == handler_behavior::prove_then_lose_caller) {
    auto proof = publisher.publish_evidence("spawn:build/exit", std::string(proven_result), true, std::nullopt, at(30));
    INFO((proof.has_value() ? std::string_view{} : proof.error().message()));
    REQUIRE(proof.has_value());
  }

  // Block until the host is taken away. Whatever the handler reports after this point, it reports
  // it having already performed its effect.
  const auto waited = co_await centurion::engine::async::sleep_for(std::chrono::milliseconds(1'000));

  if (shared.behavior_ == handler_behavior::admit_then_prove_late) {
    // The fence moved while the effect was finishing. The handler still holds the only knowledge of
    // what happened and reports it; the store decides whether that admits anything.
    auto late = publisher.publish_evidence("spawn:build/exit", std::string(proven_result), true, std::nullopt, at(40));
    INFO((late.has_value() ? std::string_view{} : late.error().message()));
    // The store decides the disposition from the fence; the handler only reports what it knows.
    REQUIRE(late.has_value());
  }

  // A drained handler that finished its work reports success; the worker is the one that has lost
  // the right to commit it, and what it durably records on the way out is what recovery will read.
  if (waited == centurion::engine::async::wait_status::cancelled && shared.behavior_ != handler_behavior::succeed_without_proof) {
    co_return act::execution_result{
        .status_        = act::execution_status::failed,
        .result_json_   = std::nullopt,
        .error_class_   = "cancelled",
        .error_message_ = "the spawning handler lost its caller",
        .error_json_    = R"json({"code":"cancelled","retryable":false})json",
        .retry_after_   = std::nullopt,
    };
  }
  co_return act::execution_result{
      .status_        = act::execution_status::succeeded,
      .result_json_   = std::string(proven_result),
      .error_class_   = {},
      .error_message_ = {},
      .error_json_    = std::nullopt,
      .retry_after_   = std::nullopt,
  };
}

auto register_spawn(act::activity_registry& registry, handler_state& shared, st::activity_effect effect) -> void {
  auto registered = registry.register_activity(act::activity_registration{
      .activity_type_ = "acme.spawn",
      .effect_        = effect,
      .handler_       = [&shared](act::activity_context context) { return spawn_handler(shared, std::move(context)); },
      .contract_      = std::nullopt,
  });
  INFO((registered.has_value() ? std::string_view{} : registered.error().message()));
  REQUIRE(registered.has_value());
}

/** @brief Dispatch one attempt, let it admit its effect, then take the host away. */
auto run_until_host_lost(act::activity_worker& worker, centurion::engine::async::manual_executor& executor) -> void {
  centurion::engine::async::task_scope scope(executor);
  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);
  scope.request_stop();
  executor.run_until_idle();
  auto joined = scope.join();
  CHECK(joined.failures_.empty());
}

} // namespace

// ---------------------------------------------------------------------------------------------
// SCN-2659 -- an attempt loses its caller after its effect commits but before result acceptance.
// ---------------------------------------------------------------------------------------------

TEST_CASE("a proven outcome survives losing its caller and is accepted exactly once without repeating the effect",
          "[extension][recovery][SCN-2659]") {
  recovery_workspace      workspace("proven");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id    = prepare_run(workflows, true);
  const auto              scheduled = schedule_effectful(activities, run_id, st::activity_effect::at_most_once);

  act::activity_registry registry;
  handler_state          shared{.repository_ = &activities, .behavior_ = handler_behavior::prove_then_lose_caller};
  register_spawn(registry, shared, st::activity_effect::at_most_once);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x100);
  auto                                      worker = make_worker(activities, registry, executor, ids, 4096U);

  run_until_host_lost(worker, executor);

  // The caller is gone and the result was never accepted, but the effect is durably proven.
  auto after_loss = activities.find(scheduled.id_);
  REQUIRE(after_loss.has_value());
  REQUIRE(after_loss->has_value());
  CHECK((**after_loss).status_ == st::activity_status::running);
  CHECK_FALSE((**after_loss).result_json_.has_value());
  CHECK(shared.effects_performed_ == 1U);

  // The lease expires. Because terminal evidence exists, recovery must not hand the work back to a
  // worker that would redo an effect whose outcome is already known.
  auto recovered = activities.recover_expired(at(10'000));
  INFO((recovered.has_value() ? std::string_view{} : recovered.error().message()));
  REQUIRE(recovered.has_value());
  CHECK(recovered->retryable_ == 0U);
  CHECK(recovered->reconciliation_required_ == 1U);
  CHECK(recovered->proven_ == 1U);

  auto parked = activities.find(scheduled.id_);
  REQUIRE(parked.has_value());
  CHECK((**parked).status_ == st::activity_status::reconciliation_required);

  deterministic_ids reconciler_ids(0x200);
  auto settled = ext::reconcile_recovered_activities(activities, [&reconciler_ids] { return reconciler_ids(); }, at(11'000), 16U);
  INFO((settled.has_value() ? std::string_view{} : settled.error().message()));
  REQUIRE(settled.has_value());
  CHECK(settled->inspected_ == 1U);
  CHECK(settled->accepted_ == 1U);
  REQUIRE(settled->outcomes_.size() == 1U);
  CHECK(settled->outcomes_.front().disposition_ == ext::effect_disposition::resolved);
  CHECK_FALSE(settled->outcomes_.front().documentary_only_);

  auto accepted = activities.find(scheduled.id_);
  REQUIRE(accepted.has_value());
  CHECK((**accepted).status_ == st::activity_status::completed);
  CHECK((**accepted).result_json_ == std::string(proven_result));

  // The workflow resumes from the reconciled acceptance exactly as it would from a live completion.
  auto resumed = workflows.run(run_id);
  REQUIRE(resumed.has_value());
  CHECK((**resumed).status_ == st::run_status::runnable);
  auto events = workflows.events(run_id);
  REQUIRE(events.has_value());
  CHECK(events->back().event_type_ == "activity.completed");

  // "Once" is the load-bearing word: a second pass finds nothing parked, and the run's capacity was
  // charged a single time.
  auto repeated =
      ext::reconcile_recovered_activities(activities, [&reconciler_ids] { return reconciler_ids(); }, at(12'000), 16U);
  REQUIRE(repeated.has_value());
  CHECK(repeated->inspected_ == 0U);
  CHECK(repeated->accepted_ == 0U);

  auto budget = activities.resource_budget(run_id);
  REQUIRE(budget.has_value());
  REQUIRE(budget->has_value());
  CHECK((**budget).settled_attempts_ == 1U);
  CHECK((**budget).result_bytes_used_ == proven_result.size());

  // The effect itself was never repeated: the handler ran once, and reconciliation only read.
  CHECK(shared.invocations_ == 1U);
  CHECK(shared.effects_performed_ == 1U);
}

// ---------------------------------------------------------------------------------------------
// SCN-2660 -- a handler throws, or recovery cannot establish whether the side effect occurred.
// ---------------------------------------------------------------------------------------------

TEST_CASE("a handler that throws after admitting an effect is parked as unresolved rather than asserted failed",
          "[extension][recovery][SCN-2660]") {
  recovery_workspace      workspace("throwing");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id    = prepare_run(workflows, false);
  const auto              scheduled = schedule_effectful(activities, run_id, st::activity_effect::at_most_once);

  act::activity_registry registry;
  handler_state          shared{.repository_ = &activities, .behavior_ = handler_behavior::admit_then_throw};
  register_spawn(registry, shared, st::activity_effect::at_most_once);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x100);
  auto                                      worker = make_worker(activities, registry, executor, ids);

  centurion::engine::async::task_scope scope(executor);
  REQUIRE(worker.dispatch_one(scope).value());
  executor.run_until_idle();
  auto joined = scope.join();
  // The exception is caught and classified by the worker, not propagated as a child failure.
  CHECK(joined.failures_.empty());

  auto durable = activities.find(scheduled.id_);
  REQUIRE(durable.has_value());
  REQUIRE(durable->has_value());

  // The classification is real and durably inspectable...
  REQUIRE((**durable).error_json_.has_value());
  auto attempts = activities.attempts(scheduled.id_);
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 1U);
  CHECK(attempts->front().error_class_ == "handler_exception");
  REQUIRE(attempts->front().error_message_.has_value());
  CHECK(attempts->front().error_message_->contains("broken toolchain"));

  // ...but the effect had already been admitted, so the runtime must not assert a terminal failure
  // it cannot prove. Reporting `failed` here would hide a surviving effect.
  CHECK((**durable).status_ == st::activity_status::reconciliation_required);

  // No automatic repeat: nothing is scheduled to run again.
  CHECK_FALSE((**durable).next_attempt_at_.has_value());
  auto timers = activities.timers(scheduled.id_);
  REQUIRE(timers.has_value());
  CHECK(timers->empty());

  // What the evidence proves is exactly "an effect was admitted and nothing was heard again".
  auto evidence = ext::load_evidence(activities, scheduled.id_);
  REQUIRE(evidence.has_value());
  CHECK(evidence->disposition() == ext::effect_disposition::ambiguous_start);
  const auto decision = ext::reconcile(*evidence);
  CHECK(decision.action_ == ext::reconciliation_action::await_resolution);

  // Reconciliation inspects it and deliberately settles nothing.
  deterministic_ids reconciler_ids(0x200);
  auto settled = ext::reconcile_recovered_activities(activities, [&reconciler_ids] { return reconciler_ids(); }, at(11'000), 16U);
  REQUIRE(settled.has_value());
  CHECK(settled->inspected_ == 1U);
  CHECK(settled->accepted_ == 0U);
  CHECK(settled->awaiting_ == 1U);
  CHECK(shared.invocations_ == 1U);
  CHECK(shared.effects_performed_ == 1U);
}

TEST_CASE("an admitted effect of unknown outcome is never automatically repeated across restart and reconciliation",
          "[extension][recovery][SCN-2660]") {
  recovery_workspace workspace("unresolved");
  std::string        activity_id;
  {
    auto                    connection = open_migrated(workspace.database_path());
    st::workflow_repository workflows(connection);
    st::activity_repository activities(connection);
    const auto              run_id    = prepare_run(workflows, false);
    const auto              scheduled = schedule_effectful(activities, run_id, st::activity_effect::at_most_once);
    activity_id                       = scheduled.id_;

    act::activity_registry registry;
    handler_state          shared{.repository_ = &activities, .behavior_ = handler_behavior::admit_then_lose_caller};
    register_spawn(registry, shared, st::activity_effect::at_most_once);
    centurion::engine::async::manual_executor executor;
    deterministic_ids                         ids(0x100);
    auto                                      worker = make_worker(activities, registry, executor, ids);
    run_until_host_lost(worker, executor);
    CHECK(shared.effects_performed_ == 1U);
    REQUIRE(connection.close().has_value());
  }

  // The host is gone entirely. A restart reads only what committed.
  auto                    reopened = open_migrated(workspace.database_path());
  st::activity_repository activities(reopened);

  auto recovered = activities.recover_expired(at(10'000));
  REQUIRE(recovered.has_value());
  CHECK(recovered->retryable_ == 0U);
  CHECK(recovered->reconciliation_required_ == 1U);
  CHECK(recovered->proven_ == 0U);
  CHECK(recovered->admitted_effects_ == 1U);

  auto parked = activities.find(activity_id);
  REQUIRE(parked.has_value());
  CHECK((**parked).status_ == st::activity_status::reconciliation_required);

  auto evidence = ext::load_evidence(activities, activity_id);
  REQUIRE(evidence.has_value());
  CHECK(evidence->disposition() == ext::effect_disposition::ambiguous_start);

  // Repeated reconciliation passes never converge on a guess. Retry stays withheld because nothing
  // proves it is safe, and the ambiguity remains visible rather than being resolved away.
  deterministic_ids reconciler_ids(0x200);
  for (std::int64_t pass = 0; pass < 3; ++pass) {
    auto settled =
        ext::reconcile_recovered_activities(activities, [&reconciler_ids] { return reconciler_ids(); }, at(11'000 + pass), 16U);
    REQUIRE(settled.has_value());
    CHECK(settled->inspected_ == 1U);
    CHECK(settled->accepted_ == 0U);
    CHECK(settled->awaiting_ == 1U);
  }
  auto unchanged = activities.find(activity_id);
  REQUIRE(unchanged.has_value());
  CHECK((**unchanged).status_ == st::activity_status::reconciliation_required);

  // A worker cannot pick it back up either: parked work is not claimable.
  auto claimed =
      activities.claim_next(st::claim_activity_request{.worker_id_        = "second-host",
                                                       .attempt_id_       = uuid(0x300),
                                                       .now_              = at(12'000),
                                                       .lease_expires_at_ = at(22'000),
                                                       .served_ = centurion::engine::store::testing::every_effect("acme.spawn")});
  REQUIRE(claimed.has_value());
  CHECK_FALSE(claimed->has_value());
}

// ---------------------------------------------------------------------------------------------
// SCN-2661 -- cancellation changes the authoritative fence while an effect finishes.
// ---------------------------------------------------------------------------------------------

TEST_CASE("a late result cannot resurrect a cancelled run or overwrite its terminal outcome", "[extension][recovery][SCN-2661]") {
  recovery_workspace      workspace("cancelled");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id    = prepare_run(workflows, false);
  const auto              scheduled = schedule_effectful(activities, run_id, st::activity_effect::at_most_once);

  act::activity_registry registry;
  handler_state          shared{.repository_ = &activities, .behavior_ = handler_behavior::admit_then_prove_late};
  register_spawn(registry, shared, st::activity_effect::at_most_once);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x100);
  auto                                      worker = make_worker(activities, registry, executor, ids);

  centurion::engine::async::task_scope scope(executor);
  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);

  // Cancellation lands through the real durable path while the effect is still finishing.
  auto cancelled = activities.cancel(st::cancel_activity_request{
      .activity_id_        = scheduled.id_,
      .reason_             = "operator cancelled the run",
      .event_id_           = uuid(0x401),
      .correlation_id_     = run_id,
      .event_payload_json_ = R"json({"schema_version":1})json",
      .cancelled_at_       = at(50),
  });
  INFO((cancelled.has_value() ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->status_ == st::activity_status::cancelled);

  // The handler now reports the outcome of an effect that really finished.
  scope.request_stop();
  executor.run_until_idle();
  auto joined = scope.join();
  CHECK(joined.failures_.empty());

  // The report was kept -- an uncertain surviving effect stays visible for reconciliation rather
  // than vanishing with the worker that observed it.
  auto evidence = ext::load_evidence(activities, scheduled.id_);
  REQUIRE(evidence.has_value());
  auto proof = evidence->find(uuid(0x100), "spawn:build/exit");
  REQUIRE(proof.has_value());
  CHECK(proof->terminal_);
  CHECK(shared.effects_performed_ == 1U);

  // The cancelled terminal outcome stands. Publishing evidence and accepting a result are
  // deliberately two different fences, so proving what happened never changes what the run may do.
  auto durable = activities.find(scheduled.id_);
  REQUIRE(durable.has_value());
  REQUIRE(durable->has_value());
  CHECK((**durable).status_ == st::activity_status::cancelled);
  CHECK_FALSE((**durable).result_json_.has_value());
  // The run resumes to handle its own cancellation, and the workflow's last word on this activity
  // is the cancellation -- not a completion synthesised from the late report.
  auto events = workflows.events(run_id);
  REQUIRE(events.has_value());
  CHECK(events->back().event_type_ == "activity.cancelled");

  // Reconciliation will not touch a cancelled activity: it is not parked awaiting one.
  deterministic_ids reconciler_ids(0x200);
  auto settled = ext::reconcile_recovered_activities(activities, [&reconciler_ids] { return reconciler_ids(); }, at(11'000), 16U);
  REQUIRE(settled.has_value());
  CHECK(settled->inspected_ == 0U);

  // Asked directly, acceptance still refuses. The guarantee does not depend on which caller holds
  // the proof, only on the activity no longer being eligible for one.
  auto forced = activities.accept_reconciled_outcome(st::accept_reconciled_outcome_request{
      .activity_id_        = scheduled.id_,
      .attempt_id_         = uuid(0x100),
      .result_json_        = std::string(proven_result),
      .evidence_json_      = "0",
      .event_id_           = uuid(0x402),
      .correlation_id_     = run_id,
      .event_payload_json_ = R"json({"schema_version":1})json",
      .accepted_at_        = at(12'000),
  });
  REQUIRE_FALSE(forced.has_value());
  CHECK(forced.error().code() == st::error_code::conflict);

  auto unchanged = activities.find(scheduled.id_);
  REQUIRE(unchanged.has_value());
  CHECK((**unchanged).status_ == st::activity_status::cancelled);
  CHECK_FALSE((**unchanged).result_json_.has_value());
}

TEST_CASE("a result published after the authoritative fence moved is documentary and creates no eligibility",
          "[extension][recovery][SCN-2661]") {
  recovery_workspace      workspace("obsolete-fence");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id = prepare_run(workflows, false);
  // Idempotent, so recovery legitimately hands the work to a second owner and the first worker's
  // fence becomes obsolete without anyone telling it.
  const auto scheduled = schedule_effectful(activities, run_id, st::activity_effect::idempotent);

  act::activity_registry registry;
  handler_state          shared{.repository_ = &activities, .behavior_ = handler_behavior::admit_then_prove_late};
  register_spawn(registry, shared, st::activity_effect::idempotent);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x100);
  auto                                      worker = make_worker(activities, registry, executor, ids);

  centurion::engine::async::task_scope scope(executor);
  REQUIRE(worker.dispatch_one(scope).value());
  REQUIRE(executor.run_until_idle() > 0U);

  // The first worker's lease expires and the work is handed to a second owner.
  auto recovered = activities.recover_expired(at(10'000));
  REQUIRE(recovered.has_value());
  CHECK(recovered->retryable_ == 1U);
  auto second =
      activities.claim_next(st::claim_activity_request{.worker_id_        = "second-host",
                                                       .attempt_id_       = uuid(0x300),
                                                       .now_              = at(10'100),
                                                       .lease_expires_at_ = at(30'000),
                                                       .served_ = centurion::engine::store::testing::every_effect("acme.spawn")});
  REQUIRE(second.has_value());
  REQUIRE(second->has_value());
  CHECK((**second).attempt_.lease_generation_ > scheduled.lease_generation_);

  // Only now does the first handler report what its effect did.
  scope.request_stop();
  executor.run_until_idle();
  auto joined = scope.join();
  CHECK(joined.failures_.empty());

  auto evidence = ext::load_evidence(activities, scheduled.id_);
  REQUIRE(evidence.has_value());
  auto proof = evidence->find(uuid(0x100), "spawn:build/exit");
  REQUIRE(proof.has_value());
  CHECK(proof->terminal_);
  // Late knowledge of a real effect is recorded rather than discarded to keep the fence tidy...
  CHECK(proof->disposition_ == st::effect_record_disposition::documentary);

  const auto decision = ext::reconcile(*evidence);
  CHECK(decision.action_ == ext::reconciliation_action::accept_completion);
  // ...but it documents a prior effect without reviving eligibility.
  CHECK(decision.documentary_only_);

  // Recovery does not park on documentary proof either: an obsolete report changes no status, so
  // the second, legitimate owner keeps the work rather than having it settled out from under it.
  auto expired = activities.recover_expired(at(40'000));
  REQUIRE(expired.has_value());
  CHECK(expired->proven_ == 0U);
  CHECK(expired->retryable_ == 1U);
  deterministic_ids reconciler_ids(0x200);
  auto settled = ext::reconcile_recovered_activities(activities, [&reconciler_ids] { return reconciler_ids(); }, at(41'000), 16U);
  REQUIRE(settled.has_value());
  CHECK(settled->accepted_ == 0U);

  // The guarantee holds at the durable boundary, not only in the reconciler: acceptance refuses
  // documentary proof outright, so no caller can turn an obsolete report into eligibility.
  auto forced = activities.accept_reconciled_outcome(st::accept_reconciled_outcome_request{
      .activity_id_        = scheduled.id_,
      .attempt_id_         = uuid(0x100),
      .result_json_        = std::string(proven_result),
      .evidence_json_      = "0",
      .event_id_           = uuid(0x402),
      .correlation_id_     = run_id,
      .event_payload_json_ = R"json({"schema_version":1})json",
      .accepted_at_        = at(42'000),
  });
  REQUIRE_FALSE(forced.has_value());
  CHECK(forced.error().code() == st::error_code::conflict);

  auto durable = activities.find(scheduled.id_);
  REQUIRE(durable.has_value());
  CHECK((**durable).status_ != st::activity_status::completed);
  CHECK_FALSE((**durable).result_json_.has_value());
}

// ---------------------------------------------------------------------------------------------
// SCN-2676 -- the host fails after spawning a process but before recording its identity.
// ---------------------------------------------------------------------------------------------

TEST_CASE("a crash in the process-identity window reports ambiguity rather than absence", "[extension][recovery][SCN-2676]") {
  recovery_workspace workspace("identity-window");
  std::string        activity_id;
  {
    auto                    connection = open_migrated(workspace.database_path());
    st::workflow_repository workflows(connection);
    st::activity_repository activities(connection);
    const auto              run_id    = prepare_run(workflows, false);
    const auto              scheduled = schedule_effectful(activities, run_id, st::activity_effect::at_most_once);
    activity_id                       = scheduled.id_;

    act::activity_registry registry;
    // The handler admits its intent, performs the spawn, and the host dies before it can record
    // the child's identity. This is the exact window ADR-0045 exists for.
    handler_state shared{.repository_ = &activities, .behavior_ = handler_behavior::admit_then_lose_caller};
    register_spawn(registry, shared, st::activity_effect::at_most_once);
    centurion::engine::async::manual_executor executor;
    deterministic_ids                         ids(0x100);
    auto                                      worker = make_worker(activities, registry, executor, ids);
    run_until_host_lost(worker, executor);
    CHECK(shared.effects_performed_ == 1U);
    REQUIRE(connection.close().has_value());
  }

  auto                    reopened = open_migrated(workspace.database_path());
  st::activity_repository activities(reopened);
  auto                    recovered = activities.recover_expired(at(10'000));
  REQUIRE(recovered.has_value());
  CHECK(recovered->admitted_effects_ == 1U);
  CHECK(recovered->reconciliation_required_ == 1U);
  // Crucially, this is not counted as "nothing happened".
  CHECK(recovered->retryable_ == 0U);

  auto evidence = ext::load_evidence(activities, activity_id);
  REQUIRE(evidence.has_value());
  CHECK(evidence->disposition() == ext::effect_disposition::ambiguous_start);
  CHECK(evidence->process_claims(uuid(0x100)).empty());

  // Nothing was recorded and something may well be running: neither silence proves absence.
  const auto recorded_nothing =
      ext::classify_process_ownership(std::nullopt, ext::observe_process_start(::getpid(), "spawn:build"));
  CHECK(recorded_nothing == ext::process_ownership::unknown);

  const auto decision = ext::reconcile(*evidence);
  CHECK(decision.action_ == ext::reconciliation_action::await_resolution);
  CHECK_FALSE(decision.action_ == ext::reconciliation_action::retry);
}

TEST_CASE("a matching pid is not ownership, and the start token is the only thing that decides it",
          "[extension][recovery][SCN-2676]") {
  // A real, live process this host can genuinely attest: its own.
  const auto live        = static_cast<std::int64_t>(::getpid());
  auto       attestation = ext::attest_process_start(live);
  INFO(attestation.detail_);
  REQUIRE(attestation.status_ == ext::attestation_status::attested);
  REQUIRE(attestation.identity_.has_value());
  CHECK(attestation.identity_->pid_ == live);
  CHECK_FALSE(attestation.identity_->start_token_.empty());
  CHECK_FALSE(attestation.identity_->process_group_.empty());

  // Attestation is stable for the same process, which is what makes comparison meaningful at all.
  auto again = ext::attest_process_start(live);
  REQUIRE(again.status_ == ext::attestation_status::attested);
  CHECK(again.identity_ == attestation.identity_);

  const ext::process_claim recorded{.identity_ = *attestation.identity_, .operation_key_ = "spawn:build"};
  CHECK(ext::classify_process_ownership(recorded, ext::observe_process_start(live, "spawn:build")) ==
        ext::process_ownership::owned);

  // A recycled pid: the number matches and everything else the recorder knew still matches, but the
  // process is a different one. That must never read as ownership.
  auto recycled_identity         = *attestation.identity_;
  recycled_identity.start_token_ = attestation.identity_->start_token_ + ".recycled";
  const ext::process_claim recycled{.identity_ = recycled_identity, .operation_key_ = "spawn:build"};
  CHECK(ext::classify_process_ownership(recorded, recycled) == ext::process_ownership::reused);

  // Negative control on the classifier: the start token is the only component distinguishing the
  // two claims above, so restoring it -- and nothing else -- must flip `reused` back to `owned`.
  // If ownership could be decided without it, this pair could not disagree.
  auto restored                   = recycled;
  restored.identity_.start_token_ = attestation.identity_->start_token_;
  CHECK(ext::classify_process_ownership(recorded, restored) == ext::process_ownership::owned);

  // An exited process is indistinguishable from one that never ran.
  CHECK(ext::classify_process_ownership(recorded, std::nullopt) == ext::process_ownership::unknown);
}

TEST_CASE("a host that cannot attest a process records that fact instead of substituting a weaker token",
          "[extension][recovery][SCN-2676]") {
  recovery_workspace      workspace("unattestable");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id    = prepare_run(workflows, false);
  const auto              scheduled = schedule_effectful(activities, run_id, st::activity_effect::at_most_once);
  auto                    claimed =
      activities.claim_next(st::claim_activity_request{.worker_id_        = "spawner",
                                                       .attempt_id_       = uuid(0x30),
                                                       .now_              = at(10),
                                                       .lease_expires_at_ = at(100'000),
                                                       .served_ = centurion::engine::store::testing::every_effect("acme.spawn")});
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());

  deterministic_ids       record_ids(0x600);
  ext::evidence_publisher publisher(activities, act::activity_context{.claim_ = **claimed, .cancellation_ = std::stop_token{}},
                                    [&record_ids] { return record_ids(); });
  REQUIRE(publisher.publish_intent("spawn:build", R"json({"argv":["build"]})json", at(20)).has_value());

  // No such process exists, so no authoritative start marker can be read for it.
  constexpr std::int64_t unattestable = 2'147'483'647;
  const auto             probe        = ext::attest_process_start(unattestable);
  CHECK(probe.status_ != ext::attestation_status::attested);
  CHECK_FALSE(probe.identity_.has_value());
  CHECK_FALSE(probe.detail_.empty());

  auto published = publisher.publish_process_start("spawn:build/started", unattestable, at(30));
  INFO((published.has_value() ? std::string_view{} : published.error().message()));
  REQUIRE(published.has_value());
  CHECK_FALSE(published->attested());
  CHECK_FALSE(published->detail_.empty());

  // The record says a process was started and says plainly that its identity is not attested. It
  // carries no typed identity at all, which is the whole point: there is no invented token for a
  // later observation to match against.
  CHECK_FALSE(published->record_.record_.process_identity_.has_value());
  CHECK(published->record_.record_.content_json_.contains(R"("attested":false)"));

  auto evidence = ext::load_evidence(activities, scheduled.id_);
  REQUIRE(evidence.has_value());
  CHECK(evidence->process_claims((**claimed).attempt_.id_).empty());

  // Negative control on the ownership classifier. Had the host substituted a placeholder token
  // rather than recording its inability, two unrelated processes would carry the same token and
  // compare `owned`. This shows that substitution really would produce a false proof...
  const auto placeholder =
      st::effect_process_identity{.pid_ = unattestable, .start_token_ = "unknown", .process_group_ = "unknown"};
  CHECK(ext::classify_process_ownership(ext::process_claim{placeholder, "spawn:build"},
                                        ext::process_claim{placeholder, "spawn:build"}) == ext::process_ownership::owned);
  // ...and that what was actually recorded cannot produce it, because there is nothing to compare.
  CHECK(ext::classify_process_ownership(std::nullopt, ext::process_claim{placeholder, "spawn:build"}) ==
        ext::process_ownership::unknown);

  // A checkpoint still committed, so the attempt is `unresolved` -- a process was started and its
  // outcome is unknown -- rather than `ambiguous_start` or, worse, absent.
  CHECK(evidence->disposition((**claimed).attempt_.id_) == ext::effect_disposition::unresolved);
  CHECK(ext::reconcile(*evidence).action_ == ext::reconciliation_action::await_resolution);
}

TEST_CASE("staged evidence referenced by a committed record is retained while unreferenced staging is reclaimable",
          "[extension][recovery][SCN-2676]") {
  recovery_workspace      workspace("staging");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id    = prepare_run(workflows, false);
  const auto              scheduled = schedule_effectful(activities, run_id, st::activity_effect::at_most_once);
  auto                    claimed =
      activities.claim_next(st::claim_activity_request{.worker_id_        = "spawner",
                                                       .attempt_id_       = uuid(0x30),
                                                       .now_              = at(10),
                                                       .lease_expires_at_ = at(100'000),
                                                       .served_ = centurion::engine::store::testing::every_effect("acme.spawn")});
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());

  deterministic_ids       record_ids(0x700);
  ext::evidence_publisher publisher(activities, act::activity_context{.claim_ = **claimed, .cancellation_ = std::stop_token{}},
                                    [&record_ids] { return record_ids(); });
  REQUIRE(publisher.publish_intent("spawn:build", R"json({"argv":["build"]})json", at(20)).has_value());
  REQUIRE(
      publisher.publish_evidence("spawn:build/exit", std::string(proven_result), true, std::string("build-log-object"), at(30))
          .has_value());

  auto evidence = ext::load_evidence(activities, scheduled.id_);
  REQUIRE(evidence.has_value());
  CHECK(evidence->staged_object_keys() == std::vector<std::string>{"build-log-object"});

  auto reclaimable = activities.reclaimable_staged_objects({"build-log-object", "abandoned-object", "another-orphan"});
  INFO((reclaimable.has_value() ? std::string_view{} : reclaimable.error().message()));
  REQUIRE(reclaimable.has_value());
  // Retention is by *any* record, not by live attempt: evidence proving a completed effect must
  // stay readable long after the attempt that wrote it ended.
  CHECK(*reclaimable == std::vector<std::string>{"abandoned-object", "another-orphan"});

  // The referenced object survives the attempt ending, and stays referenced afterwards.
  auto recovered = activities.recover_expired(at(200'000));
  REQUIRE(recovered.has_value());
  auto after = activities.reclaimable_staged_objects({"build-log-object"});
  REQUIRE(after.has_value());
  CHECK(after->empty());
}

// ---------------------------------------------------------------------------------------------
// SCN-2681 -- an attempt crashes with reserved capacity and unknown usage.
// ---------------------------------------------------------------------------------------------

TEST_CASE("a crash with reserved capacity retains the reservation until evidence resolves it, and capacity is charged once",
          "[extension][recovery][SCN-2681]") {
  recovery_workspace      workspace("uncertain-capacity");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id = prepare_run(workflows, true);
  // Idempotent, so a retry is legitimately admitted and we can prove it cannot reset the budget.
  const auto scheduled = schedule_effectful(activities, run_id, st::activity_effect::idempotent);

  act::activity_registry registry;
  handler_state          shared{.repository_ = &activities, .behavior_ = handler_behavior::admit_then_lose_caller};
  register_spawn(registry, shared, st::activity_effect::idempotent);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x100);
  auto                                      worker = make_worker(activities, registry, executor, ids, 4096U);

  run_until_host_lost(worker, executor);
  const auto first_attempt = uuid(0x100);
  auto       reserved      = activities.resource_reservation(first_attempt);
  REQUIRE(reserved.has_value());
  REQUIRE(reserved->has_value());
  CHECK((**reserved).status_ == "reserved");
  const auto reserved_input = (**reserved).input_bytes_reserved_;

  // The attempt crashes with capacity reserved and its consumption unknown.
  auto recovered = activities.recover_expired(at(10'000));
  REQUIRE(recovered.has_value());
  CHECK(recovered->retryable_ == 1U);

  // Recovery retains the reservation rather than releasing it: cancellation and crash cannot prove
  // that a dispatched handler consumed no capacity.
  auto retained = activities.resource_reservation(first_attempt);
  REQUIRE(retained.has_value());
  REQUIRE(retained->has_value());
  CHECK((**retained).status_ == "uncertain");
  CHECK((**retained).input_bytes_reserved_ == reserved_input);

  // Nothing has been charged, and nothing has been given back.
  auto budget = activities.resource_budget(run_id);
  REQUIRE(budget.has_value());
  REQUIRE(budget->has_value());
  CHECK((**budget).settled_attempts_ == 0U);
  CHECK((**budget).input_bytes_used_ == 0U);

  // A retry is admitted and completes normally. It gets its own reservation and its own settlement.
  shared.behavior_ = handler_behavior::succeed_immediately;
  centurion::engine::async::task_scope retry_scope(executor);
  REQUIRE(worker.dispatch_one(retry_scope).value());
  executor.run_until_idle();
  auto joined = retry_scope.join();
  CHECK(joined.failures_.empty());

  auto completed = activities.find(scheduled.id_);
  REQUIRE(completed.has_value());
  CHECK((**completed).status_ == st::activity_status::completed);

  // The retry did not reset the run budget and did not settle the first attempt's capacity: the
  // uncertain reservation is still outstanding, awaiting evidence.
  auto after_retry = activities.resource_reservation(first_attempt);
  REQUIRE(after_retry.has_value());
  CHECK((**after_retry).status_ == "uncertain");
  auto charged_once = activities.resource_budget(run_id);
  REQUIRE(charged_once.has_value());
  CHECK((**charged_once).settled_attempts_ == 1U);
  const auto after_retry_input = (**charged_once).input_bytes_used_;
  CHECK(after_retry_input > 0U);

  // Only authoritative evidence resolves the crashed attempt, and it is charged exactly once.
  const std::string settlement_evidence = R"json({"observed":"build finished"})json";
  auto              settled             = activities.reconcile_resource(st::reconcile_activity_resource_request{
      .attempt_id_               = first_attempt,
      .input_bytes_used_         = reserved_input,
      .result_bytes_used_        = 0U,
      .evidence_bytes_used_      = settlement_evidence.size(),
      .completion_evidence_json_ = settlement_evidence,
      .settled_at_               = at(20'000),
  });
  INFO((settled.has_value() ? std::string_view{} : settled.error().message()));
  REQUIRE(settled.has_value());

  auto final_budget = activities.resource_budget(run_id);
  REQUIRE(final_budget.has_value());
  CHECK((**final_budget).settled_attempts_ == 2U);
  CHECK((**final_budget).input_bytes_used_ == after_retry_input + reserved_input);

  // Negative control on the retention path. Retention is what makes settlement possible at all:
  // settling the same capacity a second time with different usage is refused, so the same
  // reservation can never be spent twice, and the budget can never be walked backwards.
  auto double_spend = activities.reconcile_resource(st::reconcile_activity_resource_request{
      .attempt_id_               = first_attempt,
      .input_bytes_used_         = 0U,
      .result_bytes_used_        = 0U,
      .evidence_bytes_used_      = settlement_evidence.size(),
      .completion_evidence_json_ = settlement_evidence,
      .settled_at_               = at(21'000),
  });
  REQUIRE_FALSE(double_spend.has_value());
  CHECK(double_spend.error().code() == st::error_code::conflict);

  auto unchanged = activities.resource_budget(run_id);
  REQUIRE(unchanged.has_value());
  CHECK((**unchanged).settled_attempts_ == 2U);
  CHECK((**unchanged).input_bytes_used_ == after_retry_input + reserved_input);
}

TEST_CASE("a proven outcome parks even an activity whose contract says repetition would be safe",
          "[extension][recovery][SCN-2659]") {
  recovery_workspace      workspace("proven-idempotent");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id = prepare_run(workflows, false);
  // `idempotent` is the case where the effect-class rule alone would hand the work straight back to
  // a worker. Evidence is knowledge and the effect class is only a default, so a proven outcome
  // must stop the repeat: redoing an effect whose result is already known is never necessary.
  const auto scheduled = schedule_effectful(activities, run_id, st::activity_effect::idempotent);

  act::activity_registry registry;
  handler_state          shared{.repository_ = &activities, .behavior_ = handler_behavior::prove_then_lose_caller};
  register_spawn(registry, shared, st::activity_effect::idempotent);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x100);
  auto                                      worker = make_worker(activities, registry, executor, ids);
  run_until_host_lost(worker, executor);

  auto recovered = activities.recover_expired(at(10'000));
  REQUIRE(recovered.has_value());
  CHECK(recovered->proven_ == 1U);
  // The idempotent contract is not enough to justify repeating a proven effect.
  CHECK(recovered->retryable_ == 0U);
  CHECK(recovered->reconciliation_required_ == 1U);

  auto parked = activities.find(scheduled.id_);
  REQUIRE(parked.has_value());
  CHECK((**parked).status_ == st::activity_status::reconciliation_required);

  // No worker can pick it up and run the effect a second time.
  auto claimed =
      activities.claim_next(st::claim_activity_request{.worker_id_        = "second-host",
                                                       .attempt_id_       = uuid(0x300),
                                                       .now_              = at(10'100),
                                                       .lease_expires_at_ = at(30'000),
                                                       .served_ = centurion::engine::store::testing::every_effect("acme.spawn")});
  REQUIRE(claimed.has_value());
  CHECK_FALSE(claimed->has_value());

  deterministic_ids reconciler_ids(0x200);
  auto settled = ext::reconcile_recovered_activities(activities, [&reconciler_ids] { return reconciler_ids(); }, at(11'000), 16U);
  REQUIRE(settled.has_value());
  CHECK(settled->accepted_ == 1U);
  auto accepted = activities.find(scheduled.id_);
  REQUIRE(accepted.has_value());
  CHECK((**accepted).status_ == st::activity_status::completed);
  CHECK(shared.invocations_ == 1U);
  CHECK(shared.effects_performed_ == 1U);
}

TEST_CASE("acceptance refuses proof that arrived under an obsolete fence even when the activity is parked",
          "[extension][recovery][SCN-2661]") {
  recovery_workspace      workspace("documentary-parked");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id    = prepare_run(workflows, false);
  const auto              scheduled = schedule_effectful(activities, run_id, st::activity_effect::at_most_once);
  auto                    claimed =
      activities.claim_next(st::claim_activity_request{.worker_id_        = "spawner",
                                                       .attempt_id_       = uuid(0x30),
                                                       .now_              = at(10),
                                                       .lease_expires_at_ = at(100),
                                                       .served_ = centurion::engine::store::testing::every_effect("acme.spawn")});
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  const auto held_generation = (**claimed).attempt_.lease_generation_;

  deterministic_ids       record_ids(0x800);
  ext::evidence_publisher publisher(activities, act::activity_context{.claim_ = **claimed, .cancellation_ = std::stop_token{}},
                                    [&record_ids] { return record_ids(); });
  REQUIRE(publisher.publish_intent("spawn:build", R"json({"argv":["build"]})json", at(20)).has_value());

  // The host is lost and the work is parked awaiting reconciliation.
  auto recovered = activities.recover_expired(at(10'000));
  REQUIRE(recovered.has_value());
  CHECK(recovered->reconciliation_required_ == 1U);

  // A worker from an earlier generation now reports a terminal outcome. Its report is kept -- it may
  // be the only knowledge of a real effect -- but it was made under a fence it no longer holds.
  const std::string content = std::string(proven_result);
  auto              late    = activities.publish_effect_record(st::publish_effect_record_request{
      .id_                               = uuid(0x810),
      .activity_id_                      = scheduled.id_,
      .attempt_id_                       = uuid(0x30),
      .operation_key_                    = "spawn:build/exit",
      .kind_                             = st::effect_record_kind::evidence,
      .content_json_                     = content,
      .content_sha256_                   = centurion::engine::crypto::sha256_hex(content),
      .expected_cancellation_generation_ = (**claimed).activity_.cancellation_generation_,
      .expected_lease_generation_        = held_generation - 1U,
      .terminal_                         = true,
      .process_identity_                 = std::nullopt,
      .staged_object_key_                = std::nullopt,
      .published_at_                     = at(10'500),
  });
  INFO((late.has_value() ? std::string_view{} : late.error().message()));
  REQUIRE(late.has_value());
  CHECK(late->record_.disposition_ == st::effect_record_disposition::documentary);

  // The activity is genuinely parked, so nothing but the record's disposition stands between this
  // proof and an acceptance. Acceptance must still refuse it.
  auto parked = activities.find(scheduled.id_);
  REQUIRE(parked.has_value());
  REQUIRE((**parked).status_ == st::activity_status::reconciliation_required);

  auto forced = activities.accept_reconciled_outcome(st::accept_reconciled_outcome_request{
      .activity_id_        = scheduled.id_,
      .attempt_id_         = uuid(0x30),
      .result_json_        = content,
      .evidence_json_      = "0",
      .event_id_           = uuid(0x820),
      .correlation_id_     = run_id,
      .event_payload_json_ = R"json({"schema_version":1})json",
      .accepted_at_        = at(11'000),
  });
  REQUIRE_FALSE(forced.has_value());
  CHECK(forced.error().code() == st::error_code::conflict);

  // The reconciler reaches the same conclusion from the value alone.
  deterministic_ids reconciler_ids(0x900);
  auto settled = ext::reconcile_recovered_activities(activities, [&reconciler_ids] { return reconciler_ids(); }, at(11'500), 16U);
  REQUIRE(settled.has_value());
  CHECK(settled->inspected_ == 1U);
  CHECK(settled->accepted_ == 0U);
  REQUIRE(settled->outcomes_.size() == 1U);
  CHECK(settled->outcomes_.front().documentary_only_);

  auto unchanged = activities.find(scheduled.id_);
  REQUIRE(unchanged.has_value());
  CHECK((**unchanged).status_ == st::activity_status::reconciliation_required);
  CHECK_FALSE((**unchanged).result_json_.has_value());
}

// ---------------------------------------------------------------------------------------------
// ADR-0046 -- a durable activity result may not depend on how the host stopped.
// ---------------------------------------------------------------------------------------------

TEST_CASE("a drained handler's late outcome is accepted as the same result a live completion would have committed",
          "[extension][recovery][SCN-2659]") {
  recovery_workspace      workspace("drained");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id    = prepare_run(workflows, true);
  const auto              scheduled = schedule_effectful(activities, run_id, st::activity_effect::at_most_once);

  act::activity_registry registry;
  // The reachable shape: the handler admits its effect, performs it, and reports success without
  // publishing its own terminal evidence, while the worker's scope is stopped under a live fence.
  handler_state shared{.repository_ = &activities, .behavior_ = handler_behavior::succeed_without_proof};
  register_spawn(registry, shared, st::activity_effect::at_most_once);
  centurion::engine::async::manual_executor executor;
  deterministic_ids                         ids(0x100);
  auto                                      worker = make_worker(activities, registry, executor, ids, 4096U);

  run_until_host_lost(worker, executor);

  auto after_loss = activities.find(scheduled.id_);
  REQUIRE(after_loss.has_value());
  REQUIRE(after_loss->has_value());
  CHECK((**after_loss).status_ == st::activity_status::running);
  CHECK_FALSE((**after_loss).result_json_.has_value());

  // What the worker recorded on its way out is the contract under test: terminal evidence content
  // *is* the activity result, because acceptance stores that content verbatim. An envelope here
  // would make the durable result differ from the one `complete` commits on the undrained path.
  auto published = activities.effect_records(scheduled.id_);
  REQUIRE(published.has_value());
  const auto outcome =
      std::ranges::find(*published, "centurion.engine.activity/attempt-outcome", &st::activity_effect_record::operation_key_);
  REQUIRE(outcome != published->end());
  CHECK(outcome->terminal_);
  CHECK(outcome->disposition_ == st::effect_record_disposition::admitted);
  CHECK(outcome->content_json_ == std::string(proven_result));

  auto recovered = activities.recover_expired(at(10'000));
  INFO((recovered.has_value() ? std::string_view{} : recovered.error().message()));
  REQUIRE(recovered.has_value());
  CHECK(recovered->proven_ == 1U);
  CHECK(recovered->retryable_ == 0U);

  deterministic_ids reconciler_ids(0x200);
  auto settled = ext::reconcile_recovered_activities(activities, [&reconciler_ids] { return reconciler_ids(); }, at(11'000), 16U);
  INFO((settled.has_value() ? std::string_view{} : settled.error().message()));
  REQUIRE(settled.has_value());
  CHECK(settled->accepted_ == 1U);

  // The workflow resumes with the value the handler returned, not with a description of it. A
  // Lua workflow that observed `{"schema_version":1,...}` here would replay differently from one
  // whose activity happened to finish before its host was drained.
  auto accepted = activities.find(scheduled.id_);
  REQUIRE(accepted.has_value());
  REQUIRE(accepted->has_value());
  CHECK((**accepted).status_ == st::activity_status::completed);
  CHECK((**accepted).result_json_ == std::string(proven_result));

  // The effect ran once and reconciliation only read.
  CHECK(shared.invocations_ == 1U);
  CHECK(shared.effects_performed_ == 1U);
}

TEST_CASE("a proven outcome larger than its reservation settles what it actually consumed", "[extension][recovery][budget]") {
  // The effect already happened, so reconciliation must neither refuse its proof nor hide its size.
  // Acceptance used to commit while the reservation's settlement matched no row, which left the
  // reservation `uncertain` for good, holding capacity, and the run never charged for the result.
  recovery_workspace      workspace("proven-overrun");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  const auto              run_id    = prepare_run(workflows, true);
  const auto              scheduled = schedule_effectful(activities, run_id, st::activity_effect::at_most_once);
  // Four result bytes reserved against a 15-byte proof, or plenty.
  std::size_t reserved_bytes = 4U;
  bool        over           = true;
  SECTION("over the reservation") {
  }
  SECTION("within the reservation") {
    reserved_bytes = 64U;
    over           = false;
  }
  auto claimed =
      activities.claim_next(st::claim_activity_request{.worker_id_                  = "spawner",
                                                       .attempt_id_                 = uuid(0x31),
                                                       .now_                        = at(10),
                                                       .lease_expires_at_           = at(100),
                                                       .result_bytes_reservation_   = reserved_bytes,
                                                       .evidence_bytes_reservation_ = 4U,
                                                       .served_ = centurion::engine::store::testing::every_effect("acme.spawn")});
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  REQUIRE((**claimed).reservation_.has_value());
  const auto content = std::string(proven_result);
  REQUIRE((content.size() > (**claimed).reservation_->result_bytes_reserved_) == over);

  deterministic_ids       record_ids(0xa00);
  ext::evidence_publisher publisher(activities, act::activity_context{.claim_ = **claimed, .cancellation_ = std::stop_token{}},
                                    [&record_ids] { return record_ids(); });
  REQUIRE(publisher.publish_intent("spawn:build", R"json({"argv":["build"]})json", at(20)).has_value());
  REQUIRE(publisher.publish_evidence("spawn:build/exit", content, true, std::nullopt, at(30)).has_value());
  auto recovered = activities.recover_expired(at(10'000));
  REQUIRE(recovered.has_value());
  REQUIRE(recovered->reconciliation_required_ == 1U);

  deterministic_ids reconciler_ids(0xa20);
  auto settled = ext::reconcile_recovered_activities(activities, [&reconciler_ids] { return reconciler_ids(); }, at(11'000), 16U);
  INFO((settled.has_value() ? std::string_view{} : settled.error().message()));
  REQUIRE(settled.has_value());
  CHECK(settled->accepted_ == 1U);
  auto accepted = activities.find(scheduled.id_);
  REQUIRE(accepted.has_value());
  REQUIRE(accepted->has_value());
  CHECK((**accepted).status_ == st::activity_status::completed);

  auto reservation = activities.resource_reservation(uuid(0x31));
  REQUIRE(reservation.has_value());
  REQUIRE(reservation->has_value());
  CHECK((**reservation).status_ == "settled");
  CHECK((**reservation).overran_ == over);
  auto budget = activities.resource_budget(run_id);
  REQUIRE(budget.has_value());
  REQUIRE(budget->has_value());
  CHECK((**budget).result_bytes_used_ == content.size());
  CHECK((**budget).settled_attempts_ == 1U);
}
