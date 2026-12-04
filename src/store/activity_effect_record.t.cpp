// Verifies fenced durable extension effect records and reference-aware staging reclamation.
// The suite exercises the crash windows ADR-0045 exists for rather than mirroring the
// implementation: an intent that must commit before its effect, an exact repeat that returns the
// committed row, changed content refused under an existing operation key, an obsolete generation
// that can document a prior effect but can neither admit a new one nor take terminal success, a
// host that dies between spawning a process and recording its identity, and staging retained by
// reference rather than reclaimed by age. Databases are reopened where durability is the claim.
// Moved from Centurion tests/store (b98cb4aa), without the migration 0025 history case.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.crypto;
import centurion.engine.store;
import std;

#include "store_testing.hpp"

namespace {

constexpr auto evidence_time(std::int64_t offset = 0) -> centurion::engine::store::timestamp {
  return centurion::engine::store::timestamp(std::chrono::milliseconds(1'791'000'000'000 + offset));
}

auto evidence_uuid(std::uint64_t value) -> std::string {
  return std::format("019e0000-0000-7000-8000-{:012x}", value);
}

auto open_database(const std::filesystem::path& path) -> centurion::engine::store::database {
  auto connection = centurion::engine::store::database::open(centurion::engine::store::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto migrate(centurion::engine::store::database& connection) -> void {
  auto applied = centurion::engine::store::migrate(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  const auto value = sqlite3_column_int64(query, 0);
  sqlite3_finalize(query);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return value;
}

auto prepare_running_workflow(centurion::engine::store::workflow_repository& workflows, const std::string& run_id,
                              std::uint64_t event_base = 2, bool insert_definition = true)
    -> centurion::engine::store::workflow_run {
  if (insert_definition) {
    REQUIRE(workflows
                .insert_definition(centurion::engine::store::workflow_definition{
                    .id_                    = evidence_uuid(1),
                    .name_                  = "effect-record-tests",
                    .version_               = 1,
                    .source_                = "return activity.run()\n",
                    .source_sha256_         = std::string(64, 'c'),
                    .lua_version_           = "5.5",
                    .engine_version_        = "1",
                    .capabilities_json_     = "{}",
                    .default_policy_json_   = "{}",
                    .origin_                = centurion::engine::store::workflow_origin::builtin,
                    .created_by_session_id_ = std::nullopt,
                    .created_at_            = evidence_time(),
                })
                .has_value());
  }
  REQUIRE(workflows
              .create_run(centurion::engine::store::new_workflow_run{
                  .id_                    = run_id,
                  .definition_id_         = evidence_uuid(1),
                  .parent_run_id_         = std::nullopt,
                  .root_run_id_           = std::nullopt,
                  .continued_from_run_id_ = std::nullopt,
                  .history_generation_    = 0,
                  .parent_command_key_    = std::nullopt,
                  .input_json_            = "{}",
                  .policy_snapshot_json_  = "{}",
                  .budget_snapshot_json_  = "{}",
                  .auto_resume_           = true,
                  .event_id_              = evidence_uuid(event_base),
                  .correlation_id_        = run_id,
                  .started_payload_json_  = "{}",
                  .created_at_            = evidence_time(1),
              })
              .has_value());
  REQUIRE(workflows
              .transition_run(centurion::engine::store::run_transition{
                  .run_id_             = run_id,
                  .expected_status_    = centurion::engine::store::run_status::pending,
                  .expected_sequence_  = 1,
                  .target_status_      = centurion::engine::store::run_status::runnable,
                  .result_json_        = std::nullopt,
                  .error_json_         = std::nullopt,
                  .event_id_           = evidence_uuid(event_base + 1),
                  .event_type_         = "workflow.status_changed",
                  .command_key_        = std::nullopt,
                  .activity_id_        = std::nullopt,
                  .causation_event_id_ = std::nullopt,
                  .correlation_id_     = run_id,
                  .payload_json_       = "{}",
                  .created_at_         = evidence_time(2),
              })
              .has_value());
  auto running = workflows.transition_run(centurion::engine::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::engine::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::engine::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = evidence_uuid(event_base + 2),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = evidence_time(3),
  });
  INFO((running.has_value() ? std::string_view{} : running.error().message()));
  REQUIRE(running.has_value());
  return std::move(*running);
}

auto schedule_effect(centurion::engine::store::activity_repository& activities, const centurion::engine::store::workflow_run& run,
                     std::uint64_t activity_id, centurion::engine::store::activity_effect effect, std::uint64_t event_id)
    -> centurion::engine::store::activity {
  auto scheduled = activities.schedule(centurion::engine::store::schedule_activity_request{
      .id_                         = evidence_uuid(activity_id),
      .run_id_                     = run.id_,
      .command_key_                = std::format("command-{:x}", activity_id),
      .activity_type_              = "acme.spawn",
      .effect_                     = effect,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"value":1})json",
      .input_sha256_               = std::string(64, 'd'),
      .retry_policy_json_          = R"json({"max_attempts":3})json",
      .timeout_at_                 = std::nullopt,
      .expected_run_status_        = centurion::engine::store::run_status::running,
      .expected_run_sequence_      = run.last_event_sequence_,
      .event_id_                   = evidence_uuid(event_id),
      .correlation_id_             = run.id_,
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = evidence_time(4),
      .contract_id_                = std::nullopt,
  });
  INFO((scheduled.has_value() ? std::string_view{} : scheduled.error().message()));
  REQUIRE(scheduled.has_value());
  return std::move(*scheduled);
}

auto claim(centurion::engine::store::activity_repository& activities, std::string_view worker, std::uint64_t attempt_id,
           std::int64_t now_offset, std::int64_t lease_offset) -> centurion::engine::store::activity_claim {
  auto claimed = activities.claim_next(
      centurion::engine::store::claim_activity_request{.worker_id_        = std::string(worker),
                                                       .attempt_id_       = evidence_uuid(attempt_id),
                                                       .now_              = evidence_time(now_offset),
                                                       .lease_expires_at_ = evidence_time(lease_offset),
                                                       .served_ = centurion::engine::store::testing::every_effect("acme.spawn")});
  INFO((claimed.has_value() ? std::string_view{} : claimed.error().message()));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  return std::move(**claimed);
}

/** @brief Build a publication request whose digest is derived from the content, as a publisher would. */
auto publication(std::uint64_t record_id, const centurion::engine::store::activity_claim& claim, std::string operation_key,
                 centurion::engine::store::effect_record_kind kind, std::string content_json, std::int64_t at_offset)
    -> centurion::engine::store::publish_effect_record_request {
  return centurion::engine::store::publish_effect_record_request{
      .id_                               = evidence_uuid(record_id),
      .activity_id_                      = claim.activity_.id_,
      .attempt_id_                       = claim.attempt_.id_,
      .operation_key_                    = std::move(operation_key),
      .kind_                             = kind,
      .content_json_                     = content_json,
      .content_sha256_                   = centurion::engine::crypto::sha256_hex(content_json),
      .expected_cancellation_generation_ = claim.activity_.cancellation_generation_,
      .expected_lease_generation_        = claim.attempt_.lease_generation_,
      .terminal_                         = false,
      .process_identity_                 = std::nullopt,
      .staged_object_key_                = std::nullopt,
      .published_at_                     = evidence_time(at_offset),
  };
}

} // namespace

TEST_CASE("an intent commits durably and an exact repeat returns the committed record", "[store][evidence][SCN-2674]") {
  centurion::engine::store::testing::file_database workspace("intent");
  std::string                                      record_id;
  centurion::engine::store::timestamp              committed_at{};
  {
    auto connection = open_database(workspace.database_path());
    migrate(connection);
    centurion::engine::store::workflow_repository workflows(connection);
    centurion::engine::store::activity_repository activities(connection);
    auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
    schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::at_most_once, 0x50);
    auto claimed = claim(activities, "spawner", 0x60, 10, 10'000);

    auto intent = activities.publish_effect_record(publication(
        0x70, claimed, "spawn:build", centurion::engine::store::effect_record_kind::intent, R"json({"argv":["build"]})json", 20));
    INFO((intent.has_value() ? std::string_view{} : intent.error().message()));
    REQUIRE(intent.has_value());
    CHECK_FALSE(intent->replayed_);
    CHECK(intent->record_.disposition_ == centurion::engine::store::effect_record_disposition::admitted);
    record_id    = intent->record_.id_;
    committed_at = intent->record_.published_at_;

    // A handler that cannot tell whether its first publish committed republishes the same key and
    // content. It must observe the committed record rather than mint a second one, because a
    // second intent row would be a second admitted effect.
    auto repeat = activities.publish_effect_record(publication(0x71, claimed, "spawn:build",
                                                               centurion::engine::store::effect_record_kind::intent,
                                                               R"json({"argv":["build"]})json", 999));
    REQUIRE(repeat.has_value());
    CHECK(repeat->replayed_);
    CHECK(repeat->record_.id_ == record_id);
    CHECK(repeat->record_.published_at_ == committed_at);
    REQUIRE(connection.close().has_value());
  }
  CHECK(scalar(workspace.database_path(), "select count(*) from activity_effect_records") == 1);

  // An acknowledgement means a durable commit, so the record survives losing the process entirely.
  auto                                          reopened = open_database(workspace.database_path());
  centurion::engine::store::activity_repository recovered(reopened);
  auto                                          records = recovered.effect_records(evidence_uuid(0x40));
  REQUIRE(records.has_value());
  REQUIRE(records->size() == 1);
  CHECK(records->front().id_ == record_id);
  CHECK(records->front().published_at_ == committed_at);
  CHECK(records->front().kind_ == centurion::engine::store::effect_record_kind::intent);
  CHECK(records->front().content_sha256_ == centurion::engine::crypto::sha256_hex(R"json({"argv":["build"]})json"));
}

TEST_CASE("changed content under an existing operation key is refused", "[store][evidence][SCN-2675]") {
  centurion::engine::store::testing::memory_database workspace("conflict");
  auto                                               connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::at_most_once, 0x50);
  auto claimed = claim(activities, "spawner", 0x60, 10, 10'000);
  REQUIRE(
      activities
          .publish_effect_record(publication(0x70, claimed, "spawn:build", centurion::engine::store::effect_record_kind::intent,
                                             R"json({"argv":["build"]})json", 20))
          .has_value());

  auto changed = activities.publish_effect_record(publication(
      0x71, claimed, "spawn:build", centurion::engine::store::effect_record_kind::intent, R"json({"argv":["deploy"]})json", 30));
  REQUIRE_FALSE(changed.has_value());
  CHECK(changed.error().code() == centurion::engine::store::error_code::conflict);

  // A different kind under the same key is the same contradiction and is refused identically.
  auto rekinded = activities.publish_effect_record(publication(
      0x72, claimed, "spawn:build", centurion::engine::store::effect_record_kind::evidence, R"json({"argv":["build"]})json", 40));
  REQUIRE_FALSE(rekinded.has_value());
  CHECK(rekinded.error().code() == centurion::engine::store::error_code::conflict);

  auto records = activities.effect_records(evidence_uuid(0x40));
  REQUIRE(records.has_value());
  REQUIRE(records->size() == 1);
  CHECK(records->front().content_json_ == R"json({"argv":["build"]})json");
}

TEST_CASE("an obsolete generation cannot admit a new effect or terminal success, but late evidence still documents one",
          "[store][evidence][SCN-2675]") {
  centurion::engine::store::testing::memory_database workspace("fence");
  auto                                               connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::idempotent, 0x50);

  auto first = claim(activities, "worker-one", 0x60, 10, 1'000);
  REQUIRE(activities
              .publish_effect_record(publication(0x70, first, "spawn:build", centurion::engine::store::effect_record_kind::intent,
                                                 R"json({"argv":["build"]})json", 20))
              .has_value());

  // The first worker's lease expires and recovery hands the activity to a second worker, which is
  // exactly how a generation becomes obsolete without anybody telling the first worker.
  auto recovered = activities.recover_expired(evidence_time(5'000));
  REQUIRE(recovered.has_value());
  auto second = claim(activities, "worker-two", 0x61, 6'000, 20'000);
  REQUIRE(second.attempt_.lease_generation_ > first.attempt_.lease_generation_);

  // A new effect under a dead fence is refused: an obsolete generation must not admit one.
  auto stale_intent = activities.publish_effect_record(publication(
      0x72, first, "spawn:retry", centurion::engine::store::effect_record_kind::intent, R"json({"argv":["retry"]})json", 6'100));
  REQUIRE_FALSE(stale_intent.has_value());
  CHECK(stale_intent.error().code() == centurion::engine::store::error_code::conflict);

  // A checkpoint asserts live ownership the first worker no longer holds, so it is refused too.
  auto stale_checkpoint = activities.publish_effect_record(publication(0x73, first, "spawn:build/started",
                                                                       centurion::engine::store::effect_record_kind::checkpoint,
                                                                       R"json({"phase":"started"})json", 6'200));
  REQUIRE_FALSE(stale_checkpoint.has_value());
  CHECK(stale_checkpoint.error().code() == centurion::engine::store::error_code::conflict);

  // Late evidence is the one thing that must survive a dead fence: the first worker may hold the
  // only knowledge that the effect really ran, and discarding it would make an executed effect
  // look retryable.
  auto late = activities.publish_effect_record(publication(0x74, first, "spawn:build/exit",
                                                           centurion::engine::store::effect_record_kind::evidence,
                                                           R"json({"exit_code":0})json", 6'300));
  INFO((late.has_value() ? std::string_view{} : late.error().message()));
  REQUIRE(late.has_value());
  CHECK(late->record_.disposition_ == centurion::engine::store::effect_record_disposition::documentary);

  // Documenting the effect must not revive eligibility, and terminal acceptance stays separately
  // fenced: the obsolete generation still cannot complete the activity.
  auto stale_completion = activities.complete(centurion::engine::store::complete_activity_request{
      .activity_id_        = first.activity_.id_,
      .attempt_id_         = first.attempt_.id_,
      .worker_id_          = "worker-one",
      .lease_generation_   = first.attempt_.lease_generation_,
      .result_json_        = R"json({"ok":true})json",
      .evidence_json_      = "{}",
      .event_id_           = evidence_uuid(0x80),
      .correlation_id_     = run.id_,
      .event_payload_json_ = "{}",
      .completed_at_       = evidence_time(6'400),
  });
  REQUIRE_FALSE(stale_completion.has_value());

  auto observed = activities.find(evidence_uuid(0x40));
  REQUIRE(observed.has_value());
  REQUIRE(observed->has_value());
  CHECK((**observed).status_ == centurion::engine::store::activity_status::running);
  CHECK((**observed).lease_owner_ == std::optional<std::string>{"worker-two"});
  CHECK((**observed).lease_generation_ == second.attempt_.lease_generation_);
}

TEST_CASE("a crash between spawning a process and recording its identity leaves ambiguity, not absence",
          "[store][evidence][SCN-2676]") {
  centurion::engine::store::testing::file_database workspace("ambiguous");
  {
    auto connection = open_database(workspace.database_path());
    migrate(connection);
    centurion::engine::store::workflow_repository workflows(connection);
    centurion::engine::store::activity_repository activities(connection);
    auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));

    // 0x40 admits an intent and then the host dies before publishing process identity.
    schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::at_most_once, 0x50);
    auto spawning = claim(activities, "spawner", 0x60, 10, 10'000);
    REQUIRE(activities
                .publish_effect_record(publication(0x70, spawning, "spawn:build",
                                                   centurion::engine::store::effect_record_kind::intent,
                                                   R"json({"argv":["build"]})json", 20))
                .has_value());

    // 0x41 is claimed in its own run and dies before admitting anything at all.
    auto untouched_run = prepare_running_workflow(workflows, evidence_uuid(0x21), 0x30, false);
    schedule_effect(activities, untouched_run, 0x41, centurion::engine::store::activity_effect::at_most_once, 0x51);
    claim(activities, "spawner", 0x61, 30, 10'000);
    REQUIRE(connection.close().has_value());
  }

  auto                                          reopened = open_database(workspace.database_path());
  centurion::engine::store::activity_repository activities(reopened);

  // The intent committed, so an effect may have started and nothing proves what it did. This is
  // ambiguity: the durable record must not be readable as "nothing happened".
  auto ambiguous = activities.effect_records(evidence_uuid(0x40));
  REQUIRE(ambiguous.has_value());
  REQUIRE(ambiguous->size() == 1);
  CHECK(ambiguous->front().kind_ == centurion::engine::store::effect_record_kind::intent);
  CHECK(ambiguous->front().disposition_ == centurion::engine::store::effect_record_disposition::admitted);
  CHECK_FALSE(ambiguous->front().process_identity_.has_value());
  CHECK_FALSE(ambiguous->front().terminal_);

  // No intent committed, which is the only shape that proves absence.
  auto untouched = activities.effect_records(evidence_uuid(0x41));
  REQUIRE(untouched.has_value());
  CHECK(untouched->empty());
}

TEST_CASE("a record cannot document an effect that was never admitted", "[store][evidence][SCN-2676]") {
  centurion::engine::store::testing::memory_database workspace("no-intent");
  auto                                               connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::at_most_once, 0x50);
  auto claimed = claim(activities, "spawner", 0x60, 10, 10'000);

  // Without an admitted intent there is no prior effect for evidence to document, so accepting one
  // would let a record assert an effect that the ordering rule says cannot have started.
  auto orphan_evidence = activities.publish_effect_record(publication(0x70, claimed, "spawn:build/exit",
                                                                      centurion::engine::store::effect_record_kind::evidence,
                                                                      R"json({"exit_code":0})json", 20));
  CHECK_FALSE(orphan_evidence.has_value());
  auto orphan_checkpoint = activities.publish_effect_record(publication(0x71, claimed, "spawn:build/started",
                                                                        centurion::engine::store::effect_record_kind::checkpoint,
                                                                        R"json({"phase":"started"})json", 30));
  CHECK_FALSE(orphan_checkpoint.has_value());
  CHECK(scalar(workspace.database_path(), "select count(*) from activity_effect_records") == 0);
}

TEST_CASE("process identity is refused unless every component that separates it from a reused pid is present",
          "[store][evidence][SCN-2676]") {
  centurion::engine::store::testing::memory_database workspace("identity");
  auto                                               connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::at_most_once, 0x50);
  auto claimed = claim(activities, "spawner", 0x60, 10, 10'000);
  REQUIRE(
      activities
          .publish_effect_record(publication(0x70, claimed, "spawn:build", centurion::engine::store::effect_record_kind::intent,
                                             R"json({"argv":["build"]})json", 20))
          .has_value());

  auto bare_pid = publication(0x71, claimed, "spawn:build/started", centurion::engine::store::effect_record_kind::checkpoint,
                              R"json({"phase":"started"})json", 30);
  bare_pid.process_identity_ =
      centurion::engine::store::effect_process_identity{.pid_ = 4242, .start_token_ = "", .process_group_ = "pgid-4242"};
  auto refused_bare = activities.publish_effect_record(bare_pid);
  CHECK_FALSE(refused_bare.has_value());

  // Identity belongs to a checkpoint; an evidence record carrying it would put ownership evidence
  // where nothing asserts live ownership.
  auto misplaced = publication(0x72, claimed, "spawn:build/exit", centurion::engine::store::effect_record_kind::evidence,
                               R"json({"exit_code":0})json", 40);
  misplaced.process_identity_ = centurion::engine::store::effect_process_identity{
      .pid_ = 4242, .start_token_ = "boot-7:191919", .process_group_ = "pgid-4242"};
  CHECK_FALSE(activities.publish_effect_record(misplaced).has_value());

  // Only a complete identity on a checkpoint is accepted.
  auto complete = publication(0x73, claimed, "spawn:build/started", centurion::engine::store::effect_record_kind::checkpoint,
                              R"json({"phase":"started"})json", 50);
  complete.process_identity_ = centurion::engine::store::effect_process_identity{
      .pid_ = 4242, .start_token_ = "boot-7:191919", .process_group_ = "pgid-4242"};
  auto accepted = activities.publish_effect_record(complete);
  INFO((accepted.has_value() ? std::string_view{} : accepted.error().message()));
  REQUIRE(accepted.has_value());
  REQUIRE(accepted->record_.process_identity_.has_value());
  CHECK(accepted->record_.process_identity_->start_token_ == "boot-7:191919");

  // A terminal flag on anything but evidence would let a checkpoint claim an outcome.
  auto terminal_checkpoint =
      publication(0x74, claimed, "spawn:build/progress", centurion::engine::store::effect_record_kind::checkpoint,
                  R"json({"phase":"half"})json", 60);
  terminal_checkpoint.terminal_ = true;
  CHECK_FALSE(activities.publish_effect_record(terminal_checkpoint).has_value());
}

TEST_CASE("unreferenced staging is reclaimable while staging referenced by evidence is retained", "[store][evidence][SCN-2676]") {
  centurion::engine::store::testing::memory_database workspace("staging");
  auto                                               connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::at_most_once, 0x50);
  auto claimed = claim(activities, "spawner", 0x60, 10, 10'000);
  REQUIRE(
      activities
          .publish_effect_record(publication(0x70, claimed, "spawn:build", centurion::engine::store::effect_record_kind::intent,
                                             R"json({"argv":["build"]})json", 20))
          .has_value());
  auto referencing      = publication(0x71, claimed, "spawn:build/output", centurion::engine::store::effect_record_kind::evidence,
                                      R"json({"bytes":900})json", 30);
  referencing.terminal_ = true;
  referencing.staged_object_key_ = "staged-output";
  REQUIRE(activities.publish_effect_record(referencing).has_value());

  auto reclaimable =
      activities.reclaimable_staged_objects(std::vector<std::string>{"staged-output", "orphaned-partial", "another-orphan"});
  INFO((reclaimable.has_value() ? std::string_view{} : reclaimable.error().message()));
  REQUIRE(reclaimable.has_value());
  CHECK(*reclaimable == std::vector<std::string>{"another-orphan", "orphaned-partial"});

  // Reclamation is reference-aware rather than age-based, so the staged output backing committed
  // evidence stays available no matter how long ago it was written.
  CHECK(std::ranges::find(*reclaimable, "staged-output") == reclaimable->end());
  auto empty = activities.reclaimable_staged_objects({});
  REQUIRE(empty.has_value());
  CHECK(empty->empty());
}

/** @brief Fail a claimed attempt the way the worker does once its handler admitted an effect. */
auto fail_with_unadmitted_outcome(centurion::engine::store::activity_repository&  activities,
                                  const centurion::engine::store::activity_claim& claimed, std::uint64_t event_id,
                                  std::optional<std::uint64_t> timer_id, std::optional<std::int64_t> retry_at)
    -> std::expected<centurion::engine::store::activity, centurion::engine::store::error> {
  return activities.fail(centurion::engine::store::fail_activity_request{
      .activity_id_        = claimed.activity_.id_,
      .attempt_id_         = claimed.attempt_.id_,
      .worker_id_          = claimed.attempt_.worker_id_,
      .lease_generation_   = claimed.activity_.lease_generation_,
      .error_class_        = "unavailable",
      .error_message_      = "the spawned build reported a transient failure",
      .error_json_         = R"json({"code":"unavailable","retryable":true})json",
      .timer_id_           = timer_id ? std::optional{evidence_uuid(*timer_id)} : std::nullopt,
      .retry_at_           = retry_at ? std::optional{evidence_time(*retry_at)} : std::nullopt,
      .event_id_           = evidence_uuid(event_id),
      .correlation_id_     = claimed.activity_.run_id_,
      .event_payload_json_ = R"json({"schema_version":1,"error":{"code":"unavailable"}})json",
      .failed_at_          = evidence_time(200),
      .unresolved_         = true,
  });
}

TEST_CASE("an idempotent activity whose admitted effect failed retryably is retried, not parked forever",
          "[store][evidence][SCN-2660]") {
  centurion::engine::store::testing::memory_database workspace("unresolved-idempotent");
  auto                                               connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::idempotent, 0x50);

  auto claimed = claim(activities, "spawner", 0x60, 10, 10'000);
  REQUIRE(
      activities
          .publish_effect_record(publication(0x70, claimed, "spawn:build", centurion::engine::store::effect_record_kind::intent,
                                             R"json({"argv":["build"]})json", 20))
          .has_value());

  // The handler admitted its effect and then failed retryably. Nothing proved the effect's outcome,
  // so the worker reports the failure as unresolved -- the same durable shape a lease expiry leaves.
  auto failed = fail_with_unadmitted_outcome(activities, claimed, 0x80, 0x81, 300);
  INFO((failed.has_value() ? std::string_view{} : failed.error().message()));
  REQUIRE(failed.has_value());

  // `idempotent` froze the contract that repetition is safe, so the unadmitted outcome does not
  // strand the activity: it waits for its retry exactly as `recover_expired` would return it.
  CHECK(failed->status_ == centurion::engine::store::activity_status::waiting_retry);
  auto timers = activities.timers(claimed.activity_.id_);
  REQUIRE(timers.has_value());
  REQUIRE(timers->size() == 1);
  CHECK(timers->front().fire_at_ == evidence_time(300));
  CHECK(timers->front().status_ == centurion::engine::store::timer_status::pending);

  // The same evidence read by the crash path agrees, which is the whole point: the fate of an
  // activity cannot depend on whether its worker returned or its host died.
  auto events = workflows.events(run.id_);
  REQUIRE(events.has_value());
  CHECK(events->back().event_type_ == "activity.retry_scheduled");
}

TEST_CASE("an at-most-once activity whose admitted effect failed is parked for reconciliation", "[store][evidence][SCN-2660]") {
  centurion::engine::store::testing::memory_database workspace("unresolved-at-most-once");
  auto                                               connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::at_most_once, 0x50);

  auto claimed = claim(activities, "spawner", 0x60, 10, 10'000);
  REQUIRE(
      activities
          .publish_effect_record(publication(0x70, claimed, "spawn:build", centurion::engine::store::effect_record_kind::intent,
                                             R"json({"argv":["build"]})json", 20))
          .has_value());

  auto failed = fail_with_unadmitted_outcome(activities, claimed, 0x80, 0x81, 300);
  INFO((failed.has_value() ? std::string_view{} : failed.error().message()));
  REQUIRE(failed.has_value());

  // Repeating an at-most-once effect whose outcome nobody observed is exactly what ADR-0045 forbids,
  // so this one parks and arms no timer, whatever the caller asked for.
  CHECK(failed->status_ == centurion::engine::store::activity_status::reconciliation_required);
  auto timers = activities.timers(claimed.activity_.id_);
  REQUIRE(timers.has_value());
  CHECK(timers->empty());
}

namespace {

/** @brief Cancel a claimed activity and assert that doing so moved neither generation. */
auto cancel_claimed(centurion::engine::store::activity_repository& activities, const centurion::engine::store::workflow_run& run,
                    const centurion::engine::store::activity_claim& claimed, std::uint64_t event_id, std::int64_t at_offset)
    -> void {
  auto cancelled = activities.cancel(centurion::engine::store::cancel_activity_request{
      .activity_id_        = claimed.activity_.id_,
      .reason_             = "operator cancelled the build",
      .event_id_           = evidence_uuid(event_id),
      .correlation_id_     = run.id_,
      .event_payload_json_ = R"json({"schema_version":1,"reason":"operator"})json",
      .cancelled_at_       = evidence_time(at_offset),
  });
  INFO((cancelled.has_value() ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  // Cancellation moves neither generation, so the handler still holds what looks like a live fence
  // and a generation comparison alone cannot refuse anything it publishes next.
  CHECK(cancelled->lease_generation_ == claimed.activity_.lease_generation_);
  CHECK(cancelled->cancellation_generation_ == claimed.activity_.cancellation_generation_);
}

} // namespace

TEST_CASE("a cancelled activity admits no first effect even though cancellation moves no generation",
          "[store][evidence][SCN-2661]") {
  centurion::engine::store::testing::memory_database workspace("cancel-fence-intent");
  auto                                               connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::at_most_once, 0x50);

  // The handler had admitted nothing when the cancel landed, so the activity's own status is the
  // only thing that can refuse its first intent. Admitting one would be the store telling a handler
  // that a brand-new effect is authorized on an activity nobody will ever accept a result for.
  auto unstarted = claim(activities, "spawner", 0x60, 10, 10'000);
  cancel_claimed(activities, run, unstarted, 0x80, 100);

  auto first_intent = activities.publish_effect_record(publication(0x81, unstarted, "spawn:build",
                                                                   centurion::engine::store::effect_record_kind::intent,
                                                                   R"json({"argv":["build"]})json", 110));
  REQUIRE_FALSE(first_intent.has_value());
  CHECK(first_intent.error().code() == centurion::engine::store::error_code::conflict);

  auto records = activities.effect_records(unstarted.activity_.id_);
  REQUIRE(records.has_value());
  CHECK(records->empty());
}

TEST_CASE("a cancelled activity takes no checkpoint but still records the evidence of what already ran",
          "[store][evidence][SCN-2661]") {
  centurion::engine::store::testing::memory_database workspace("cancel-fence-checkpoint");
  auto                                               connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::at_most_once, 0x50);

  auto started = claim(activities, "spawner", 0x60, 10, 10'000);
  REQUIRE(
      activities
          .publish_effect_record(publication(0x70, started, "spawn:build", centurion::engine::store::effect_record_kind::intent,
                                             R"json({"argv":["build"]})json", 20))
          .has_value());
  cancel_claimed(activities, run, started, 0x80, 100);

  // A checkpoint asserts live ownership of an activity nobody will ever accept a result for.
  auto late_checkpoint = activities.publish_effect_record(publication(0x81, started, "spawn:build/started",
                                                                      centurion::engine::store::effect_record_kind::checkpoint,
                                                                      R"json({"phase":"started"})json", 110));
  REQUIRE_FALSE(late_checkpoint.has_value());
  CHECK(late_checkpoint.error().code() == centurion::engine::store::error_code::conflict);

  // Evidence keeps crossing the fence: an effect that really ran before the cancel must stay
  // visible, and recording it changes no status.
  auto late_evidence = activities.publish_effect_record(publication(0x82, started, "spawn:build/exit",
                                                                    centurion::engine::store::effect_record_kind::evidence,
                                                                    R"json({"exit_code":0})json", 120));
  INFO((late_evidence.has_value() ? std::string_view{} : late_evidence.error().message()));
  REQUIRE(late_evidence.has_value());
  auto still_cancelled = activities.find(started.activity_.id_);
  REQUIRE(still_cancelled.has_value());
  REQUIRE(still_cancelled->has_value());
  CHECK((**still_cancelled).status_ == centurion::engine::store::activity_status::cancelled);
}

TEST_CASE("an attempt admits at most one operation, so a second operation cannot hide behind the first",
          "[store][evidence][SCN-2675]") {
  centurion::engine::store::testing::memory_database workspace("one-operation");
  auto                                               connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  auto                                          run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, centurion::engine::store::activity_effect::at_most_once, 0x50);

  auto claimed = claim(activities, "spawner", 0x60, 10, 10'000);
  REQUIRE(
      activities
          .publish_effect_record(publication(0x70, claimed, "spawn:build", centurion::engine::store::effect_record_kind::intent,
                                             R"json({"argv":["build"]})json", 20))
          .has_value());

  // Operation B under a live fence is refused. Admitting it would let operation A's terminal
  // evidence classify the whole attempt `resolved` while B's effect stayed unaccounted for.
  auto second = activities.publish_effect_record(publication(
      0x71, claimed, "spawn:deploy", centurion::engine::store::effect_record_kind::intent, R"json({"argv":["deploy"]})json", 30));
  REQUIRE_FALSE(second.has_value());
  CHECK(second.error().code() == centurion::engine::store::error_code::conflict);

  // The one admitted operation still replays and still resolves normally.
  auto repeat = activities.publish_effect_record(publication(
      0x70, claimed, "spawn:build", centurion::engine::store::effect_record_kind::intent, R"json({"argv":["build"]})json", 20));
  REQUIRE(repeat.has_value());
  CHECK(repeat->replayed_);

  auto records = activities.effect_records(claimed.activity_.id_);
  REQUIRE(records.has_value());
  CHECK(records->size() == 1);
}

TEST_CASE("an admitted intent records the dispatch of an attempt the worker left undispatched (ADR-0019)",
          "[store][evidence][dispatch]") {
  namespace st = centurion::engine::store;
  st::testing::memory_database workspace("intent-records-dispatch");
  auto                         connection = open_database(workspace.database_path());
  migrate(connection);
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  auto                    run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, st::activity_effect::at_most_once, 0x50);
  auto       claimed  = claim(activities, "sender", 0x60, 10, 10'000);
  auto const dispatch = [&] {
    auto attempts = activities.attempts(claimed.activity_.id_);
    REQUIRE(attempts.has_value());
    REQUIRE(attempts->size() == 1U);
    return attempts->front().dispatch_;
  };
  REQUIRE(dispatch() == st::dispatch_state::not_dispatched);

  REQUIRE(activities
              .publish_effect_record(
                  publication(0x70, claimed, "send:hello", st::effect_record_kind::intent, R"json({"to":"ops"})json", 20))
              .has_value());

  // The intent is the handler's permission to start its effect, so from its commit on the attempt is
  // dispatched: an expired lease now parks it rather than retrying it.
  CHECK(dispatch() == st::dispatch_state::dispatched);
}

TEST_CASE("an expired at-most-once attempt left undispatched with no intent is retried; with an intent it parks (ADR-0019)",
          "[store][evidence][dispatch]") {
  namespace st = centurion::engine::store;
  st::testing::memory_database workspace("undispatched-recovery");
  auto                         connection = open_database(workspace.database_path());
  migrate(connection);
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  auto                    first  = prepare_running_workflow(workflows, evidence_uuid(0x20));
  auto                    second = prepare_running_workflow(workflows, evidence_uuid(0x21), 0x100, false);
  schedule_effect(activities, first, 0x40, st::activity_effect::at_most_once, 0x50);
  schedule_effect(activities, second, 0x41, st::activity_effect::at_most_once, 0x51);
  // Both claimed by a worker that left them undispatched (a declared handler); only the second declared its intent.
  auto before = claim(activities, "sender", 0x60, 10, 100);
  auto after  = claim(activities, "sender", 0x61, 10, 100);
  REQUIRE(activities
              .publish_effect_record(
                  publication(0x70, after, "send:hello", st::effect_record_kind::intent, R"json({"to":"ops"})json", 20))
              .has_value());

  auto recovered = activities.recover_expired(evidence_time(500));
  REQUIRE(recovered.has_value());
  CHECK(recovered->retryable_ == 1U);
  CHECK(recovered->reconciliation_required_ == 1U);
  auto const status = [&](st::activity_claim const& of) {
    auto read = activities.find(of.activity_.id_);
    REQUIRE(read.has_value());
    REQUIRE(read->has_value());
    return (**read).status_;
  };
  CHECK(status(before) == st::activity_status::pending);
  CHECK(status(after) == st::activity_status::reconciliation_required);
}

TEST_CASE("an at-most-once attempt that fails before its intent arms its retry (ADR-0019)", "[store][evidence][dispatch]") {
  namespace st = centurion::engine::store;
  st::testing::memory_database workspace("undispatched-failure");
  auto                         connection = open_database(workspace.database_path());
  migrate(connection);
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  auto                    run = prepare_running_workflow(workflows, evidence_uuid(0x20));
  schedule_effect(activities, run, 0x40, st::activity_effect::at_most_once, 0x50);
  auto claimed = claim(activities, "sender", 0x60, 10, 10'000);

  // What the worker sends for a handler that failed before publishing anything: no admitted effect, so not unresolved.
  auto failed = activities.fail(st::fail_activity_request{
      .activity_id_        = claimed.activity_.id_,
      .attempt_id_         = claimed.attempt_.id_,
      .worker_id_          = claimed.attempt_.worker_id_,
      .lease_generation_   = claimed.activity_.lease_generation_,
      .error_class_        = "unavailable",
      .error_message_      = "the mail relay refused the connection",
      .error_json_         = R"json({"code":"unavailable","retryable":true})json",
      .timer_id_           = evidence_uuid(0x81),
      .retry_at_           = evidence_time(300),
      .event_id_           = evidence_uuid(0x80),
      .correlation_id_     = claimed.activity_.run_id_,
      .event_payload_json_ = R"json({"schema_version":1,"error":{"code":"unavailable"}})json",
      .failed_at_          = evidence_time(200),
      .unresolved_         = false,
  });
  INFO((failed.has_value() ? std::string_view{} : failed.error().message()));
  REQUIRE(failed.has_value());
  CHECK(failed->status_ == st::activity_status::waiting_retry);
}
