// Verifies durable pause, resume, cancel, and generation fencing.
// The suite drives legal and conflicting run-control transitions, activity stop policy, request replay, event emission,
// and worker-visible generations in `centurion.store`.
// Moved from Centurion tests/store (b98cb4aa): console lineage is a run owner of kind
// "console" (ADR-0003) and requests use engine request identities (ADR-0002).
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.store;
import centurion.engine.crypto;
import std;

#include "store_testing.hpp"

namespace {

constexpr auto at(std::int64_t offset = 0) -> centurion::engine::store::timestamp {
  return centurion::engine::store::timestamp(std::chrono::milliseconds(1'760'000'000'000 + offset));
}

auto open_database(const std::filesystem::path& path) -> centurion::engine::store::database {
  auto opened = centurion::engine::store::database::open({.path_ = path, .create_ = true});
  INFO((opened ? std::string_view{} : opened.error().message()));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto migrations() -> centurion::engine::store::migrator {
  auto loaded = centurion::engine::store::engine_migrations();
  INFO((loaded ? std::string_view{} : loaded.error().message()));
  REQUIRE(loaded.has_value());
  return std::move(*loaded);
}

auto execute(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code = sqlite3_exec(raw, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? "" : message));
  sqlite3_free(message);
  REQUIRE(code == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(raw, std::string(sql).c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto value = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
  return value;
}

auto definition() -> centurion::engine::store::workflow_definition {
  return {.id_                    = "019a0000-0000-7000-8000-000000000001",
          .name_                  = "control-test",
          .version_               = 1,
          .source_                = "return workflow.complete({ ok = true })\n",
          .source_sha256_         = std::string(64, 'a'),
          .lua_version_           = "5.5",
          .engine_version_        = "1",
          .capabilities_json_     = "{}",
          .default_policy_json_   = "{}",
          .origin_                = centurion::engine::store::workflow_origin::builtin,
          .created_by_session_id_ = std::nullopt,
          .created_at_            = at()};
}

auto new_run(std::string id, std::string event_id, std::optional<std::string> parent = std::nullopt)
    -> centurion::engine::store::new_workflow_run {
  const auto root = parent ? std::optional<std::string>{"019a0000-0000-7000-8000-000000000010"} : std::nullopt;
  return {
      .id_                    = std::move(id),
      .definition_id_         = "019a0000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::move(parent),
      .root_run_id_           = root,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = root ? std::optional<std::string>{"child-one"} : std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_ =
          R"json({"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json",
      .budget_snapshot_json_ =
          R"json({"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000})json",
      .auto_resume_          = true,
      .event_id_             = std::move(event_id),
      .correlation_id_       = "019a0000-0000-7000-8000-000000000090",
      .started_payload_json_ = "{}",
      .created_at_           = at(1)};
}

auto link_console(const std::filesystem::path& path, std::string_view run_id) -> void {
  execute(path, std::format(R"sql(
insert or ignore into run_owners (run_id, principal, lineage_kind, lineage_ref, created_at)
values ('{}', 'principal:operator', 'console', '019a0000-0000-7000-8000-000000000080', 1);
)sql",
                            run_id));
}

// The engine's request digest covers the whole request; Centurion compared the
// method separately, so fold it into the digest to keep the same conflicts.
auto identity(std::string request_id, char hash, std::string method) -> centurion::engine::store::request_identity {
  return {.scope_            = "principal:operator",
          .key_              = std::move(request_id),
          .operation_digest_ = centurion::engine::crypto::sha256_hex(method + std::string(1, hash))};
}

auto factory() -> centurion::engine::store::run_control_event_factory {
  static std::atomic<std::uint64_t> counter{0x100};
  return [](std::string_view, std::string_view event_type, std::optional<std::string_view>, std::uint64_t generation,
            std::uint64_t) -> std::expected<centurion::engine::store::run_control_event_values, centurion::engine::store::error> {
    return centurion::engine::store::run_control_event_values{
        .id_           = std::format("019a0000-0000-7000-8000-{:012x}", counter.fetch_add(1)),
        .payload_json_ = std::format(
            R"json({{"control_generation":{},"control_origin_run_id":"019a0000-0000-7000-8000-000000000010","event_type":"{}"}})json",
            generation, event_type)};
  };
}

auto request(centurion::engine::store::run_control_operation operation, std::uint64_t sequence, std::string request_id, char hash,
             std::int64_t offset) -> centurion::engine::store::run_control_request {
  const auto method = operation == centurion::engine::store::run_control_operation::pause    ? "PauseRun"
                      : operation == centurion::engine::store::run_control_operation::resume ? "ResumeRun"
                                                                                             : "CancelRun";
  return {.operation_               = operation,
          .lineage_ref_             = "019a0000-0000-7000-8000-000000000080",
          .run_id_                  = "019a0000-0000-7000-8000-000000000010",
          .expected_event_sequence_ = sequence,
          .correlation_id_          = "019a0000-0000-7000-8000-000000000090",
          .reason_                  = "operator requested",
          .requested_at_            = at(offset),
          .request_                 = identity(std::move(request_id), hash, method),
          .event_factory_           = factory()};
}

auto transition(std::string_view run_id, centurion::engine::store::run_status from, std::uint64_t sequence,
                centurion::engine::store::run_status to, std::string event_id, std::int64_t offset)
    -> centurion::engine::store::run_transition {
  return {.run_id_             = std::string(run_id),
          .expected_status_    = from,
          .expected_sequence_  = sequence,
          .target_status_      = to,
          .result_json_        = std::nullopt,
          .error_json_         = std::nullopt,
          .event_id_           = std::move(event_id),
          .event_type_         = "workflow.status_changed",
          .command_key_        = std::nullopt,
          .activity_id_        = std::nullopt,
          .causation_event_id_ = std::nullopt,
          .correlation_id_     = "019a0000-0000-7000-8000-000000000090",
          .payload_json_       = "{}",
          .created_at_         = at(offset)};
}

auto check_same_run(const centurion::engine::store::workflow_run& actual, const centurion::engine::store::workflow_run& expected)
    -> void {
  CHECK(actual.id_ == expected.id_);
  CHECK(actual.definition_id_ == expected.definition_id_);
  CHECK(actual.parent_run_id_ == expected.parent_run_id_);
  CHECK(actual.root_run_id_ == expected.root_run_id_);
  CHECK(actual.continued_from_run_id_ == expected.continued_from_run_id_);
  CHECK(actual.history_generation_ == expected.history_generation_);
  CHECK(actual.parent_command_key_ == expected.parent_command_key_);
  CHECK(actual.status_ == expected.status_);
  CHECK(actual.input_json_ == expected.input_json_);
  CHECK(actual.result_json_ == expected.result_json_);
  CHECK(actual.error_json_ == expected.error_json_);
  CHECK(actual.policy_snapshot_json_ == expected.policy_snapshot_json_);
  CHECK(actual.budget_snapshot_json_ == expected.budget_snapshot_json_);
  CHECK(actual.auto_resume_ == expected.auto_resume_);
  CHECK(actual.control_intent_ == expected.control_intent_);
  CHECK(actual.control_generation_ == expected.control_generation_);
  CHECK(actual.control_origin_run_id_ == expected.control_origin_run_id_);
  CHECK(actual.control_requested_at_ == expected.control_requested_at_);
  CHECK(actual.cancellation_generation_ == expected.cancellation_generation_);
  CHECK(actual.replay_count_ == expected.replay_count_);
  CHECK(actual.resume_count_ == expected.resume_count_);
  CHECK(actual.last_event_sequence_ == expected.last_event_sequence_);
  CHECK(actual.started_at_ == expected.started_at_);
  CHECK(actual.suspended_at_ == expected.suspended_at_);
  CHECK(actual.completed_at_ == expected.completed_at_);
  CHECK(actual.created_at_ == expected.created_at_);
  CHECK(actual.updated_at_ == expected.updated_at_);
}

} // namespace

TEST_CASE("run control event fault rolls back ledger intent projection and recovers after restart",
          "[store][control][transaction][fault][recovery]") {
  centurion::engine::store::testing::file_database workspace("fault-recovery");
  auto                                             database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::engine::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());
  link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000010");
  execute(workspace.database_path(), R"sql(
create trigger fault_pause_event before insert on workflow_events
when new.event_type = 'workflow.pause_requested'
begin
  select raise(abort, 'fault pause event');
end
)sql");
  const auto pause_request =
      request(centurion::engine::store::run_control_operation::pause, 1, "019a0000-0000-7000-8000-0000000000e0", '9', 40);
  centurion::engine::store::run_control_repository controls(database);
  auto                                             failed = controls.control(pause_request);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == centurion::engine::store::error_code::conflict);
  auto unchanged = workflows.run("019a0000-0000-7000-8000-000000000010");
  REQUIRE(unchanged.has_value());
  REQUIRE(unchanged->has_value());
  CHECK((**unchanged).control_intent_ == std::nullopt);
  CHECK((**unchanged).control_generation_ == 0U);
  CHECK((**unchanged).last_event_sequence_ == 1U);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from engine_requests where request_key = '019a0000-0000-7000-8000-0000000000e0'") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from run_control_outcomes") == 0);
  execute(workspace.database_path(), "drop trigger fault_pause_event");
  REQUIRE(database.close().has_value());

  auto                                             reopened = open_database(workspace.database_path());
  centurion::engine::store::run_control_repository restarted(reopened);
  auto                                             recovered = restarted.control(pause_request);
  REQUIRE(recovered.has_value());
  CHECK(recovered->intent_ == centurion::engine::store::run_control_intent::pause);
  CHECK_FALSE(recovered->replayed_);
  auto replayed = restarted.control(pause_request);
  REQUIRE(replayed.has_value());
  CHECK(replayed->replayed_);
  CHECK(replayed->run_.last_event_sequence_ == 2U);
  CHECK(scalar(workspace.database_path(), "select count(*) from run_control_outcomes") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_events where event_type = 'workflow.pause_requested'") ==
        1);
}

TEST_CASE("run control propagates, quiesces, resumes, replays, and cancels in durable order", "[store][control][transaction]") {
  using enum centurion::engine::store::run_control_operation;
  centurion::engine::store::testing::file_database workspace("lifecycle");
  auto                                             database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::engine::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());
  REQUIRE(workflows
              .create_run(new_run("019a0000-0000-7000-8000-000000000020", "019a0000-0000-7000-8000-000000000021",
                                  "019a0000-0000-7000-8000-000000000010"))
              .has_value());
  link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000010");
  centurion::engine::store::run_control_repository controls(database);

  auto pause_request = request(pause, 1, "019a0000-0000-7000-8000-0000000000a0", 'b', 10);
  auto paused        = controls.control(pause_request);
  INFO((paused ? std::string_view{} : paused.error().message()));
  REQUIRE(paused.has_value());
  CHECK(paused->intent_ == centurion::engine::store::run_control_intent::pause);
  CHECK_FALSE(paused->quiesced_);

  auto controlled = controls.controlled_runs();
  REQUIRE(controlled.has_value());
  REQUIRE(controlled->size() == 2U);
  CHECK((*controlled)[0].depth_ == 0U);
  CHECK((*controlled)[1].depth_ == 1U);
  std::unordered_set<std::string> evaluator_drained;
  for (const auto& entry : *controlled)
    evaluator_drained.insert(entry.run_.id_);

  auto missing_proof = controls.quiesce({.run_id_                    = pause_request.run_id_,
                                         .correlation_id_            = pause_request.correlation_id_,
                                         .quiesced_at_               = at(11),
                                         .evaluator_drained_run_ids_ = {},
                                         .event_factory_             = factory()});
  REQUIRE(missing_proof.has_value());
  CHECK(*missing_proof == 0U);

  auto quiesced = controls.quiesce({.run_id_                    = pause_request.run_id_,
                                    .correlation_id_            = pause_request.correlation_id_,
                                    .quiesced_at_               = at(11),
                                    .evaluator_drained_run_ids_ = std::move(evaluator_drained),
                                    .event_factory_             = factory()});
  INFO((quiesced ? std::string_view{} : quiesced.error().message()));
  REQUIRE(quiesced.has_value());
  CHECK(*quiesced == 2U);

  auto replay = controls.control(pause_request);
  REQUIRE(replay.has_value());
  CHECK(replay->replayed_);
  check_same_run(replay->run_, paused->run_);

  auto conflicting                       = pause_request;
  conflicting.request_.operation_digest_ = std::string(64, 'c');
  auto conflict                          = controls.control(conflicting);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::engine::store::error_code::conflict);

  auto resumed = controls.control(request(resume, 3, "019a0000-0000-7000-8000-0000000000a1", 'd', 12));
  INFO((resumed ? std::string_view{} : resumed.error().message()));
  REQUIRE(resumed.has_value());
  CHECK(resumed->run_.status_ == centurion::engine::store::run_status::runnable);
  CHECK_FALSE(resumed->intent_.has_value());

  auto cancelled = controls.control(request(cancel, 4, "019a0000-0000-7000-8000-0000000000a2", 'e', 13));
  INFO((cancelled ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->run_.status_ == centurion::engine::store::run_status::cancelled);
  CHECK(cancelled->cancellation_generation_ == 1U);
  auto root_events = workflows.events(cancelled->run_.id_, 4);
  REQUIRE(root_events.has_value());
  REQUIRE(root_events->size() == 2U);
  CHECK((*root_events)[0].event_type_ == "workflow.cancel_requested");
  CHECK((*root_events)[1].event_type_ == "workflow.cancelled");
  auto child = workflows.run("019a0000-0000-7000-8000-000000000020");
  REQUIRE(child.has_value());
  REQUIRE(child->has_value());
  CHECK((**child).status_ == centurion::engine::store::run_status::cancelled);

  auto late_replay = controls.control(pause_request);
  REQUIRE(late_replay.has_value());
  CHECK(late_replay->replayed_);
  CHECK(late_replay->intent_ == paused->intent_);
  CHECK(late_replay->control_generation_ == paused->control_generation_);
  CHECK(late_replay->cancellation_generation_ == paused->cancellation_generation_);
  CHECK(late_replay->achieved_state_ == paused->achieved_state_);
  CHECK(late_replay->quiesced_ == paused->quiesced_);
  check_same_run(late_replay->run_, paused->run_);

  database.close();
  auto reopened = centurion::engine::store::database::open({.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(reopened.has_value());
  centurion::engine::store::run_control_repository recovered(*reopened);
  auto                                             recovery = recovered.controlled_runs();
  REQUIRE(recovery.has_value());
  CHECK(recovery->size() == 2U);
}

TEST_CASE("run cancellation fences a leased activity and rejects its late result", "[store][control][activity][fence]") {
  centurion::engine::store::testing::memory_database workspace("activity-fence");
  auto                                               database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::engine::store::workflow_repository workflows(database);
  centurion::engine::store::activity_repository activities(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());
  REQUIRE(
      workflows
          .transition_run(transition("019a0000-0000-7000-8000-000000000010", centurion::engine::store::run_status::pending, 1,
                                     centurion::engine::store::run_status::runnable, "019a0000-0000-7000-8000-000000000012", 2))
          .has_value());
  auto running = workflows.transition_run(
      transition("019a0000-0000-7000-8000-000000000010", centurion::engine::store::run_status::runnable, 2,
                 centurion::engine::store::run_status::running, "019a0000-0000-7000-8000-000000000013", 3));
  REQUIRE(running.has_value());
  auto scheduled = activities.schedule({.id_                         = "019a0000-0000-7000-8000-000000000030",
                                        .run_id_                     = running->id_,
                                        .command_key_                = "leased-effect",
                                        .activity_type_              = "fake.activity",
                                        .effect_                     = centurion::engine::store::activity_effect::idempotent,
                                        .idempotency_key_            = "effect-key",
                                        .reconciliation_policy_json_ = "{}",
                                        .late_result_policy_json_    = R"json({"accept":true})json",
                                        .input_json_                 = "{}",
                                        .input_sha256_               = std::string(64, 'f'),
                                        .retry_policy_json_          = R"json({"max_attempts":1})json",
                                        .timeout_at_                 = std::nullopt,
                                        .expected_run_status_        = centurion::engine::store::run_status::running,
                                        .expected_run_sequence_      = 3,
                                        .event_id_                   = "019a0000-0000-7000-8000-000000000031",
                                        .correlation_id_             = "019a0000-0000-7000-8000-000000000090",
                                        .event_payload_json_         = "{}",
                                        .created_at_                 = at(4)});
  REQUIRE(scheduled.has_value());
  auto claim = activities.claim_next({.worker_id_        = "worker-one",
                                      .attempt_id_       = "019a0000-0000-7000-8000-000000000032",
                                      .now_              = at(5),
                                      .lease_expires_at_ = at(100),
                                      .served_           = centurion::engine::store::testing::every_effect("fake.activity")});
  REQUIRE(claim.has_value());
  REQUIRE(claim->has_value());
  execute(workspace.database_path(), R"sql(
insert into durable_timers (id, activity_id, timer_type, fire_at, status, created_at)
values ('019a0000-0000-7000-8000-000000000034',
        '019a0000-0000-7000-8000-000000000030', 'activity_retry', 1000, 'pending', 5);
)sql");
  link_console(workspace.database_path(), running->id_);
  centurion::engine::store::run_control_repository                controls(database);
  std::vector<std::pair<std::string, std::optional<std::string>>> emitted;
  auto                                                            cancel_request =
      request(centurion::engine::store::run_control_operation::cancel, 4, "019a0000-0000-7000-8000-0000000000b0", 'f', 6);
  cancel_request.event_factory_ =
      [&emitted](
          std::string_view, std::string_view event_type, std::optional<std::string_view> related_id, std::uint64_t,
          std::uint64_t) -> std::expected<centurion::engine::store::run_control_event_values, centurion::engine::store::error> {
    static std::atomic<std::uint64_t> counter{0x500};
    emitted.emplace_back(std::string(event_type), related_id ? std::optional<std::string>{*related_id} : std::nullopt);
    return centurion::engine::store::run_control_event_values{
        .id_           = std::format("019a0000-0000-7000-8000-{:012x}", counter.fetch_add(1)),
        .payload_json_ = related_id ? std::format(R"json({{"timer_id":"{}"}})json", *related_id) : "{}"};
  };
  auto cancelled = controls.control(cancel_request);
  INFO((cancelled ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  auto events = workflows.events(running->id_, 4);
  REQUIRE(events.has_value());
  REQUIRE(events->size() == 4U);
  CHECK((*events)[0].event_type_ == "workflow.cancel_requested");
  CHECK((*events)[1].event_type_ == "activity.cancelled");
  CHECK((*events)[2].event_type_ == "timer.cancelled");
  CHECK((*events)[2].activity_id_ == "019a0000-0000-7000-8000-000000000030");
  CHECK((*events)[3].event_type_ == "workflow.cancelled");
  REQUIRE(emitted.size() == 4U);
  CHECK(emitted[1].second == "019a0000-0000-7000-8000-000000000030");
  CHECK(emitted[2].second == "019a0000-0000-7000-8000-000000000034");

  const auto& leased = **claim;
  auto        late   = activities.complete({.activity_id_        = leased.activity_.id_,
                                            .attempt_id_         = leased.attempt_.id_,
                                            .worker_id_          = leased.attempt_.worker_id_,
                                            .lease_generation_   = leased.activity_.lease_generation_,
                                            .result_json_        = "{}",
                                            .event_id_           = "019a0000-0000-7000-8000-000000000033",
                                            .correlation_id_     = "019a0000-0000-7000-8000-000000000090",
                                            .event_payload_json_ = "{}",
                                            .completed_at_       = at(7)});
  REQUIRE_FALSE(late.has_value());
  CHECK(late.error().code() == centurion::engine::store::error_code::conflict);
}

TEST_CASE("achieved control state requires the directly requested lineage", "[store][control][lineage]") {
  using enum centurion::engine::store::run_control_operation;
  centurion::engine::store::testing::memory_database workspace("lineage");
  auto                                               database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::engine::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());
  REQUIRE(workflows
              .create_run(new_run("019a0000-0000-7000-8000-000000000020", "019a0000-0000-7000-8000-000000000021",
                                  "019a0000-0000-7000-8000-000000000010"))
              .has_value());
  link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000010");
  link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000020");
  centurion::engine::store::run_control_repository controls(database);

  auto paused = controls.control(request(pause, 1, "019a0000-0000-7000-8000-0000000000d0", '3', 30));
  REQUIRE(paused.has_value());
  auto quiesced = controls.quiesce(
      {.run_id_                    = paused->run_.id_,
       .correlation_id_            = paused->run_.id_,
       .quiesced_at_               = at(31),
       .evaluator_drained_run_ids_ = {"019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000020"},
       .event_factory_             = factory()});
  REQUIRE(quiesced.has_value());
  REQUIRE(*quiesced == 2U);

  auto direct_child_pause    = request(pause, 3, "019a0000-0000-7000-8000-0000000000d1", '4', 32);
  direct_child_pause.run_id_ = "019a0000-0000-7000-8000-000000000020";
  auto child_pause           = controls.control(direct_child_pause);
  REQUIRE_FALSE(child_pause.has_value());
  CHECK(child_pause.error().code() == centurion::engine::store::error_code::invalid_state);

  auto resumed = controls.control(request(resume, 3, "019a0000-0000-7000-8000-0000000000d2", '5', 33));
  REQUIRE(resumed.has_value());
  auto direct_child_resume    = request(resume, 4, "019a0000-0000-7000-8000-0000000000d3", '6', 34);
  direct_child_resume.run_id_ = "019a0000-0000-7000-8000-000000000020";
  auto child_resume           = controls.control(direct_child_resume);
  REQUIRE_FALSE(child_resume.has_value());
  CHECK(child_resume.error().code() == centurion::engine::store::error_code::invalid_state);

  auto cancelled = controls.control(request(cancel, 4, "019a0000-0000-7000-8000-0000000000d4", '7', 35));
  REQUIRE(cancelled.has_value());
  auto direct_child_cancel    = request(cancel, 6, "019a0000-0000-7000-8000-0000000000d5", '8', 36);
  direct_child_cancel.run_id_ = "019a0000-0000-7000-8000-000000000020";
  auto child_cancel           = controls.control(direct_child_cancel);
  REQUIRE_FALSE(child_cancel.has_value());
  CHECK(child_cancel.error().code() == centurion::engine::store::error_code::invalid_state);
}

TEST_CASE("concurrent control writers serialize on the event cursor", "[store][control][concurrency]") {
  centurion::engine::store::testing::file_database workspace("concurrent");
  auto                                             first_database = open_database(workspace.database_path());
  REQUIRE(migrations().run(first_database).has_value());
  centurion::engine::store::workflow_repository workflows(first_database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());
  link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000010");
  auto second_database = centurion::engine::store::database::open({.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(second_database.has_value());
  centurion::engine::store::run_control_repository first(first_database);
  centurion::engine::store::run_control_repository second(*second_database);
  std::barrier                                     start(3);
  std::atomic<std::size_t>                         successes{};
  std::atomic<std::size_t>                         conflicts{};
  const auto run = [&](centurion::engine::store::run_control_repository& repository, std::string id, char hash) {
    start.arrive_and_wait();
    auto result = repository.control(request(centurion::engine::store::run_control_operation::pause, 1, std::move(id), hash, 20));
    if (result)
      successes.fetch_add(1);
    else if (result.error().code() == centurion::engine::store::error_code::conflict)
      conflicts.fetch_add(1);
  };
  std::jthread first_writer(run, std::ref(first), "019a0000-0000-7000-8000-0000000000c0", '1');
  std::jthread second_writer(run, std::ref(second), "019a0000-0000-7000-8000-0000000000c1", '2');
  start.arrive_and_wait();
  first_writer.join();
  second_writer.join();
  CHECK(successes.load() == 1U);
  CHECK(conflicts.load() == 1U);
  auto events = workflows.events("019a0000-0000-7000-8000-000000000010");
  REQUIRE(events.has_value());
  CHECK(events->size() == 2U);
}

TEST_CASE("control authorization follows run owners and never falls back between arms", "[store][control][owners]") {
  using centurion::engine::store::error_code;
  using centurion::engine::store::run_control_operation;
  centurion::engine::store::testing::memory_database workspace("owners-arms");
  auto                                               database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::engine::store::workflow_repository    workflows(database);
  centurion::engine::store::run_control_repository controls(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());

  SECTION("a console owner: only a request naming that console") {
    link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000010");
    auto direct         = request(run_control_operation::pause, 1, "019a0000-0000-7000-8000-0000000000f0", '1', 20);
    direct.lineage_ref_ = std::nullopt;
    auto refused        = controls.control(direct);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == error_code::not_found);

    auto other_console         = request(run_control_operation::pause, 1, "019a0000-0000-7000-8000-0000000000f1", '2', 21);
    other_console.lineage_ref_ = "019a0000-0000-7000-8000-0000000000ff";
    CHECK(controls.control(other_console).error().code() == error_code::not_found);

    auto other_principal            = request(run_control_operation::pause, 1, "019a0000-0000-7000-8000-0000000000f2", '3', 22);
    other_principal.request_.scope_ = "principal:mallory";
    CHECK(controls.control(other_principal).error().code() == error_code::not_found);

    CHECK(
        controls.control(request(run_control_operation::pause, 1, "019a0000-0000-7000-8000-0000000000f3", '4', 23)).has_value());
  }
  SECTION("a direct owner: only a request naming no lineage") {
    REQUIRE(controls
                .add_owner({.run_id_       = "019a0000-0000-7000-8000-000000000010",
                            .principal_    = "principal:operator",
                            .lineage_kind_ = "bundle",
                            .lineage_ref_  = std::nullopt,
                            .created_at_   = at(2)})
                .has_value());
    auto through_console = request(run_control_operation::pause, 1, "019a0000-0000-7000-8000-0000000000f4", '5', 24);
    CHECK(controls.control(through_console).error().code() == error_code::not_found);

    auto direct         = request(run_control_operation::pause, 1, "019a0000-0000-7000-8000-0000000000f5", '6', 25);
    direct.lineage_ref_ = std::nullopt;
    CHECK(controls.control(direct).has_value());
  }
}

TEST_CASE("run owners are added once, share one lineage kind, and compose", "[store][control][owners]") {
  using centurion::engine::store::error_code;
  centurion::engine::store::testing::memory_database workspace("owners-add");
  auto                                               database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::engine::store::workflow_repository    workflows(database);
  centurion::engine::store::run_control_repository controls(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());

  auto const console = centurion::engine::store::new_run_owner{.run_id_       = "019a0000-0000-7000-8000-000000000010",
                                                               .principal_    = "principal:operator",
                                                               .lineage_kind_ = "console",
                                                               .lineage_ref_  = "console-1",
                                                               .created_at_   = at(2)};
  CHECK(controls.add_owner(console).has_value());
  CHECK(controls.add_owner(console).has_value()); // a repeat is a no-op
  CHECK(scalar(workspace.database_path(), "select count(*) from run_owners") == 1);

  auto bundle          = console;
  bundle.lineage_kind_ = "bundle";
  bundle.lineage_ref_  = std::nullopt;
  CHECK(controls.add_owner(bundle).error().code() == error_code::conflict);

  auto unknown_run    = console;
  unknown_run.run_id_ = "019a0000-0000-7000-8000-0000000000ee";
  CHECK(controls.add_owner(unknown_run).error().code() == error_code::invalid_data);

  auto empty_ref         = console;
  empty_ref.lineage_ref_ = "";
  CHECK(controls.add_owner(empty_ref).error().code() == error_code::invalid_data);

  // Inside a caller's transaction that rolls back, the owner goes with it.
  {
    centurion::engine::store::sqlite::writer_transaction outer(database.native_handle());
    REQUIRE(outer.begin("consumer link").has_value());
    auto second_console         = console;
    second_console.lineage_ref_ = "console-2";
    CHECK(controls.add_owner(second_console).has_value());
  }
  CHECK(scalar(workspace.database_path(), "select count(*) from run_owners") == 1);
}

TEST_CASE("resuming a run paused with an activity outstanding waits on that activity again", "[store][control][activity]") {
  // A pause settles while an activity is scheduled but not yet claimed: nothing runs, so the run is safely
  // paused. Resuming must put the run back to waiting on that activity. Made runnable instead, its next
  // evaluation finds an activity that never finished and fails the run with `invalid_activity_history`.
  using enum centurion::engine::store::run_control_operation;
  using centurion::engine::store::run_status;
  centurion::engine::store::testing::memory_database workspace("resume-pending-activity");
  auto                                               database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::engine::store::workflow_repository workflows(database);
  centurion::engine::store::activity_repository activities(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  constexpr std::string_view run_id = "019a0000-0000-7000-8000-000000000010";
  REQUIRE(workflows.create_run(new_run(std::string(run_id), "019a0000-0000-7000-8000-000000000011")).has_value());
  REQUIRE(workflows
              .transition_run(
                  transition(run_id, run_status::pending, 1, run_status::runnable, "019a0000-0000-7000-8000-000000000012", 2))
              .has_value());
  REQUIRE(workflows
              .transition_run(
                  transition(run_id, run_status::runnable, 2, run_status::running, "019a0000-0000-7000-8000-000000000013", 3))
              .has_value());
  REQUIRE(activities
              .schedule({.id_                         = "019a0000-0000-7000-8000-000000000030",
                         .run_id_                     = std::string(run_id),
                         .command_key_                = "step",
                         .activity_type_              = "fake.activity",
                         .effect_                     = centurion::engine::store::activity_effect::pure,
                         .idempotency_key_            = "step-key",
                         .reconciliation_policy_json_ = "{}",
                         .late_result_policy_json_    = R"json({"accept":true})json",
                         .input_json_                 = "{}",
                         .input_sha256_               = std::string(64, 'f'),
                         .retry_policy_json_          = R"json({"max_attempts":1})json",
                         .timeout_at_                 = std::nullopt,
                         .expected_run_status_        = run_status::running,
                         .expected_run_sequence_      = 3,
                         .event_id_                   = "019a0000-0000-7000-8000-000000000031",
                         .correlation_id_             = "019a0000-0000-7000-8000-000000000090",
                         .event_payload_json_         = "{}",
                         .created_at_                 = at(4)})
              .has_value());
  auto scheduled_run = workflows.run(run_id);
  REQUIRE(scheduled_run.has_value());
  REQUIRE(scheduled_run->has_value());
  auto waiting = std::optional<centurion::engine::store::workflow_run>{**scheduled_run};
  if (waiting->status_ == run_status::running) {
    auto moved = workflows.transition_run(transition(run_id, run_status::running, waiting->last_event_sequence_,
                                                     run_status::waiting_activity, "019a0000-0000-7000-8000-000000000014", 5));
    INFO((moved ? std::string_view{} : moved.error().message()));
    REQUIRE(moved.has_value());
    waiting = *moved;
  }
  REQUIRE(waiting->status_ == run_status::waiting_activity);
  link_console(workspace.database_path(), run_id);
  centurion::engine::store::run_control_repository controls(database);

  auto paused = controls.control(request(pause, waiting->last_event_sequence_, "019a0000-0000-7000-8000-0000000000c0", 'g', 6));
  INFO((paused ? std::string_view{} : paused.error().message()));
  REQUIRE(paused.has_value());
  auto quiesced = controls.quiesce({.run_id_                    = std::string(run_id),
                                    .correlation_id_            = "019a0000-0000-7000-8000-000000000090",
                                    .quiesced_at_               = at(7),
                                    .evaluator_drained_run_ids_ = {std::string(run_id)},
                                    .event_factory_             = factory()});
  REQUIRE(quiesced.has_value());
  REQUIRE(*quiesced == 1U);
  auto current = workflows.run(run_id);
  REQUIRE(current.has_value());
  REQUIRE(current->has_value());
  REQUIRE((**current).status_ == run_status::paused);

  auto resumed =
      controls.control(request(resume, (**current).last_event_sequence_, "019a0000-0000-7000-8000-0000000000c1", 'h', 8));
  INFO((resumed ? std::string_view{} : resumed.error().message()));
  REQUIRE(resumed.has_value());
  CHECK(resumed->run_.status_ == run_status::waiting_activity);
  auto stored = workflows.run(run_id);
  REQUIRE(stored.has_value());
  REQUIRE(stored->has_value());
  CHECK((**stored).status_ == run_status::waiting_activity);

  // Asking again, under a new request key, finds the resume already achieved rather than refusing it.
  auto again = controls.control(request(resume, (**stored).last_event_sequence_, "019a0000-0000-7000-8000-0000000000c2", 'h', 9));
  INFO((again ? std::string_view{} : again.error().message()));
  REQUIRE(again.has_value());
  CHECK(again->achieved_state_);
  CHECK(again->run_.status_ == run_status::waiting_activity);
}

TEST_CASE("a paused sleep waits, resumes to waiting on its timer, and a cancelled one never fires (ADR-0021)",
          "[store][control][timer]") {
  using enum centurion::engine::store::run_control_operation;
  using centurion::engine::store::run_status;
  namespace st = centurion::engine::store;
  st::testing::memory_database workspace("sleep-control");
  auto                         database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  st::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  constexpr std::string_view run_id = "019a0000-0000-7000-8000-000000000010";
  REQUIRE(workflows.create_run(new_run(std::string(run_id), "019a0000-0000-7000-8000-000000000011")).has_value());
  REQUIRE(workflows
              .transition_run(
                  transition(run_id, run_status::pending, 1, run_status::runnable, "019a0000-0000-7000-8000-000000000012", 2))
              .has_value());
  REQUIRE(workflows
              .transition_run(
                  transition(run_id, run_status::runnable, 2, run_status::running, "019a0000-0000-7000-8000-000000000013", 3))
              .has_value());
  auto sleeping = workflows.request_timer({.run_id_            = std::string(run_id),
                                           .expected_sequence_ = 3,
                                           .command_key_       = "settle",
                                           .kind_              = st::timer_kind::sleep,
                                           .requested_ms_      = 100,
                                           .fire_at_           = at(104),
                                           .timer_id_          = "019a0000-0000-7000-8000-000000000030",
                                           .event_id_          = "019a0000-0000-7000-8000-000000000031",
                                           .correlation_id_    = "019a0000-0000-7000-8000-000000000090",
                                           .created_at_        = at(4)});
  INFO((sleeping ? std::string_view{} : sleeping.error().message()));
  REQUIRE(sleeping.has_value());
  link_console(workspace.database_path(), run_id);
  st::run_control_repository controls(database);
  auto                       next_id = 0;
  auto const ids = [&next_id] { return std::format("019a0000-0000-7000-8000-0000000006{:02x}", 0x40 + next_id++); };

  auto paused = controls.control(request(pause, sleeping->last_event_sequence_, "019a0000-0000-7000-8000-0000000000c0", 'g', 6));
  INFO((paused ? std::string_view{} : paused.error().message()));
  REQUIRE(paused.has_value());
  auto quiesced = controls.quiesce({.run_id_                    = std::string(run_id),
                                    .correlation_id_            = "019a0000-0000-7000-8000-000000000090",
                                    .quiesced_at_               = at(7),
                                    .evaluator_drained_run_ids_ = {std::string(run_id)},
                                    .event_factory_             = factory()});
  REQUIRE(quiesced.has_value());
  auto current = workflows.run(run_id);
  REQUIRE(current.has_value());
  REQUIRE(current->has_value());
  REQUIRE((**current).status_ == run_status::paused);
  // Due, but paused: the timer waits.
  CHECK(workflows.fire_due_sleeps(at(200), ids).value() == 0U);

  auto resumed =
      controls.control(request(resume, (**current).last_event_sequence_, "019a0000-0000-7000-8000-0000000000c1", 'h', 8));
  INFO((resumed ? std::string_view{} : resumed.error().message()));
  REQUIRE(resumed.has_value());
  CHECK(resumed->run_.status_ == run_status::waiting_timer);
  CHECK(workflows.fire_due_sleeps(at(300), ids).value() == 1U);
  auto woken = workflows.run(run_id);
  REQUIRE(woken.has_value());
  REQUIRE(woken->has_value());
  CHECK((**woken).status_ == run_status::runnable);

  // Back to running, then asleep again under a new key, then cancelled: the timer is cancelled with the run.
  REQUIRE(workflows
              .transition_run(transition(run_id, run_status::runnable, (**woken).last_event_sequence_, run_status::running,
                                         "019a0000-0000-7000-8000-000000000014", 301))
              .has_value());
  auto again = workflows.request_timer({.run_id_            = std::string(run_id),
                                        .expected_sequence_ = (**woken).last_event_sequence_ + 1U,
                                        .command_key_       = "later",
                                        .kind_              = st::timer_kind::sleep,
                                        .requested_ms_      = 1'000,
                                        .fire_at_           = at(1'302),
                                        .timer_id_          = "019a0000-0000-7000-8000-000000000032",
                                        .event_id_          = "019a0000-0000-7000-8000-000000000033",
                                        .correlation_id_    = "019a0000-0000-7000-8000-000000000090",
                                        .created_at_        = at(302)});
  INFO((again ? std::string_view{} : again.error().message()));
  REQUIRE(again.has_value());
  auto cancelled =
      controls.control(request(cancel, again->last_event_sequence_, "019a0000-0000-7000-8000-0000000000c2", 'i', 303));
  INFO((cancelled ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  CHECK(scalar(workspace.database_path(),
               "select count(*) from durable_timers where command_key = 'later' and status = 'cancelled'") == 1);
  CHECK(workflows.fire_due_sleeps(at(5'000), ids).value() == 0U);
}

namespace {

// One owned run driven through signals (ADR-0022): sends, receives and settlement against a single database.
struct signal_fixture {
  centurion::engine::store::testing::memory_database workspace_{"signals"};
  centurion::engine::store::database                 database_{open_database(workspace_.database_path())};
  centurion::engine::store::workflow_repository      workflows_{database_};
  centurion::engine::store::activity_repository      activities_{database_};
  std::string                                        run_id_{"019a0000-0000-7000-8000-000000000010"};
  std::uint64_t                                      next_{0x700};
  std::int64_t                                       clock_{10};

  signal_fixture() {
    REQUIRE(migrations().run(database_).has_value());
    REQUIRE(workflows_.insert_definition(definition()).has_value());
    REQUIRE(workflows_.create_run(new_run(run_id_, "019a0000-0000-7000-8000-000000000011")).has_value());
    REQUIRE(workflows_
                .transition_run(transition(run_id_, centurion::engine::store::run_status::pending, 1,
                                           centurion::engine::store::run_status::runnable, id(), 2))
                .has_value());
    link_console(workspace_.database_path(), run_id_);
    run_again();
  }

  auto id() -> std::string {
    return std::format("019a0000-0000-7000-8000-{:012x}", next_++);
  }

  auto current() -> centurion::engine::store::workflow_run {
    auto run = workflows_.run(run_id_);
    REQUIRE(run.has_value());
    REQUIRE(run->has_value());
    return **run;
  }

  // Takes the runnable run back to running, as an evaluation's claim would.
  auto run_again() -> void {
    auto const now = current();
    REQUIRE(now.status_ == centurion::engine::store::run_status::runnable);
    REQUIRE(workflows_
                .transition_run(transition(run_id_, centurion::engine::store::run_status::runnable, now.last_event_sequence_,
                                           centurion::engine::store::run_status::running, id(), ++clock_))
                .has_value());
  }

  auto send(std::string key, std::string name, std::string payload, std::string scope = "principal:operator")
      -> std::expected<centurion::engine::store::signal_send_result, centurion::engine::store::error> {
    auto request   = identity(std::move(key), 's', "SendSignal" + name + payload);
    request.scope_ = std::move(scope);
    return workflows_.send_signal({.lineage_ref_    = "019a0000-0000-7000-8000-000000000080",
                                   .run_id_         = run_id_,
                                   .name_           = std::move(name),
                                   .payload_json_   = std::move(payload),
                                   .signal_id_      = id(),
                                   .event_id_       = id(),
                                   .correlation_id_ = "019a0000-0000-7000-8000-000000000090",
                                   .sent_at_        = at(++clock_),
                                   .request_        = std::move(request)});
  }

  auto receive(std::string key, std::string name, std::optional<std::int64_t> timeout_ms = std::nullopt)
      -> centurion::engine::store::workflow_run {
    auto received = workflows_.request_signal({.run_id_             = run_id_,
                                               .expected_sequence_  = current().last_event_sequence_,
                                               .command_key_        = std::move(key),
                                               .name_               = std::move(name),
                                               .timeout_ms_         = timeout_ms,
                                               .requested_event_id_ = id(),
                                               .outcome_event_id_   = id(),
                                               .correlation_id_     = "019a0000-0000-7000-8000-000000000090",
                                               .created_at_         = at(++clock_)});
    INFO((received ? std::string_view{} : received.error().message()));
    REQUIRE(received.has_value());
    return *received;
  }

  auto last_event() -> centurion::engine::store::workflow_event {
    auto history = workflows_.events(run_id_);
    REQUIRE(history.has_value());
    REQUIRE_FALSE(history->empty());
    return history->back();
  }

  auto ids() -> std::function<std::string()> {
    return [this] { return id(); };
  }
};

} // namespace

TEST_CASE("signals queue outside history, receives consume the oldest, and a send wakes a waiting run (ADR-0022)",
          "[store][signal]") {
  using centurion::engine::store::run_status;
  signal_fixture test;
  auto const     before = test.current().last_event_sequence_;

  // Sent while the run is running: queued, and its history is untouched.
  auto first = test.send("webhook-1", "photos.added", R"({"n":1})");
  INFO((first ? std::string_view{} : first.error().message()));
  REQUIRE(first.has_value());
  CHECK_FALSE(first->delivered_);
  CHECK(first->ordinal_ == 1U);
  REQUIRE(test.send("webhook-2", "photos.added", R"({"n":2})").has_value());
  CHECK(test.current().last_event_sequence_ == before);
  CHECK(test.current().status_ == run_status::running);

  // A receive takes the oldest at once, recording its command and outcome.
  CHECK(test.receive("more", "photos.added").status_ == run_status::runnable);
  auto received = test.last_event();
  CHECK(received.event_type_ == "signal.received");
  CHECK(received.command_key_ == std::optional<std::string>{"more"});
  CHECK(received.payload_json_.contains(R"("ordinal":1,"payload":{"n":1})"));
  test.run_again();
  CHECK(test.receive("again", "photos.added").status_ == run_status::runnable);
  CHECK(test.last_event().payload_json_.contains(R"("payload":{"n":2})"));
  test.run_again();

  // Nothing left: the run waits, with no deadline, and a send delivers to it in the same transaction.
  CHECK(test.receive("third", "photos.added").status_ == run_status::waiting_signal);
  CHECK(test.last_event().event_type_ == "signal.requested");
  CHECK(test.activities_.next_deadline().value() == std::nullopt);
  auto third = test.send("webhook-3", "photos.added", R"({"n":3})");
  REQUIRE(third.has_value());
  CHECK(third->delivered_);
  CHECK(test.current().status_ == run_status::runnable);
  CHECK(test.last_event().command_key_ == std::optional<std::string>{"third"});

  // A retried send replays its first outcome; the inbox holds all three, consumed in order.
  auto again = test.send("webhook-1", "photos.added", R"({"n":1})");
  REQUIRE(again.has_value());
  CHECK(again->replayed_);
  CHECK(again->signal_id_ == first->signal_id_);
  auto const inbox = test.workflows_.signals(test.run_id_);
  REQUIRE(inbox.has_value());
  REQUIRE(inbox->size() == 3U);
  CHECK(std::ranges::all_of(*inbox, &centurion::engine::store::workflow_signal::consumed_));
  CHECK((*inbox)[2].consumed_by_command_key_ == std::optional<std::string>{"third"});
}

TEST_CASE("a receive polls with a zero timeout, times out at its deadline, and bad sends are refused (ADR-0022)",
          "[store][signal]") {
  using centurion::engine::store::error_code;
  using centurion::engine::store::run_status;
  signal_fixture test;

  CHECK(test.receive("poll", "nudge", 0).status_ == run_status::runnable);
  CHECK(test.last_event().event_type_ == "signal.timed_out");
  test.run_again();

  auto const waiting = test.receive("wait", "nudge", 100);
  REQUIRE(waiting.status_ == run_status::waiting_signal);
  auto const deadline = test.activities_.next_deadline().value();
  REQUIRE(deadline.has_value());
  CHECK(test.workflows_.settle_signal_waits(*deadline - std::chrono::milliseconds{1}, test.ids()).value() == 0U);
  CHECK(test.workflows_.settle_signal_waits(*deadline, test.ids()).value() == 1U);
  CHECK(test.current().status_ == run_status::runnable);
  CHECK(test.last_event().event_type_ == "signal.timed_out");
  CHECK(test.last_event().command_key_ == std::optional<std::string>{"wait"});

  auto bad_name = test.send("bad-name", "no spaces", "{}");
  REQUIRE_FALSE(bad_name.has_value());
  CHECK(bad_name.error().code() == error_code::invalid_data);
  auto bad_payload = test.send("bad-payload", "nudge", "{not json");
  REQUIRE_FALSE(bad_payload.has_value());
  CHECK(bad_payload.error().code() == error_code::invalid_data);
  auto stranger = test.send("stranger", "nudge", "{}", "principal:someone-else");
  REQUIRE_FALSE(stranger.has_value());
  CHECK(stranger.error().code() == error_code::not_found);

  // A full inbox refuses the next send.
  execute(test.workspace_.database_path(), std::format(R"sql(
with recursive n(i) as (select 1 union all select i + 1 from n where i < 1000)
insert into workflow_signals (id, run_id, ordinal, name, payload_json, payload_sha256, status, sent_at)
select printf('019a0000-0000-7000-8000-%012x', 4096 + i), '{}', 100 + i, 'flood', '{{}}', '{}', 'pending', 1 from n;
)sql",
                                                       test.run_id_, std::string(64, '0')));
  auto full = test.send("full", "nudge", "{}");
  REQUIRE_FALSE(full.has_value());
  CHECK(full.error().code() == error_code::invalid_state);

  // An ended run takes no signals.
  test.run_again();
  auto finish         = transition(test.run_id_, run_status::running, test.current().last_event_sequence_, run_status::completed,
                                   test.id(), ++test.clock_);
  finish.result_json_ = "{}";
  REQUIRE(test.workflows_.transition_run(finish).has_value());
  auto ended = test.send("ended", "nudge", "{}");
  REQUIRE_FALSE(ended.has_value());
  CHECK(ended.error().code() == error_code::invalid_state);
}

TEST_CASE("a paused receive only fills the inbox, resume delivers what arrived, and cancel closes the wait (ADR-0022)",
          "[store][control][signal]") {
  using enum centurion::engine::store::run_control_operation;
  using centurion::engine::store::run_status;
  signal_fixture                                   test;
  centurion::engine::store::run_control_repository controls(test.database_);

  REQUIRE(test.receive("wait", "nudge").status_ == run_status::waiting_signal);
  auto paused =
      controls.control(request(pause, test.current().last_event_sequence_, "019a0000-0000-7000-8000-0000000000c0", 'g', 50));
  INFO((paused ? std::string_view{} : paused.error().message()));
  REQUIRE(paused.has_value());
  REQUIRE(controls
              .quiesce({.run_id_                    = test.run_id_,
                        .correlation_id_            = "019a0000-0000-7000-8000-000000000090",
                        .quiesced_at_               = at(51),
                        .evaluator_drained_run_ids_ = {test.run_id_},
                        .event_factory_             = factory()})
              .has_value());
  REQUIRE(test.current().status_ == run_status::paused);

  auto queued = test.send("while-paused", "nudge", R"({"late":true})");
  REQUIRE(queued.has_value());
  CHECK_FALSE(queued->delivered_);
  CHECK(test.workflows_.settle_signal_waits(at(60), test.ids()).value() == 0U);

  auto resumed =
      controls.control(request(resume, test.current().last_event_sequence_, "019a0000-0000-7000-8000-0000000000c1", 'h', 61));
  INFO((resumed ? std::string_view{} : resumed.error().message()));
  REQUIRE(resumed.has_value());
  CHECK(resumed->run_.status_ == run_status::waiting_signal);
  // The next pass delivers what arrived during the pause.
  CHECK(test.workflows_.settle_signal_waits(at(62), test.ids()).value() == 1U);
  CHECK(test.current().status_ == run_status::runnable);
  CHECK(test.last_event().payload_json_.contains(R"("payload":{"late":true})"));

  test.run_again();
  REQUIRE(test.receive("later", "nudge", 1'000).status_ == run_status::waiting_signal);
  auto cancelled =
      controls.control(request(cancel, test.current().last_event_sequence_, "019a0000-0000-7000-8000-0000000000c2", 'i', 70));
  INFO((cancelled ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  CHECK(scalar(test.workspace_.database_path(),
               "select count(*) from workflow_signal_waits where command_key = 'later' and status = 'cancelled'") == 1);
  CHECK(test.workflows_.settle_signal_waits(at(5'000), test.ids()).value() == 0U);
}
