// Verifies durable activity repository state transitions and fences.
// The suite covers scheduling, claiming, heartbeat, completion, retry, cancellation, lease expiry, ownership generations,
// and workflow linkage within `centurion.store` transactions.
// Moved from Centurion tests/store (b98cb4aa).
#include <catch2/catch_test_macros.hpp>

import centurion.engine.store;
import std;

#include "store_testing.hpp"

namespace {

constexpr auto activity_time(std::int64_t offset = 0) -> centurion::engine::store::timestamp {
  return centurion::engine::store::timestamp(std::chrono::milliseconds(1'760'000'000'000 + offset));
}

auto open_activity_database(const std::filesystem::path& path, bool create = true) -> centurion::engine::store::database {
  auto connection = centurion::engine::store::database::open(centurion::engine::store::options{.path_ = path, .create_ = create});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto migrate_activity_database(centurion::engine::store::database& connection) -> void {
  auto applied = centurion::engine::store::migrate(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto insert_activity_definition(centurion::engine::store::workflow_repository& repository) -> void {
  auto inserted = repository.insert_definition(centurion::engine::store::workflow_definition{
      .id_                    = "01990000-0000-7000-8000-000000000001",
      .name_                  = "activity-tests",
      .version_               = 1,
      .source_                = "return activity.run()\n",
      .source_sha256_         = std::string(64, 'c'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = centurion::engine::store::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = activity_time(),
  });
  INFO((inserted.has_value() ? std::string_view{} : inserted.error().message()));
  REQUIRE(inserted.has_value());
}

auto create_running_run(
    centurion::engine::store::workflow_repository& repository, std::string run_id, std::string start_event_id,
    std::string runnable_event_id, std::string running_event_id, std::string correlation_id,
    std::string budget_snapshot =
        R"json({"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000})json",
    std::string policy_snapshot =
        R"json({"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json")
    -> centurion::engine::store::workflow_run {
  auto created = repository.create_run(centurion::engine::store::new_workflow_run{
      .id_                    = std::move(run_id),
      .definition_id_         = "01990000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = std::move(policy_snapshot),
      .budget_snapshot_json_  = std::move(budget_snapshot),
      .auto_resume_           = true,
      .event_id_              = std::move(start_event_id),
      .correlation_id_        = correlation_id,
      .started_payload_json_  = "{}",
      .created_at_            = activity_time(1),
  });
  REQUIRE(created.has_value());
  auto runnable = repository.transition_run(centurion::engine::store::run_transition{
      .run_id_             = created->id_,
      .expected_status_    = centurion::engine::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::engine::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = std::move(runnable_event_id),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = correlation_id,
      .payload_json_       = "{}",
      .created_at_         = activity_time(2),
  });
  REQUIRE(runnable.has_value());
  auto running = repository.transition_run(centurion::engine::store::run_transition{
      .run_id_             = created->id_,
      .expected_status_    = centurion::engine::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::engine::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = std::move(running_event_id),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::move(correlation_id),
      .payload_json_       = "{}",
      .created_at_         = activity_time(3),
  });
  REQUIRE(running.has_value());
  return std::move(*running);
}

auto create_running_child_run(centurion::engine::store::workflow_repository& repository,
                              const centurion::engine::store::workflow_run& parent, std::string run_id, std::string command_key,
                              std::string start_event_id, std::string runnable_event_id, std::string running_event_id,
                              std::string correlation_id) -> centurion::engine::store::workflow_run {
  auto created = repository.create_run(centurion::engine::store::new_workflow_run{
      .id_                    = std::move(run_id),
      .definition_id_         = "01990000-0000-7000-8000-000000000001",
      .parent_run_id_         = parent.id_,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::move(command_key),
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = std::move(start_event_id),
      .correlation_id_        = correlation_id,
      .started_payload_json_  = "{}",
      .created_at_            = activity_time(4),
  });
  REQUIRE(created.has_value());
  auto runnable = repository.transition_run(centurion::engine::store::run_transition{
      .run_id_             = created->id_,
      .expected_status_    = centurion::engine::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::engine::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = std::move(runnable_event_id),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = correlation_id,
      .payload_json_       = "{}",
      .created_at_         = activity_time(5),
  });
  REQUIRE(runnable.has_value());
  auto running = repository.transition_run(centurion::engine::store::run_transition{
      .run_id_             = created->id_,
      .expected_status_    = centurion::engine::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::engine::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = std::move(running_event_id),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::move(correlation_id),
      .payload_json_       = "{}",
      .created_at_         = activity_time(6),
  });
  REQUIRE(running.has_value());
  return std::move(*running);
}

auto schedule_request(const centurion::engine::store::workflow_run& run, std::string activity_id, std::string event_id,
                      std::string command_key, centurion::engine::store::activity_effect effect, char hash_character,
                      std::int64_t offset) -> centurion::engine::store::schedule_activity_request {
  return centurion::engine::store::schedule_activity_request{
      .id_                         = std::move(activity_id),
      .run_id_                     = run.id_,
      .command_key_                = std::move(command_key),
      .activity_type_              = "fake.activity",
      .effect_                     = effect,
      .idempotency_key_            = std::optional<std::string>("fake-idempotency-key"),
      .reconciliation_policy_json_ = R"json({"strategy":"fake"})json",
      .late_result_policy_json_    = R"json({"accept":false})json",
      .input_json_                 = R"json({"action":"succeed"})json",
      .input_sha256_               = std::string(64, hash_character),
      .retry_policy_json_          = R"json({"max_attempts":3})json",
      .timeout_at_                 = activity_time(offset + 1'000),
      .expected_run_status_        = centurion::engine::store::run_status::running,
      .expected_run_sequence_      = run.last_event_sequence_,
      .event_id_                   = std::move(event_id),
      .correlation_id_             = "01990000-0000-7000-8000-000000000090",
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = activity_time(offset),
  };
}

auto claim_request(std::string attempt_id, std::string worker_id, std::int64_t now, std::int64_t expires)
    -> centurion::engine::store::claim_activity_request {
  return centurion::engine::store::claim_activity_request{.worker_id_                  = std::move(worker_id),
                                                          .attempt_id_                 = std::move(attempt_id),
                                                          .now_                        = activity_time(now),
                                                          .lease_expires_at_           = activity_time(expires),
                                                          .result_bytes_reservation_   = 64U,
                                                          .evidence_bytes_reservation_ = 64U,
                                                          .served_ =
                                                              centurion::engine::store::testing::every_effect("fake.activity")};
}

auto complete_request(const centurion::engine::store::activity_claim& claim, std::string event_id, std::int64_t completed)
    -> centurion::engine::store::complete_activity_request {
  return centurion::engine::store::complete_activity_request{
      .activity_id_        = claim.activity_.id_,
      .attempt_id_         = claim.attempt_.id_,
      .worker_id_          = claim.attempt_.worker_id_,
      .lease_generation_   = claim.activity_.lease_generation_,
      .result_json_        = R"json({"value":"done"})json",
      .event_id_           = std::move(event_id),
      .correlation_id_     = "01990000-0000-7000-8000-000000000090",
      .event_payload_json_ = R"json({"schema_version":1,"result":{"value":"done"}})json",
      .completed_at_       = activity_time(completed),
  };
}

auto fail_request(const centurion::engine::store::activity_claim& claim, std::string event_id, std::int64_t failed,
                  std::optional<std::string> timer_id = std::nullopt, std::optional<std::int64_t> retry_at = std::nullopt)
    -> centurion::engine::store::fail_activity_request {
  return centurion::engine::store::fail_activity_request{
      .activity_id_        = claim.activity_.id_,
      .attempt_id_         = claim.attempt_.id_,
      .worker_id_          = claim.attempt_.worker_id_,
      .lease_generation_   = claim.activity_.lease_generation_,
      .error_class_        = "unavailable",
      .error_message_      = "provider temporarily unavailable",
      .error_json_         = R"json({"code":"unavailable","retryable":true})json",
      .timer_id_           = std::move(timer_id),
      .retry_at_           = retry_at ? std::optional{activity_time(*retry_at)} : std::nullopt,
      .event_id_           = std::move(event_id),
      .correlation_id_     = "01990000-0000-7000-8000-000000000090",
      .event_payload_json_ = R"json({"schema_version":1,"error":{"code":"unavailable"}})json",
      .failed_at_          = activity_time(failed),
  };
}

auto cancel_request(std::string activity_id, std::string event_id, std::int64_t cancelled)
    -> centurion::engine::store::cancel_activity_request {
  return centurion::engine::store::cancel_activity_request{
      .activity_id_        = std::move(activity_id),
      .reason_             = "operator requested cancellation",
      .event_id_           = std::move(event_id),
      .correlation_id_     = "01990000-0000-7000-8000-000000000090",
      .event_payload_json_ = R"json({"schema_version":1,"reason":"operator requested cancellation"})json",
      .cancelled_at_       = activity_time(cancelled),
  };
}

} // namespace

TEST_CASE("activity scheduling is atomic and replay-aware", "[store][activity][transaction]") {
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("schedule");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run     = create_running_run(workflows, "01990000-0000-7000-8000-000000000010", "01990000-0000-7000-8000-000000000011",
                                    "01990000-0000-7000-8000-000000000012", "01990000-0000-7000-8000-000000000013",
                                    "01990000-0000-7000-8000-000000000090");
  auto request = schedule_request(run, "01990000-0000-7000-8000-000000000020", "01990000-0000-7000-8000-000000000021", "fake-one",
                                  centurion::engine::store::activity_effect::idempotent, 'd', 10);

  auto scheduled = activities.schedule(request);
  INFO((scheduled.has_value() ? std::string_view{} : scheduled.error().message()));
  REQUIRE(scheduled.has_value());
  CHECK(scheduled->status_ == centurion::engine::store::activity_status::pending);

  auto waiting = workflows.run(run.id_);
  REQUIRE(waiting.has_value());
  REQUIRE(waiting->has_value());
  CHECK((**waiting).status_ == centurion::engine::store::run_status::waiting_activity);
  CHECK((**waiting).last_event_sequence_ == 4U);

  auto replay = activities.schedule(request);
  REQUIRE(replay.has_value());
  CHECK(replay->id_ == scheduled->id_);
  auto events = workflows.events(run.id_);
  REQUIRE(events.has_value());
  CHECK(events->size() == 4U);
  CHECK(events->back().event_type_ == "activity.scheduled");

  request.input_sha256_ = std::string(64, 'e');
  auto mismatch         = activities.schedule(request);
  REQUIRE_FALSE(mismatch.has_value());
  CHECK(mismatch.error().code() == error_code::conflict);
}

TEST_CASE("heartbeat and completion require the current lease generation", "[store][activity][lease]") {
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("complete");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000000110", "01990000-0000-7000-8000-000000000111",
                                "01990000-0000-7000-8000-000000000112", "01990000-0000-7000-8000-000000000113",
                                "01990000-0000-7000-8000-000000000190");
  auto scheduled =
      activities.schedule(schedule_request(run, "01990000-0000-7000-8000-000000000120", "01990000-0000-7000-8000-000000000121",
                                           "complete-one", centurion::engine::store::activity_effect::idempotent, 'f', 10));
  REQUIRE(scheduled.has_value());
  auto claimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000122", "worker-one", 20, 40));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  CHECK((**claimed).activity_.lease_generation_ == 1U);
  CHECK((**claimed).attempt_.ordinal_ == 1U);

  auto heartbeat = activities.heartbeat(centurion::engine::store::activity_heartbeat{
      .activity_id_      = (**claimed).activity_.id_,
      .attempt_id_       = (**claimed).attempt_.id_,
      .worker_id_        = (**claimed).attempt_.worker_id_,
      .lease_generation_ = 1,
      .now_              = activity_time(30),
      .lease_expires_at_ = activity_time(60),
  });
  REQUIRE(heartbeat.has_value());
  CHECK(heartbeat->heartbeat_at_ == activity_time(30));

  auto stale_heartbeat = activities.heartbeat(centurion::engine::store::activity_heartbeat{
      .activity_id_      = (**claimed).activity_.id_,
      .attempt_id_       = (**claimed).attempt_.id_,
      .worker_id_        = (**claimed).attempt_.worker_id_,
      .lease_generation_ = 2,
      .now_              = activity_time(31),
      .lease_expires_at_ = activity_time(61),
  });
  REQUIRE_FALSE(stale_heartbeat.has_value());
  CHECK(stale_heartbeat.error().code() == error_code::conflict);

  auto completed = activities.complete(complete_request(**claimed, "01990000-0000-7000-8000-000000000123", 50));
  INFO((completed.has_value() ? std::string_view{} : completed.error().message()));
  REQUIRE(completed.has_value());
  CHECK(completed->status_ == centurion::engine::store::activity_status::completed);
  CHECK_FALSE(completed->lease_owner_.has_value());

  auto attempts = activities.attempts(completed->id_);
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 1U);
  CHECK(attempts->front().status_ == centurion::engine::store::attempt_status::completed);
  auto resumed = workflows.run(run.id_);
  REQUIRE(resumed.has_value());
  REQUIRE(resumed->has_value());
  CHECK((**resumed).status_ == centurion::engine::store::run_status::runnable);
  CHECK((**resumed).last_event_sequence_ == 5U);

  auto stale_completion = activities.complete(complete_request(**claimed, "01990000-0000-7000-8000-000000000124", 51));
  REQUIRE_FALSE(stale_completion.has_value());
  CHECK(stale_completion.error().code() == error_code::conflict);
}

TEST_CASE("dispatched cancellation retains and fences uncertain resource settlement", "[store][activity][budget]") {
  centurion::engine::store::testing::file_database workspace("resource-budget");
  const auto                                       database_path = workspace.database_path();
  const auto                                       run_id        = std::string("01990000-0000-7000-8000-000000000d10");
  const auto                                       attempt_id    = std::string("01990000-0000-7000-8000-000000000d22");

  {
    auto connection = open_activity_database(database_path);
    migrate_activity_database(connection);
    centurion::engine::store::workflow_repository workflows(connection);
    centurion::engine::store::activity_repository activities(connection);
    insert_activity_definition(workflows);
    auto run = create_running_run(
        workflows, run_id, "01990000-0000-7000-8000-000000000d11", "01990000-0000-7000-8000-000000000d12",
        "01990000-0000-7000-8000-000000000d13", "01990000-0000-7000-8000-000000000d90",
        R"json({"activity_concurrency":1,"attempt_ceiling":2,"evidence_bytes":64,"input_bytes":64,"result_bytes":64,"run_deadline_ms":1800000})json",
        R"json({"fingerprint":"d81d52b0ecdf5bc14b2d397e5079a01788bcf171987750c62ddc1f4a9d70cd6f","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json");
    REQUIRE(activities
                .schedule(schedule_request(run, "01990000-0000-7000-8000-000000000d20", "01990000-0000-7000-8000-000000000d21",
                                           "budget-one", centurion::engine::store::activity_effect::idempotent, 'd', 10))
                .has_value());
    auto claimed = activities.claim_next(claim_request(attempt_id, "worker-budget", 20, 40));
    REQUIRE(claimed.has_value());
    REQUIRE(claimed->has_value());
    REQUIRE(activities
                .record_dispatch({
                    .activity_id_      = (**claimed).activity_.id_,
                    .attempt_id_       = (**claimed).attempt_.id_,
                    .worker_id_        = (**claimed).attempt_.worker_id_,
                    .lease_generation_ = (**claimed).activity_.lease_generation_,
                    .state_            = centurion::engine::store::dispatch_state::dispatched,
                    .observed_at_      = activity_time(30),
                })
                .has_value());
    REQUIRE(activities.cancel(cancel_request((**claimed).activity_.id_, "01990000-0000-7000-8000-000000000d23", 35)).has_value());
    auto uncertain = activities.resource_reservation(attempt_id);
    REQUIRE(uncertain.has_value());
    REQUIRE(uncertain->has_value());
    CHECK((**uncertain).status_ == "uncertain");
    REQUIRE(connection.close().has_value());
  }

  auto                                          connection = open_activity_database(database_path, false);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          uncertain = activities.resource_reservation(attempt_id);
  REQUIRE(uncertain.has_value());
  REQUIRE(uncertain->has_value());
  CHECK((**uncertain).status_ == "uncertain");

  auto resumed = workflows.transition_run({
      .run_id_             = run_id,
      .expected_status_    = centurion::engine::store::run_status::runnable,
      .expected_sequence_  = 5,
      .target_status_      = centurion::engine::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "01990000-0000-7000-8000-000000000d24",
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = "01990000-0000-7000-8000-000000000d90",
      .payload_json_       = "{}",
      .created_at_         = activity_time(40),
  });
  REQUIRE(resumed.has_value());
  REQUIRE(activities
              .schedule(schedule_request(*resumed, "01990000-0000-7000-8000-000000000d25", "01990000-0000-7000-8000-000000000d26",
                                         "budget-two", centurion::engine::store::activity_effect::idempotent, 'e', 41))
              .has_value());
  // The uncertain reservation still holds capacity: nothing is claimed until it settles (ADR-0012).
  auto blocked = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000d27", "worker-blocked", 42, 60));
  REQUIRE(blocked.has_value());
  CHECK_FALSE(blocked->has_value());

  const auto reconciliation = centurion::engine::store::reconcile_activity_resource_request{
      .attempt_id_               = attempt_id,
      .input_bytes_used_         = (**uncertain).input_bytes_reserved_,
      .result_bytes_used_        = 0,
      .evidence_bytes_used_      = 2,
      .completion_evidence_json_ = "{}",
      .settled_at_               = activity_time(60),
  };
  REQUIRE(activities.reconcile_resource(reconciliation).has_value());
  REQUIRE(activities.reconcile_resource(reconciliation).has_value());
  auto budget = activities.resource_budget(run_id);
  REQUIRE(budget.has_value());
  REQUIRE(budget->has_value());
  CHECK((**budget).settled_attempts_ == 1U);
  CHECK((**budget).input_bytes_used_ == reconciliation.input_bytes_used_);
  CHECK((**budget).evidence_bytes_used_ == reconciliation.completion_evidence_json_.size());
  auto equivalent_evidence                      = reconciliation;
  equivalent_evidence.completion_evidence_json_ = R"json({ })json";
  equivalent_evidence.evidence_bytes_used_      = equivalent_evidence.completion_evidence_json_.size();
  auto noncanonical_reconciliation              = activities.reconcile_resource(equivalent_evidence);
  REQUIRE_FALSE(noncanonical_reconciliation.has_value());
  CHECK(noncanonical_reconciliation.error().code() == centurion::engine::store::error_code::invalid_data);
  auto conflicting                      = reconciliation;
  conflicting.evidence_bytes_used_      = 1;
  conflicting.completion_evidence_json_ = R"json({"different":true})json";
  CHECK_FALSE(activities.reconcile_resource(conflicting).has_value());
  auto stale        = reconciliation;
  stale.attempt_id_ = "01990000-0000-7000-8000-000000000d28";
  CHECK_FALSE(activities.reconcile_resource(stale).has_value());
  auto settled = activities.resource_reservation(attempt_id);
  REQUIRE(settled.has_value());
  REQUIRE(settled->has_value());
  CHECK_FALSE((**settled).overran_);
}

TEST_CASE("reconciled usage above its reservation settles in full and is marked an overrun", "[store][activity][budget]") {
  // ADR-0024: reconciled usage describes an effect that already happened. Result and evidence bytes over
  // the reservation are charged in full and marked; input, known before the attempt ran, stays bounded.
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("reconciled-overrun");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000007010", "01990000-0000-7000-8000-000000007011",
                                "01990000-0000-7000-8000-000000007012", "01990000-0000-7000-8000-000000007013",
                                "01990000-0000-7000-8000-000000007090");
  REQUIRE(activities
              .schedule(schedule_request(run, "01990000-0000-7000-8000-000000007020", "01990000-0000-7000-8000-000000007021",
                                         "overrun", centurion::engine::store::activity_effect::idempotent, 'f', 10))
              .has_value());
  const auto attempt_id               = std::string("01990000-0000-7000-8000-000000007022");
  auto       request                  = claim_request(attempt_id, "worker-overrun", 20, 40);
  request.result_bytes_reservation_   = 4U;
  request.evidence_bytes_reservation_ = 4U;
  auto claimed                        = activities.claim_next(request);
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  REQUIRE(activities
              .record_dispatch({
                  .activity_id_      = (**claimed).activity_.id_,
                  .attempt_id_       = (**claimed).attempt_.id_,
                  .worker_id_        = (**claimed).attempt_.worker_id_,
                  .lease_generation_ = (**claimed).activity_.lease_generation_,
                  .state_            = centurion::engine::store::dispatch_state::dispatched,
                  .observed_at_      = activity_time(30),
              })
              .has_value());
  REQUIRE(activities.cancel(cancel_request((**claimed).activity_.id_, "01990000-0000-7000-8000-000000007023", 35)).has_value());
  auto uncertain = activities.resource_reservation(attempt_id);
  REQUIRE(uncertain.has_value());
  REQUIRE(uncertain->has_value());
  REQUIRE((**uncertain).status_ == "uncertain");

  const auto evidence       = std::string(R"json({"bytes":"measured"})json");
  const auto reconciliation = centurion::engine::store::reconcile_activity_resource_request{
      .attempt_id_               = attempt_id,
      .input_bytes_used_         = (**uncertain).input_bytes_reserved_,
      .result_bytes_used_        = 100,
      .evidence_bytes_used_      = evidence.size(),
      .completion_evidence_json_ = evidence,
      .settled_at_               = activity_time(60),
  };

  // Input over its reservation is a caller error and changes nothing.
  auto too_much_input = reconciliation;
  too_much_input.input_bytes_used_ += 1U;
  auto refused = activities.reconcile_resource(too_much_input);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == error_code::conflict);
  auto still = activities.resource_reservation(attempt_id);
  REQUIRE(still.has_value());
  REQUIRE(still->has_value());
  CHECK((**still).status_ == "uncertain");

  // Result and evidence over theirs settle in full, once.
  REQUIRE(activities.reconcile_resource(reconciliation).has_value());
  REQUIRE(activities.reconcile_resource(reconciliation).has_value());
  auto settled = activities.resource_reservation(attempt_id);
  REQUIRE(settled.has_value());
  REQUIRE(settled->has_value());
  CHECK((**settled).status_ == "settled");
  CHECK((**settled).overran_);
  auto budget = activities.resource_budget(run.id_);
  REQUIRE(budget.has_value());
  REQUIRE(budget->has_value());
  CHECK((**budget).settled_attempts_ == 1U);
  CHECK((**budget).result_bytes_used_ == 100U);
  CHECK((**budget).evidence_bytes_used_ == evidence.size());
}

TEST_CASE("root descendants reserve UTF-8 bytes and settle aggregate capacity", "[store][activity][budget][utf8]") {
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("aggregate-resource-budget");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  const auto root = create_running_run(
      workflows, "01990000-0000-7000-8000-000000000f10", "01990000-0000-7000-8000-000000000f11",
      "01990000-0000-7000-8000-000000000f12", "01990000-0000-7000-8000-000000000f13", "01990000-0000-7000-8000-000000000f90",
      R"json({"activity_concurrency":2,"attempt_ceiling":3,"evidence_bytes":64,"input_bytes":128,"result_bytes":64,"run_deadline_ms":1800000})json",
      R"json({"fingerprint":"08baa244773893a79586cb66da47152daaf9327ff6a49f71d6fa7ae466f0fb2c","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json");
  const auto first  = create_running_child_run(workflows, root, "01990000-0000-7000-8000-000000000f20", "child-one",
                                               "01990000-0000-7000-8000-000000000f21", "01990000-0000-7000-8000-000000000f22",
                                               "01990000-0000-7000-8000-000000000f23", "01990000-0000-7000-8000-000000000f90");
  const auto second = create_running_child_run(workflows, root, "01990000-0000-7000-8000-000000000f30", "child-two",
                                               "01990000-0000-7000-8000-000000000f31", "01990000-0000-7000-8000-000000000f32",
                                               "01990000-0000-7000-8000-000000000f33", "01990000-0000-7000-8000-000000000f90");

  auto first_request = schedule_request(first, "01990000-0000-7000-8000-000000000f24", "01990000-0000-7000-8000-000000000f25",
                                        "aggregate-one", centurion::engine::store::activity_effect::idempotent, 'f', 10);
  first_request.input_json_ = R"json({"text":"ééééééééééééééééééé"})json";
  auto second_request = schedule_request(second, "01990000-0000-7000-8000-000000000f34", "01990000-0000-7000-8000-000000000f35",
                                         "aggregate-two", centurion::engine::store::activity_effect::idempotent, 'a', 11);
  second_request.input_json_ = R"json({"text":"ééééééééééééééééééé"})json";
  REQUIRE(activities.schedule(first_request).has_value());
  REQUIRE(activities.schedule(second_request).has_value());

  auto first_claim = activities.claim_next(centurion::engine::store::claim_activity_request{
      .worker_id_                  = "worker-aggregate-one",
      .attempt_id_                 = "01990000-0000-7000-8000-000000000f26",
      .now_                        = activity_time(20),
      .lease_expires_at_           = activity_time(60),
      .result_bytes_reservation_   = 40U,
      .evidence_bytes_reservation_ = 40U,
      .served_                     = centurion::engine::store::testing::every_effect("fake.activity")});
  REQUIRE(first_claim.has_value());
  REQUIRE(first_claim->has_value());
  REQUIRE((**first_claim).reservation_.has_value());
  CHECK((**first_claim).reservation_->input_bytes_reserved_ == first_request.input_json_.size());
  CHECK((**first_claim).reservation_->input_bytes_reserved_ > 40U);

  auto aggregate_blocked = activities.claim_next(centurion::engine::store::claim_activity_request{
      .worker_id_                  = "worker-aggregate-two",
      .attempt_id_                 = "01990000-0000-7000-8000-000000000f36",
      .now_                        = activity_time(21),
      .lease_expires_at_           = activity_time(60),
      .result_bytes_reservation_   = 40U,
      .evidence_bytes_reservation_ = 40U,
      .served_                     = centurion::engine::store::testing::every_effect("fake.activity")});
  // The first attempt's reservation holds the bytes: nothing is claimed until it settles (ADR-0012).
  REQUIRE(aggregate_blocked.has_value());
  CHECK_FALSE(aggregate_blocked->has_value());

  auto completion           = complete_request(**first_claim, "01990000-0000-7000-8000-000000000f27", 40);
  completion.evidence_json_ = "{}";
  REQUIRE(activities.complete(completion).has_value());
  REQUIRE(activities.complete(completion).has_value());
  auto budget = activities.resource_budget(root.id_);
  REQUIRE(budget.has_value());
  REQUIRE(budget->has_value());
  CHECK((**budget).result_bytes_used_ == completion.result_json_.size());
  CHECK((**budget).evidence_bytes_used_ == completion.evidence_json_.size());
  CHECK((**budget).settled_attempts_ == 1U);

  auto second_claim = activities.claim_next(centurion::engine::store::claim_activity_request{
      .worker_id_                  = "worker-aggregate-two",
      .attempt_id_                 = "01990000-0000-7000-8000-000000000f36",
      .now_                        = activity_time(41),
      .lease_expires_at_           = activity_time(70),
      .result_bytes_reservation_   = 40U,
      .evidence_bytes_reservation_ = 40U,
      .served_                     = centurion::engine::store::testing::every_effect("fake.activity")});
  REQUIRE(second_claim.has_value());
  REQUIRE(second_claim->has_value());
  REQUIRE((**second_claim).reservation_.has_value());
  CHECK((**second_claim).reservation_->run_id_ == root.id_);
}

TEST_CASE("completed activity reuses only its canonical result and evidence", "[store][activity][budget]") {
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("completion-canonical");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000000e10", "01990000-0000-7000-8000-000000000e11",
                                "01990000-0000-7000-8000-000000000e12", "01990000-0000-7000-8000-000000000e13",
                                "01990000-0000-7000-8000-000000000e90");
  REQUIRE(activities
              .schedule(schedule_request(run, "01990000-0000-7000-8000-000000000e20", "01990000-0000-7000-8000-000000000e21",
                                         "canonical-result", centurion::engine::store::activity_effect::idempotent, 'e', 10))
              .has_value());
  auto claimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000e22", "worker-canonical", 20, 60));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  auto completion           = complete_request(**claimed, "01990000-0000-7000-8000-000000000e23", 40);
  completion.evidence_json_ = R"json({"receipt":"abc"})json";
  REQUIRE(activities.complete(completion).has_value());
  REQUIRE(activities.complete(completion).has_value());

  auto equivalent_evidence           = completion;
  equivalent_evidence.evidence_json_ = R"json({ "receipt":"abc"})json";
  auto noncanonical_evidence         = activities.complete(equivalent_evidence);
  REQUIRE_FALSE(noncanonical_evidence.has_value());
  CHECK(noncanonical_evidence.error().code() == error_code::invalid_data);
  auto equivalent_result         = completion;
  equivalent_result.result_json_ = R"json({"value": "done"})json";
  auto noncanonical_result       = activities.complete(equivalent_result);
  REQUIRE_FALSE(noncanonical_result.has_value());
  CHECK(noncanonical_result.error().code() == error_code::invalid_data);
  auto changed_evidence           = completion;
  changed_evidence.evidence_json_ = R"json({"receipt":"changed"})json";
  auto evidence_conflict          = activities.complete(changed_evidence);
  REQUIRE_FALSE(evidence_conflict.has_value());
  CHECK(evidence_conflict.error().code() == error_code::conflict);
  auto changed_result         = completion;
  changed_result.result_json_ = R"json({"value":"changed"})json";
  auto result_conflict        = activities.complete(changed_result);
  REQUIRE_FALSE(result_conflict.has_value());
  CHECK(result_conflict.error().code() == error_code::conflict);
}

TEST_CASE("resource claims reject zero fallback capacity and retain the activity before dispatch", "[store][activity][budget]") {
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("zero-resource-reservation");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(
      workflows, "01990000-0000-7000-8000-000000000e40", "01990000-0000-7000-8000-000000000e41",
      "01990000-0000-7000-8000-000000000e42", "01990000-0000-7000-8000-000000000e43", "01990000-0000-7000-8000-000000000e90",
      R"json({"activity_concurrency":4,"attempt_ceiling":4,"evidence_bytes":1,"input_bytes":64,"result_bytes":1,"run_deadline_ms":1800000})json",
      R"json({"fingerprint":"b1787c5782b633529ee26fbfa5464fe5f5f00ea54ad58fb6850311a4ff45bca7","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json");
  auto scheduled =
      activities.schedule(schedule_request(run, "01990000-0000-7000-8000-000000000e44", "01990000-0000-7000-8000-000000000e45",
                                           "zero-fallback", centurion::engine::store::activity_effect::idempotent, 'e', 10));
  REQUIRE(scheduled.has_value());

  auto fallback = activities.claim_next({.worker_id_        = "worker-zero-fallback",
                                         .attempt_id_       = "01990000-0000-7000-8000-000000000e46",
                                         .now_              = activity_time(20),
                                         .lease_expires_at_ = activity_time(60),
                                         .served_           = centurion::engine::store::testing::every_effect("fake.activity")});
  // A zero share per attempt claims nothing, so a worker that reserves some may (ADR-0012).
  REQUIRE(fallback.has_value());
  CHECK_FALSE(fallback->has_value());

  auto explicit_zero = activities.claim_next({.worker_id_                  = "worker-explicit-zero",
                                              .attempt_id_                 = "01990000-0000-7000-8000-000000000e47",
                                              .now_                        = activity_time(21),
                                              .lease_expires_at_           = activity_time(60),
                                              .result_bytes_reservation_   = 0U,
                                              .evidence_bytes_reservation_ = 0U,
                                              .served_ = centurion::engine::store::testing::every_effect("fake.activity")});
  REQUIRE(explicit_zero.has_value());
  CHECK_FALSE(explicit_zero->has_value());
  auto pending = activities.find(scheduled->id_);
  REQUIRE(pending.has_value());
  REQUIRE(pending->has_value());
  CHECK((**pending).status_ == centurion::engine::store::activity_status::pending);
  auto attempts = activities.attempts(scheduled->id_);
  REQUIRE(attempts.has_value());
  CHECK(attempts->empty());

  auto minimum = activities.claim_next({.worker_id_                  = "worker-minimum",
                                        .attempt_id_                 = "01990000-0000-7000-8000-000000000e48",
                                        .now_                        = activity_time(22),
                                        .lease_expires_at_           = activity_time(60),
                                        .result_bytes_reservation_   = 1U,
                                        .evidence_bytes_reservation_ = 1U,
                                        .served_ = centurion::engine::store::testing::every_effect("fake.activity")});
  REQUIRE(minimum.has_value());
  REQUIRE(minimum->has_value());
  REQUIRE((**minimum).reservation_.has_value());
  CHECK((**minimum).reservation_->result_bytes_reserved_ == 1U);
  CHECK((**minimum).reservation_->evidence_bytes_reserved_ == 1U);
  auto completion           = complete_request(**minimum, "01990000-0000-7000-8000-000000000e49", 40);
  completion.result_json_   = "0";
  completion.evidence_json_ = "0";
  REQUIRE(activities.complete(completion).has_value());
}

TEST_CASE("invalid completion event rolls back result and attempt", "[store][activity][transaction]") {
  centurion::engine::store::testing::memory_database workspace("completion-rollback");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000000210", "01990000-0000-7000-8000-000000000211",
                                "01990000-0000-7000-8000-000000000212", "01990000-0000-7000-8000-000000000213",
                                "01990000-0000-7000-8000-000000000290");
  REQUIRE(activities
              .schedule(schedule_request(run, "01990000-0000-7000-8000-000000000220", "01990000-0000-7000-8000-000000000221",
                                         "rollback-one", centurion::engine::store::activity_effect::pure, '1', 10))
              .has_value());
  auto claimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000222", "worker-two", 20, 60));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());

  auto invalid_request                = complete_request(**claimed, "01990000-0000-7000-8000-000000000223", 40);
  invalid_request.event_payload_json_ = "not-json";
  auto rejected                       = activities.complete(invalid_request);
  REQUIRE_FALSE(rejected.has_value());

  auto activity = activities.find((**claimed).activity_.id_);
  REQUIRE(activity.has_value());
  REQUIRE(activity->has_value());
  CHECK((**activity).status_ == centurion::engine::store::activity_status::running);
  auto attempts = activities.attempts((**activity).id_);
  REQUIRE(attempts.has_value());
  CHECK(attempts->front().status_ == centurion::engine::store::attempt_status::running);
  auto waiting = workflows.run(run.id_);
  REQUIRE(waiting.has_value());
  REQUIRE(waiting->has_value());
  CHECK((**waiting).status_ == centurion::engine::store::run_status::waiting_activity);
}

TEST_CASE("concurrent claims create exactly one attempt", "[store][activity][concurrency]") {
  centurion::engine::store::testing::file_database workspace("claim-race");
  const auto                                       database_path = workspace.database_path();
  auto                                             owner         = open_activity_database(database_path);
  migrate_activity_database(owner);
  centurion::engine::store::workflow_repository workflows(owner);
  centurion::engine::store::activity_repository owner_activities(owner);
  insert_activity_definition(workflows);
  auto run       = create_running_run(workflows, "01990000-0000-7000-8000-000000000310", "01990000-0000-7000-8000-000000000311",
                                      "01990000-0000-7000-8000-000000000312", "01990000-0000-7000-8000-000000000313",
                                      "01990000-0000-7000-8000-000000000390");
  auto scheduled = owner_activities.schedule(schedule_request(run, "01990000-0000-7000-8000-000000000320",
                                                              "01990000-0000-7000-8000-000000000321", "claim-one",
                                                              centurion::engine::store::activity_effect::pure, '2', 10));
  REQUIRE(scheduled.has_value());

  auto                                          first_connection  = open_activity_database(database_path, false);
  auto                                          second_connection = open_activity_database(database_path, false);
  centurion::engine::store::activity_repository first_repository(first_connection);
  centurion::engine::store::activity_repository second_repository(second_connection);
  std::barrier                                  gate(3);
  std::optional<std::expected<std::optional<centurion::engine::store::activity_claim>, centurion::engine::store::error>>
      first_result;
  std::optional<std::expected<std::optional<centurion::engine::store::activity_claim>, centurion::engine::store::error>>
      second_result;

  std::jthread first([&] {
    gate.arrive_and_wait();
    first_result = first_repository.claim_next(claim_request("01990000-0000-7000-8000-000000000322", "worker-three", 20, 60));
  });
  std::jthread second([&] {
    gate.arrive_and_wait();
    second_result = second_repository.claim_next(claim_request("01990000-0000-7000-8000-000000000323", "worker-four", 20, 60));
  });
  gate.arrive_and_wait();
  first.join();
  second.join();

  REQUIRE(first_result.has_value());
  REQUIRE(second_result.has_value());
  REQUIRE(first_result->has_value());
  REQUIRE(second_result->has_value());
  const auto claimed_count =
      static_cast<int>(first_result->value().has_value()) + static_cast<int>(second_result->value().has_value());
  CHECK(claimed_count == 1);
  auto attempts = owner_activities.attempts(scheduled->id_);
  REQUIRE(attempts.has_value());
  CHECK(attempts->size() == 1U);
}

TEST_CASE("expired leases retry safe effects and fence unsafe effects", "[store][activity][recovery]") {
  using centurion::engine::store::activity_effect;
  using centurion::engine::store::activity_status;
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("lease-recovery");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);

  auto safe_run   = create_running_run(workflows, "01990000-0000-7000-8000-000000000410", "01990000-0000-7000-8000-000000000411",
                                       "01990000-0000-7000-8000-000000000412", "01990000-0000-7000-8000-000000000413",
                                       "01990000-0000-7000-8000-000000000490");
  auto unsafe_run = create_running_run(workflows, "01990000-0000-7000-8000-000000000510", "01990000-0000-7000-8000-000000000511",
                                       "01990000-0000-7000-8000-000000000512", "01990000-0000-7000-8000-000000000513",
                                       "01990000-0000-7000-8000-000000000590");
  auto safe       = activities.schedule(schedule_request(safe_run, "01990000-0000-7000-8000-000000000420",
                                                         "01990000-0000-7000-8000-000000000421", "safe-effect",
                                                         activity_effect::idempotent, '3', 10));
  auto unsafe     = activities.schedule(schedule_request(unsafe_run, "01990000-0000-7000-8000-000000000520",
                                                         "01990000-0000-7000-8000-000000000521", "unsafe-effect",
                                                         activity_effect::unsafe, '4', 11));
  REQUIRE(safe.has_value());
  REQUIRE(unsafe.has_value());

  auto safe_claim   = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000422", "worker-safe", 20, 40));
  auto unsafe_claim = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000522", "worker-unsafe", 20, 40));
  REQUIRE(safe_claim.has_value());
  REQUIRE(safe_claim->has_value());
  REQUIRE(unsafe_claim.has_value());
  REQUIRE(unsafe_claim->has_value());

  auto ambiguous = activities.record_dispatch(centurion::engine::store::activity_dispatch{
      .activity_id_      = (**unsafe_claim).activity_.id_,
      .attempt_id_       = (**unsafe_claim).attempt_.id_,
      .worker_id_        = (**unsafe_claim).attempt_.worker_id_,
      .lease_generation_ = (**unsafe_claim).activity_.lease_generation_,
      .state_            = centurion::engine::store::dispatch_state::ambiguous,
      .observed_at_      = activity_time(30),
  });
  REQUIRE(ambiguous.has_value());

  auto recovered = activities.recover_expired(activity_time(50));
  INFO((recovered.has_value() ? std::string_view{} : recovered.error().message()));
  REQUIRE(recovered.has_value());
  CHECK(recovered->retryable_ == 1U);
  CHECK(recovered->reconciliation_required_ == 1U);

  auto safe_after   = activities.find(safe->id_);
  auto unsafe_after = activities.find(unsafe->id_);
  REQUIRE(safe_after.has_value());
  REQUIRE(safe_after->has_value());
  REQUIRE(unsafe_after.has_value());
  REQUIRE(unsafe_after->has_value());
  CHECK((**safe_after).status_ == activity_status::pending);
  CHECK((**unsafe_after).status_ == activity_status::reconciliation_required);

  auto stale = activities.complete(complete_request(**safe_claim, "01990000-0000-7000-8000-000000000423", 51));
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().code() == error_code::conflict);

  auto reclaimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000424", "worker-safe-two", 52, 80));
  REQUIRE(reclaimed.has_value());
  REQUIRE(reclaimed->has_value());
  CHECK((**reclaimed).activity_.id_ == safe->id_);
  CHECK((**reclaimed).activity_.lease_generation_ == 2U);
  CHECK((**reclaimed).attempt_.ordinal_ == 2U);
  auto no_unsafe_claim = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000524", "worker-no-unsafe", 52, 80));
  REQUIRE(no_unsafe_claim.has_value());
  CHECK_FALSE(no_unsafe_claim->has_value());
}

TEST_CASE("durable retry timers survive restart and release a new attempt", "[store][activity][retry][timer]") {
  centurion::engine::store::testing::file_database workspace("durable-retry");
  const auto                                       database_path = workspace.database_path();
  const auto                                       activity_id   = std::string("01990000-0000-7000-8000-000000000620");

  {
    auto connection = open_activity_database(database_path);
    migrate_activity_database(connection);
    centurion::engine::store::workflow_repository workflows(connection);
    centurion::engine::store::activity_repository activities(connection);
    insert_activity_definition(workflows);
    auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000000610", "01990000-0000-7000-8000-000000000611",
                                  "01990000-0000-7000-8000-000000000612", "01990000-0000-7000-8000-000000000613",
                                  "01990000-0000-7000-8000-000000000690");
    REQUIRE(activities
                .schedule(schedule_request(run, activity_id, "01990000-0000-7000-8000-000000000621", "retry-one",
                                           centurion::engine::store::activity_effect::idempotent, '5', 10))
                .has_value());
    auto claimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000622", "worker-retry", 20, 60));
    REQUIRE(claimed.has_value());
    REQUIRE(claimed->has_value());
    REQUIRE(activities
                .record_dispatch(centurion::engine::store::activity_dispatch{
                    .activity_id_      = activity_id,
                    .attempt_id_       = (**claimed).attempt_.id_,
                    .worker_id_        = (**claimed).attempt_.worker_id_,
                    .lease_generation_ = (**claimed).activity_.lease_generation_,
                    .state_            = centurion::engine::store::dispatch_state::dispatched,
                    .observed_at_      = activity_time(30),
                })
                .has_value());
    auto failed = activities.fail(
        fail_request(**claimed, "01990000-0000-7000-8000-000000000623", 40, "01990000-0000-7000-8000-000000000624", 80));
    INFO((failed.has_value() ? std::string_view{} : failed.error().message()));
    REQUIRE(failed.has_value());
    CHECK(failed->status_ == centurion::engine::store::activity_status::waiting_retry);
    CHECK(failed->next_attempt_at_ == activity_time(80));
    auto timers = activities.timers(activity_id);
    REQUIRE(timers.has_value());
    REQUIRE(timers->size() == 1U);
    CHECK(timers->front().status_ == centurion::engine::store::timer_status::pending);
  }

  auto                                          connection = open_activity_database(database_path, false);
  centurion::engine::store::activity_repository activities(connection);
  REQUIRE(activities.fire_due_timers(activity_time(79)).value() == 0U);
  REQUIRE(activities.fire_due_timers(activity_time(80)).value() == 1U);
  auto timers = activities.timers(activity_id);
  REQUIRE(timers.has_value());
  REQUIRE(timers->size() == 1U);
  CHECK(timers->front().status_ == centurion::engine::store::timer_status::fired);
  CHECK(timers->front().fired_at_ == activity_time(80));
  auto reclaimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000625", "worker-retry-two", 81, 120));
  REQUIRE(reclaimed.has_value());
  REQUIRE(reclaimed->has_value());
  CHECK((**reclaimed).activity_.id_ == activity_id);
  CHECK((**reclaimed).activity_.lease_generation_ == 2U);
  CHECK((**reclaimed).attempt_.ordinal_ == 2U);
}

TEST_CASE("unsafe dispatched failure requires reconciliation instead of retry", "[store][activity][retry][safety]") {
  centurion::engine::store::testing::memory_database workspace("unsafe-failure");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000000710", "01990000-0000-7000-8000-000000000711",
                                "01990000-0000-7000-8000-000000000712", "01990000-0000-7000-8000-000000000713",
                                "01990000-0000-7000-8000-000000000790");
  REQUIRE(activities
              .schedule(schedule_request(run, "01990000-0000-7000-8000-000000000720", "01990000-0000-7000-8000-000000000721",
                                         "unsafe-failure", centurion::engine::store::activity_effect::unsafe, '6', 10))
              .has_value());
  auto claimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000722", "worker-unsafe", 20, 60));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  REQUIRE(activities
              .record_dispatch(centurion::engine::store::activity_dispatch{
                  .activity_id_      = (**claimed).activity_.id_,
                  .attempt_id_       = (**claimed).attempt_.id_,
                  .worker_id_        = (**claimed).attempt_.worker_id_,
                  .lease_generation_ = (**claimed).activity_.lease_generation_,
                  .state_            = centurion::engine::store::dispatch_state::ambiguous,
                  .observed_at_      = activity_time(30),
              })
              .has_value());
  auto failed = activities.fail(
      fail_request(**claimed, "01990000-0000-7000-8000-000000000723", 40, "01990000-0000-7000-8000-000000000724", 80));
  REQUIRE(failed.has_value());
  CHECK(failed->status_ == centurion::engine::store::activity_status::reconciliation_required);
  auto timers = activities.timers(failed->id_);
  REQUIRE(timers.has_value());
  CHECK(timers->empty());
  auto waiting = workflows.run(run.id_);
  REQUIRE(waiting.has_value());
  REQUIRE(waiting->has_value());
  CHECK((**waiting).status_ == centurion::engine::store::run_status::waiting_activity);
  auto events = workflows.events(run.id_);
  REQUIRE(events.has_value());
  CHECK(events->back().event_type_ == "activity.reconciliation_required");
}

TEST_CASE("non-retryable failure resumes the workflow with a terminal activity", "[store][activity][failure]") {
  centurion::engine::store::testing::memory_database workspace("terminal-failure");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000000910", "01990000-0000-7000-8000-000000000911",
                                "01990000-0000-7000-8000-000000000912", "01990000-0000-7000-8000-000000000913",
                                "01990000-0000-7000-8000-000000000990");
  REQUIRE(activities
              .schedule(schedule_request(run, "01990000-0000-7000-8000-000000000920", "01990000-0000-7000-8000-000000000921",
                                         "terminal-failure", centurion::engine::store::activity_effect::pure, '8', 10))
              .has_value());
  auto claimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000922", "worker-failure", 20, 60));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  auto failed = activities.fail(fail_request(**claimed, "01990000-0000-7000-8000-000000000923", 40));
  REQUIRE(failed.has_value());
  CHECK(failed->status_ == centurion::engine::store::activity_status::failed);
  CHECK(failed->completed_at_ == activity_time(40));
  auto resumed = workflows.run(run.id_);
  REQUIRE(resumed.has_value());
  REQUIRE(resumed->has_value());
  CHECK((**resumed).status_ == centurion::engine::store::run_status::runnable);
  auto events = workflows.events(run.id_);
  REQUIRE(events.has_value());
  CHECK(events->back().event_type_ == "activity.failed");
}

TEST_CASE("cancellation closes the attempt and fences a late completion", "[store][activity][cancel][race]") {
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("cancel-race");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000000810", "01990000-0000-7000-8000-000000000811",
                                "01990000-0000-7000-8000-000000000812", "01990000-0000-7000-8000-000000000813",
                                "01990000-0000-7000-8000-000000000890");
  REQUIRE(activities
              .schedule(schedule_request(run, "01990000-0000-7000-8000-000000000820", "01990000-0000-7000-8000-000000000821",
                                         "cancel-one", centurion::engine::store::activity_effect::idempotent, '7', 10))
              .has_value());
  auto claimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000822", "worker-cancel", 20, 60));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  auto cancelled = activities.cancel(cancel_request((**claimed).activity_.id_, "01990000-0000-7000-8000-000000000823", 40));
  INFO((cancelled.has_value() ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->status_ == centurion::engine::store::activity_status::cancelled);
  auto attempts = activities.attempts(cancelled->id_);
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 1U);
  CHECK(attempts->front().status_ == centurion::engine::store::attempt_status::cancelled);
  auto late = activities.complete(complete_request(**claimed, "01990000-0000-7000-8000-000000000824", 41));
  REQUIRE_FALSE(late.has_value());
  CHECK(late.error().code() == error_code::conflict);
  auto resumed = workflows.run(run.id_);
  REQUIRE(resumed.has_value());
  REQUIRE(resumed->has_value());
  CHECK((**resumed).status_ == centurion::engine::store::run_status::runnable);
}

TEST_CASE("cancellation retires a pending durable retry timer", "[store][activity][cancel][timer]") {
  centurion::engine::store::testing::memory_database workspace("cancel-timer");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011",
                                "019a0000-0000-7000-8000-000000000012", "019a0000-0000-7000-8000-000000000013",
                                "019a0000-0000-7000-8000-000000000090");
  REQUIRE(activities
              .schedule(schedule_request(run, "019a0000-0000-7000-8000-000000000020", "019a0000-0000-7000-8000-000000000021",
                                         "cancel-timer", centurion::engine::store::activity_effect::idempotent, '9', 10))
              .has_value());
  auto claimed = activities.claim_next(claim_request("019a0000-0000-7000-8000-000000000022", "worker-timer", 20, 60));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  auto failed = activities.fail(
      fail_request(**claimed, "019a0000-0000-7000-8000-000000000023", 40, "019a0000-0000-7000-8000-000000000024", 80));
  REQUIRE(failed.has_value());
  REQUIRE(failed->status_ == centurion::engine::store::activity_status::waiting_retry);
  auto cancelled = activities.cancel(cancel_request(failed->id_, "019a0000-0000-7000-8000-000000000025", 50));
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->status_ == centurion::engine::store::activity_status::cancelled);
  auto timers = activities.timers(failed->id_);
  REQUIRE(timers.has_value());
  REQUIRE(timers->size() == 1U);
  CHECK(timers->front().status_ == centurion::engine::store::timer_status::cancelled);
  CHECK(activities.fire_due_timers(activity_time(100)).value() == 0U);
}

TEST_CASE("pending activities are grouped and marked by whether the asker serves them", "[store][activity][served]") {
  centurion::engine::store::testing::memory_database workspace("pending-groups");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "019a0000-0000-7000-8000-000000000210", "019a0000-0000-7000-8000-000000000211",
                                "019a0000-0000-7000-8000-000000000212", "019a0000-0000-7000-8000-000000000213",
                                "019a0000-0000-7000-8000-000000000290");
  REQUIRE(activities
              .schedule(schedule_request(run, "019a0000-0000-7000-8000-000000000220", "019a0000-0000-7000-8000-000000000221",
                                         "grouped", centurion::engine::store::activity_effect::idempotent, '9', 10))
              .has_value());

  using centurion::engine::store::activity_effect;
  auto const served =
      activities.pending_activities({{.activity_type_ = "fake.activity", .effect_ = activity_effect::idempotent}}, {});
  REQUIRE(served.has_value());
  REQUIRE(served->size() == 1U);
  CHECK(served->front().activity_type_ == "fake.activity");
  CHECK(served->front().effect_ == activity_effect::idempotent);
  CHECK(served->front().served_);
  CHECK(served->front().activities_ == 1U);
  CHECK(served->front().runs_ == 1U);
  CHECK(served->front().oldest_created_at_ == activity_time(10));

  // The same type under another effect is not the same registration.
  auto const other_effect =
      activities.pending_activities({{.activity_type_ = "fake.activity", .effect_ = activity_effect::pure}}, {});
  REQUIRE(other_effect.has_value());
  REQUIRE(other_effect->size() == 1U);
  CHECK_FALSE(other_effect->front().served_);

  auto const elsewhere = activities.pending_activities({}, {}, "019a0000-0000-7000-8000-0000000002ff");
  REQUIRE(elsewhere.has_value());
  CHECK(elsewhere->empty());

  // Once claimed, it is no longer pending work.
  REQUIRE(activities.claim_next(claim_request("019a0000-0000-7000-8000-000000000222", "worker-groups", 20, 60)).value());
  CHECK(activities.pending_activities({}, {}).value().empty());
}

TEST_CASE("the next deadline follows leases and live retry timers", "[store][activity][deadline]") {
  centurion::engine::store::testing::memory_database workspace("deadline");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  CHECK(activities.next_deadline().value() == std::nullopt);
  auto run = create_running_run(workflows, "019a0000-0000-7000-8000-000000000110", "019a0000-0000-7000-8000-000000000111",
                                "019a0000-0000-7000-8000-000000000112", "019a0000-0000-7000-8000-000000000113",
                                "019a0000-0000-7000-8000-000000000190");
  REQUIRE(activities
              .schedule(schedule_request(run, "019a0000-0000-7000-8000-000000000120", "019a0000-0000-7000-8000-000000000121",
                                         "deadline", centurion::engine::store::activity_effect::idempotent, '9', 10))
              .has_value());
  // A pending activity is claimable now, which is work, not a deadline; its timeout is one (ADR-0020).
  CHECK(activities.next_deadline().value() == std::optional{activity_time(1'010)});

  auto claimed = activities.claim_next(claim_request("019a0000-0000-7000-8000-000000000122", "worker-deadline", 20, 60));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  CHECK(activities.next_deadline().value() == activity_time(60));

  auto failed = activities.fail(
      fail_request(**claimed, "019a0000-0000-7000-8000-000000000123", 40, "019a0000-0000-7000-8000-000000000124", 80));
  REQUIRE(failed.has_value());
  REQUIRE(failed->status_ == centurion::engine::store::activity_status::waiting_retry);
  CHECK(activities.next_deadline().value() == activity_time(80));

  // fire_due_timers skips a run under a control intent, so its timer must not be a deadline either:
  // one that has already passed would otherwise wake a scheduler on every pass.
  auto const set_intent = [&connection](std::string_view sql) {
    REQUIRE(sqlite3_exec(connection.native_handle(), std::string(sql).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
  };
  set_intent("UPDATE workflow_runs SET control_intent = 'pause', control_origin_run_id = id, control_requested_at = 45");
  CHECK(activities.next_deadline().value() == std::nullopt);
  set_intent("UPDATE workflow_runs SET control_intent = NULL, control_origin_run_id = NULL, control_requested_at = NULL");
  CHECK(activities.next_deadline().value() == activity_time(80));

  // A cancelled activity's timer is retired, so it no longer wakes anyone.
  REQUIRE(activities.cancel(cancel_request(failed->id_, "019a0000-0000-7000-8000-000000000125", 50)).has_value());
  CHECK(activities.next_deadline().value() == std::nullopt);
}

TEST_CASE("armed timers count a live retry timer, and not one of a paused run or a cancelled activity",
          "[store][activity][deadline]") {
  centurion::engine::store::testing::memory_database workspace("armed");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  CHECK(activities.armed_timers().value() == 0U);
  auto run = create_running_run(workflows, "019a0000-0000-7000-8000-000000000310", "019a0000-0000-7000-8000-000000000311",
                                "019a0000-0000-7000-8000-000000000312", "019a0000-0000-7000-8000-000000000313",
                                "019a0000-0000-7000-8000-000000000390");
  REQUIRE(activities
              .schedule(schedule_request(run, "019a0000-0000-7000-8000-000000000320", "019a0000-0000-7000-8000-000000000321",
                                         "armed", centurion::engine::store::activity_effect::idempotent, '8', 10))
              .has_value());
  // A pending activity is work, not a timer.
  CHECK(activities.armed_timers().value() == 0U);
  auto claimed = activities.claim_next(claim_request("019a0000-0000-7000-8000-000000000322", "worker-armed", 20, 60));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  auto failed = activities.fail(
      fail_request(**claimed, "019a0000-0000-7000-8000-000000000323", 40, "019a0000-0000-7000-8000-000000000324", 80));
  REQUIRE(failed.has_value());
  REQUIRE(failed->status_ == centurion::engine::store::activity_status::waiting_retry);
  CHECK(activities.armed_timers().value() == 1U);

  auto const set_intent = [&connection](std::string_view sql) {
    REQUIRE(sqlite3_exec(connection.native_handle(), std::string(sql).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
  };
  set_intent("UPDATE workflow_runs SET control_intent = 'pause', control_origin_run_id = id, control_requested_at = 45");
  CHECK(activities.armed_timers().value() == 0U);
  set_intent("UPDATE workflow_runs SET control_intent = NULL, control_origin_run_id = NULL, control_requested_at = NULL");
  CHECK(activities.armed_timers().value() == 1U);

  REQUIRE(activities.cancel(cancel_request(failed->id_, "019a0000-0000-7000-8000-000000000325", 50)).has_value());
  CHECK(activities.armed_timers().value() == 0U);
}

TEST_CASE("a running activity's result checkpoint is idempotent and fenced", "[store][activity][checkpoint]") {
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("checkpoint");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000000710", "01990000-0000-7000-8000-000000000711",
                                "01990000-0000-7000-8000-000000000712", "01990000-0000-7000-8000-000000000713",
                                "01990000-0000-7000-8000-000000000790");
  REQUIRE(activities
              .schedule(schedule_request(run, "01990000-0000-7000-8000-000000000720", "01990000-0000-7000-8000-000000000721",
                                         "checkpoint-one", centurion::engine::store::activity_effect::idempotent, 'c', 10))
              .has_value());
  auto const activity_id = std::string{"01990000-0000-7000-8000-000000000720"};

  // Not yet running: refused.
  auto early = activities.checkpoint_result(activity_id, R"json({"step":1})json");
  REQUIRE_FALSE(early.has_value());
  CHECK(early.error().code() == error_code::conflict);

  auto claimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000722", "worker-one", 20, 40));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());

  CHECK(activities.checkpoint_result(activity_id, R"json({"step":1})json").has_value());
  CHECK(activities.checkpoint_result(activity_id, R"json({"step":1})json").has_value());
  auto changed = activities.checkpoint_result(activity_id, R"json({"step":2})json");
  REQUIRE_FALSE(changed.has_value());
  CHECK(changed.error().code() == error_code::conflict);

  // Inside a caller's transaction that rolls back, the checkpoint goes with it.
  auto* raw = connection.native_handle();
  REQUIRE(centurion::engine::store::sqlite::execute_sql(raw, "UPDATE activities SET result_json = NULL", "reset").has_value());
  {
    centurion::engine::store::sqlite::writer_transaction outer(raw);
    REQUIRE(outer.begin("consumer effect").has_value());
    CHECK(activities.checkpoint_result(activity_id, R"json({"step":3})json").has_value());
  }
  CHECK(activities.checkpoint_result(activity_id, R"json({"step":4})json").has_value());
}

TEST_CASE("releasing a lease ends it now only for its current owner", "[store][activity][lease][recovery]") {
  using centurion::engine::store::activity_status;

  centurion::engine::store::testing::memory_database workspace("lease-release");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000000610", "01990000-0000-7000-8000-000000000611",
                                "01990000-0000-7000-8000-000000000612", "01990000-0000-7000-8000-000000000613",
                                "01990000-0000-7000-8000-000000000690");
  auto scheduled =
      activities.schedule(schedule_request(run, "01990000-0000-7000-8000-000000000620", "01990000-0000-7000-8000-000000000621",
                                           "release-one", centurion::engine::store::activity_effect::idempotent, '6', 10));
  REQUIRE(scheduled.has_value());
  auto claimed = activities.claim_next(claim_request("01990000-0000-7000-8000-000000000622", "worker-one", 20, 1000));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  auto const release = [&](std::string worker, std::uint64_t generation) {
    return activities.release_lease(centurion::engine::store::activity_heartbeat{
        .activity_id_      = (**claimed).activity_.id_,
        .attempt_id_       = (**claimed).attempt_.id_,
        .worker_id_        = std::move(worker),
        .lease_generation_ = generation,
        .now_              = activity_time(30),
        .lease_expires_at_ = activity_time(30),
    });
  };

  // Another worker, or a stale generation, releases nothing: the lease still holds at 40.
  REQUIRE(release("worker-two", 1).has_value());
  REQUIRE(release("worker-one", 2).has_value());
  auto held = activities.recover_expired(activity_time(40));
  REQUIRE(held.has_value());
  CHECK(held->retryable_ == 0U);

  // The owner's release ends it at 30, so recovery at 40 retries the activity, long before 1000.
  REQUIRE(release("worker-one", 1).has_value());
  auto recovered = activities.recover_expired(activity_time(40));
  REQUIRE(recovered.has_value());
  CHECK(recovered->retryable_ == 1U);
  auto after = activities.find(scheduled->id_);
  REQUIRE(after.has_value());
  REQUIRE(after->has_value());
  CHECK((**after).status_ == activity_status::pending);

  // Released twice is harmless: the activity no longer runs.
  CHECK(release("worker-one", 1).has_value());
}

TEST_CASE("a claim waits for a free slot of a type with a limit, per worker (ADR-0017)", "[store][activity][claim][limit]") {
  centurion::engine::store::testing::memory_database workspace("lane-limit");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  std::vector<std::string> scheduled;
  for (int index = 0; index < 3; ++index) {
    auto const id       = [index](int tail) { return std::format("01990000-0000-7000-8000-000000000{}{:02}", 7 + index, tail); };
    auto       run      = create_running_run(workflows, id(10), id(11), id(12), id(13), id(90));
    auto       activity = activities.schedule(schedule_request(run, id(20), id(21), std::format("lane-{}", index),
                                                               centurion::engine::store::activity_effect::idempotent,
                                                               static_cast<char>('a' + index), 10 + index));
    REQUIRE(activity.has_value());
    scheduled.push_back(activity->id_);
  }
  auto const claim = [&](std::string attempt, std::string worker) {
    auto request = claim_request(std::move(attempt), std::move(worker), 30, 1000);
    for (auto& served : request.served_) {
      served.max_running_ = 1U;
    }
    auto claimed = activities.claim_next(request);
    REQUIRE(claimed.has_value());
    return *claimed;
  };

  // A lane of one: worker one takes the oldest, then nothing while it runs.
  auto first = claim("01990000-0000-7000-8000-000000000a01", "worker-one");
  REQUIRE(first.has_value());
  CHECK(first->activity_.id_ == scheduled[0]);
  CHECK_FALSE(claim("01990000-0000-7000-8000-000000000a02", "worker-one").has_value());

  // The limit is per worker: another worker's lane is empty.
  auto second = claim("01990000-0000-7000-8000-000000000a03", "worker-two");
  REQUIRE(second.has_value());
  CHECK(second->activity_.id_ == scheduled[1]);

  // A freed slot takes the next in order, on its first attempt.
  REQUIRE(activities.complete(complete_request(*first, "01990000-0000-7000-8000-000000000a04", 40)).has_value());
  auto third = claim("01990000-0000-7000-8000-000000000a05", "worker-one");
  REQUIRE(third.has_value());
  CHECK(third->activity_.id_ == scheduled[2]);
  CHECK(third->attempt_.ordinal_ == 1U);
}

TEST_CASE("a pending activity past its timeout fails, and its run becomes runnable (ADR-0020)", "[store][activity][timeout]") {
  centurion::engine::store::testing::memory_database workspace("timeout");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto run = create_running_run(workflows, "019a0000-0000-7000-8000-000000000310", "019a0000-0000-7000-8000-000000000311",
                                "019a0000-0000-7000-8000-000000000312", "019a0000-0000-7000-8000-000000000313",
                                "019a0000-0000-7000-8000-000000000390");
  REQUIRE(activities
              .schedule(schedule_request(run, "019a0000-0000-7000-8000-000000000320", "019a0000-0000-7000-8000-000000000321",
                                         "late", centurion::engine::store::activity_effect::idempotent, '7', 10))
              .has_value());
  auto       next_id = 0;
  auto const ids     = [&next_id] { return std::format("019a0000-0000-7000-8000-0000000003{:02x}", 0x40 + next_id++); };

  // Its timeout is 1,010: nothing before it.
  REQUIRE(activities.expire_timed_out(activity_time(1'009), ids).value() == 0U);
  REQUIRE(activities.expire_timed_out(activity_time(1'010), ids).value() == 1U);
  auto const expired = activities.find("019a0000-0000-7000-8000-000000000320");
  REQUIRE(expired.has_value());
  REQUIRE(expired->has_value());
  CHECK((**expired).status_ == centurion::engine::store::activity_status::failed);
  CHECK((**expired).error_json_.value_or("").contains(R"("code":"activity_timed_out")"));
  auto const latest = workflows.run(run.id_);
  REQUIRE(latest.has_value());
  REQUIRE(latest->has_value());
  CHECK((**latest).status_ == centurion::engine::store::run_status::runnable);
  auto const history = workflows.events(run.id_);
  REQUIRE(history.has_value());
  CHECK(history->back().event_type_ == "activity.failed");
  CHECK(history->back().activity_id_ == std::optional<std::string>{"019a0000-0000-7000-8000-000000000320"});
  // Nothing is left to expire, and no deadline is left behind.
  CHECK(activities.expire_timed_out(activity_time(5'000), ids).value() == 0U);
  CHECK(activities.next_deadline().value() == std::nullopt);
}

TEST_CASE("a recorded sleep waits until it is due, then wakes its run with the fire time (ADR-0021)", "[store][timer]") {
  namespace st = centurion::engine::store;
  st::testing::memory_database workspace("sleep");
  auto                         connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  insert_activity_definition(workflows);
  auto       run   = create_running_run(workflows, "019a0000-0000-7000-8000-000000000410", "019a0000-0000-7000-8000-000000000411",
                                        "019a0000-0000-7000-8000-000000000412", "019a0000-0000-7000-8000-000000000413",
                                        "019a0000-0000-7000-8000-000000000490");
  auto const timer = [&run](std::uint64_t sequence, std::string key, std::string timer_id, std::string event_id) {
    return st::request_timer_request{.run_id_            = run.id_,
                                     .expected_sequence_ = sequence,
                                     .command_key_       = std::move(key),
                                     .kind_              = st::timer_kind::sleep,
                                     .requested_ms_      = 500,
                                     .fire_at_           = activity_time(1'500),
                                     .timer_id_          = std::move(timer_id),
                                     .event_id_          = std::move(event_id),
                                     .correlation_id_    = "019a0000-0000-7000-8000-000000000490",
                                     .created_at_        = activity_time(1'000)};
  };

  // Fenced on the sequence the evaluation read.
  auto stale = workflows.request_timer(timer(run.last_event_sequence_ - 1U, "settle", "019a0000-0000-7000-8000-000000000420",
                                             "019a0000-0000-7000-8000-000000000421"));
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().code() == st::error_code::conflict);

  auto waiting = workflows.request_timer(
      timer(run.last_event_sequence_, "settle", "019a0000-0000-7000-8000-000000000420", "019a0000-0000-7000-8000-000000000421"));
  INFO((waiting ? std::string_view{} : waiting.error().message()));
  REQUIRE(waiting.has_value());
  CHECK(waiting->status_ == st::run_status::waiting_timer);
  auto history = workflows.events(run.id_);
  REQUIRE(history.has_value());
  CHECK(history->back().event_type_ == "timer.scheduled");
  CHECK(history->back().command_key_ == std::optional<std::string>{"settle"});
  CHECK(history->back().payload_json_ ==
        R"json({"command_key":"settle","duration_ms":500,"fire_at":1760000001500,"kind":"sleep","schema_version":1})json");
  CHECK(activities.next_deadline().value() == std::optional{activity_time(1'500)});

  auto       next_id = 0;
  auto const ids     = [&next_id] { return std::format("019a0000-0000-7000-8000-0000000004{:02x}", 0x40 + next_id++); };
  CHECK(workflows.fire_due_sleeps(activity_time(1'499), ids).value() == 0U);
  CHECK(workflows.fire_due_sleeps(activity_time(1'520), ids).value() == 1U);
  auto woken = workflows.run(run.id_);
  REQUIRE(woken.has_value());
  REQUIRE(woken->has_value());
  CHECK((**woken).status_ == st::run_status::runnable);
  history = workflows.events(run.id_);
  REQUIRE(history.has_value());
  CHECK(history->back().event_type_ == "timer.fired");
  CHECK(history->back().payload_json_ == R"json({"command_key":"settle","fired_at":1760000001520,"schema_version":1})json");
  // Fired once: nothing is due again, and no deadline is left behind.
  CHECK(workflows.fire_due_sleeps(activity_time(9'000), ids).value() == 0U);
  CHECK(activities.next_deadline().value() == std::nullopt);
}

TEST_CASE("a run records each sleep's command key once (ADR-0021)", "[store][timer]") {
  namespace st = centurion::engine::store;
  st::testing::memory_database workspace("sleep-key");
  auto                         connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  st::workflow_repository workflows(connection);
  insert_activity_definition(workflows);
  auto       run   = create_running_run(workflows, "019a0000-0000-7000-8000-000000000510", "019a0000-0000-7000-8000-000000000511",
                                        "019a0000-0000-7000-8000-000000000512", "019a0000-0000-7000-8000-000000000513",
                                        "019a0000-0000-7000-8000-000000000590");
  auto const timer = [&run](std::uint64_t sequence, std::string timer_id, std::string event_id) {
    return st::request_timer_request{.run_id_            = run.id_,
                                     .expected_sequence_ = sequence,
                                     .command_key_       = "once",
                                     .kind_              = st::timer_kind::until,
                                     .requested_ms_      = 1'760'000'000'100,
                                     .fire_at_           = activity_time(100),
                                     .timer_id_          = std::move(timer_id),
                                     .event_id_          = std::move(event_id),
                                     .correlation_id_    = "019a0000-0000-7000-8000-000000000590",
                                     .created_at_        = activity_time(10)};
  };
  auto first = workflows.request_timer(
      timer(run.last_event_sequence_, "019a0000-0000-7000-8000-000000000520", "019a0000-0000-7000-8000-000000000521"));
  REQUIRE(first.has_value());
  auto history = workflows.events(run.id_);
  REQUIRE(history.has_value());
  CHECK(history->back().payload_json_ ==
        R"json({"command_key":"once","until_ms":1760000000100,"fire_at":1760000000100,"kind":"until","schema_version":1})json");
  auto       next_id = 0;
  auto const ids     = [&next_id] { return std::format("019a0000-0000-7000-8000-0000000005{:02x}", 0x40 + next_id++); };
  REQUIRE(workflows.fire_due_sleeps(activity_time(100), ids).value() == 1U);
  auto woken = workflows.run(run.id_);
  REQUIRE(woken.has_value());
  REQUIRE(woken->has_value());
  REQUIRE(workflows
              .transition_run({.run_id_             = run.id_,
                               .expected_status_    = st::run_status::runnable,
                               .expected_sequence_  = (**woken).last_event_sequence_,
                               .target_status_      = st::run_status::running,
                               .result_json_        = std::nullopt,
                               .error_json_         = std::nullopt,
                               .event_id_           = "019a0000-0000-7000-8000-000000000530",
                               .event_type_         = "workflow.status_changed",
                               .command_key_        = std::nullopt,
                               .activity_id_        = std::nullopt,
                               .causation_event_id_ = std::nullopt,
                               .correlation_id_     = "019a0000-0000-7000-8000-000000000590",
                               .payload_json_       = "{}",
                               .created_at_         = activity_time(200)})
              .has_value());
  // The same key again is refused, and the refusal leaves the run running.
  auto again = workflows.request_timer(
      timer((**woken).last_event_sequence_ + 1U, "019a0000-0000-7000-8000-000000000522", "019a0000-0000-7000-8000-000000000523"));
  REQUIRE_FALSE(again.has_value());
  auto still = workflows.run(run.id_);
  REQUIRE(still.has_value());
  REQUIRE(still->has_value());
  CHECK((**still).status_ == st::run_status::running);
}

TEST_CASE("a completion larger than its reservation is refused and leaves the reservation held", "[store][activity][budget]") {
  // ADR-0012: completion records bounded usage. A result over its reservation used to commit anyway while
  // its settlement matched no row, so the reservation stayed `reserved` for good and the run was never
  // charged for what it consumed.
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("oversized-completion");
  auto                                               connection = open_activity_database(workspace.database_path());
  migrate_activity_database(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  insert_activity_definition(workflows);
  const auto run = create_running_run(workflows, "01990000-0000-7000-8000-000000006941", "01990000-0000-7000-8000-000000006942",
                                      "01990000-0000-7000-8000-000000006943", "01990000-0000-7000-8000-000000006944",
                                      "01990000-0000-7000-8000-000000006945");
  REQUIRE(activities
              .schedule(schedule_request(run, "01990000-0000-7000-8000-000000006950", "01990000-0000-7000-8000-000000006951",
                                         "oversized", centurion::engine::store::activity_effect::idempotent, 'd', 10))
              .has_value());
  auto request                      = claim_request("01990000-0000-7000-8000-000000006952", "worker-oversized", 20, 600);
  request.result_bytes_reservation_ = 4U;
  auto claimed                      = activities.claim_next(request);
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  REQUIRE((**claimed).reservation_.has_value());
  CHECK((**claimed).reservation_->result_bytes_reserved_ == 4U);

  // {"value":"done"} is 16 bytes against a 4-byte reservation.
  auto completion           = complete_request(**claimed, "01990000-0000-7000-8000-000000006953", 30);
  completion.evidence_json_ = "0";
  auto completed            = activities.complete(completion);
  REQUIRE_FALSE(completed.has_value());
  CHECK(completed.error().code() == error_code::invalid_data);

  // Nothing moved: the activity is still running and its reservation still held.
  auto activity = activities.find("01990000-0000-7000-8000-000000006950");
  REQUIRE(activity.has_value());
  REQUIRE(activity->has_value());
  CHECK((**activity).status_ == centurion::engine::store::activity_status::running);
  auto reservation = activities.resource_reservation((**claimed).attempt_.id_);
  REQUIRE(reservation.has_value());
  REQUIRE(reservation->has_value());
  CHECK((**reservation).status_ == "reserved");
}
