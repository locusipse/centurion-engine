// Verifies workflow definitions, runs, history, commands, and recovery queries.
// The suite covers immutable versioned definitions, admission, event sequencing, command idempotency, ownership fences,
// terminal outcomes, cancellation, leases, and replay reconstruction.
// Moved from Centurion tests/store (b98cb4aa). Centurion's migration-history and built-in
// cases do not apply to the engine's consolidated schema; see the request-identity and
// reconcile_builtin cases instead.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.store;
import centurion.engine.crypto;
import std;

#include "store_testing.hpp"

namespace {

constexpr auto test_time(std::int64_t offset = 0) -> centurion::engine::store::timestamp {
  return centurion::engine::store::timestamp(std::chrono::milliseconds(1'750'000'000'000 + offset));
}

auto open_database(const std::filesystem::path& path, bool create = true) -> centurion::engine::store::database {
  auto connection = centurion::engine::store::database::open(centurion::engine::store::options{.path_ = path, .create_ = create});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto migrate_database(centurion::engine::store::database& connection) -> void {
  auto applied = centurion::engine::store::migrate(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto sample_definition(std::string id = "01980000-0000-7000-8000-000000000001", std::uint64_t version = 1)
    -> centurion::engine::store::workflow_definition {
  return centurion::engine::store::workflow_definition{
      .id_                    = std::move(id),
      .name_                  = "coding-loop",
      .version_               = version,
      .source_                = "return workflow.complete({ ok = true })\n",
      .source_sha256_         = std::string(64, 'a'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = R"json({"activities":["fake"]})json",
      .default_policy_json_   = R"json({"auto_resume":true})json",
      .origin_                = centurion::engine::store::workflow_origin::file,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = test_time(),
  };
}

auto sample_run(std::string id = "01980000-0000-7000-8000-000000000010") -> centurion::engine::store::new_workflow_run {
  return centurion::engine::store::new_workflow_run{
      .id_                    = std::move(id),
      .definition_id_         = "01980000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = R"json({"goal":"prove durability"})json",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = "01980000-0000-7000-8000-000000000011",
      .correlation_id_        = "01980000-0000-7000-8000-000000000012",
      .started_payload_json_  = R"json({"schema_version":1})json",
      .created_at_            = test_time(1),
  };
}

auto admission_snapshots(std::uint64_t input_bytes = 1'048'576U, std::uint64_t result_bytes = 1'048'576U,
                         std::uint64_t evidence_bytes = 1'048'576U, std::uint64_t activity_concurrency = 4U,
                         std::uint64_t attempt_ceiling = 16U, std::uint64_t run_deadline_ms = 1'800'000U,
                         std::uint64_t startup_timeout_ms = 30'000U, std::uint64_t idle_grace_ms = 60'000U,
                         std::uint64_t graceful_shutdown_ms = 30'000U, std::uint64_t force_stop_grace_ms = 5'000U)
    -> std::pair<std::string, std::string> {
  const auto canonical =
      std::format("startup_timeout={};idle_grace={};graceful_shutdown={};force_stop_grace={};input_bytes={};result_bytes={};"
                  "evidence_bytes={};activity_concurrency={};attempt_ceiling={};run_deadline={};token_limit=none;",
                  startup_timeout_ms, idle_grace_ms, graceful_shutdown_ms, force_stop_grace_ms, input_bytes, result_bytes,
                  evidence_bytes, activity_concurrency, attempt_ceiling, run_deadline_ms);
  return {
      std::format(
          R"json({{"fingerprint":"{}","force_stop_grace_ms":{},"graceful_shutdown_ms":{},"idle_grace_ms":{},"provenance":{{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"}},"startup_timeout_ms":{},"version":1}})json",
          centurion::engine::crypto::sha256_hex(canonical), force_stop_grace_ms, graceful_shutdown_ms, idle_grace_ms,
          startup_timeout_ms),
      std::format(
          R"json({{"activity_concurrency":{},"attempt_ceiling":{},"evidence_bytes":{},"input_bytes":{},"result_bytes":{},"run_deadline_ms":{}}})json",
          activity_concurrency, attempt_ceiling, evidence_bytes, input_bytes, result_bytes, run_deadline_ms),
  };
}

auto transition_to(centurion::engine::store::run_status expected_status, std::uint64_t expected_sequence,
                   centurion::engine::store::run_status target_status, std::string event_id, std::string event_type,
                   std::int64_t time_offset) -> centurion::engine::store::run_transition {
  return centurion::engine::store::run_transition{
      .run_id_             = "01980000-0000-7000-8000-000000000010",
      .expected_status_    = expected_status,
      .expected_sequence_  = expected_sequence,
      .target_status_      = target_status,
      .result_json_        = target_status == centurion::engine::store::run_status::completed
                                 ? std::optional<std::string>(R"json({"ok":true})json")
                                 : std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = std::move(event_id),
      .event_type_         = std::move(event_type),
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = "01980000-0000-7000-8000-000000000012",
      .payload_json_       = R"json({"schema_version":1})json",
      .created_at_         = test_time(time_offset),
  };
}

} // namespace

TEST_CASE("workflow definitions are immutable and uniquely versioned", "[store][workflow]") {
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("workflow-definition");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);

  auto definition = sample_definition();
  REQUIRE(repository.insert_definition(definition).has_value());

  auto loaded = repository.definition(definition.id_);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->has_value());
  CHECK((**loaded).source_ == definition.source_);
  CHECK((**loaded).origin_ == centurion::engine::store::workflow_origin::file);

  auto duplicate = sample_definition("01980000-0000-7000-8000-000000000002");
  auto rejected  = repository.insert_definition(duplicate);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::already_exists);

  auto invalid_id = sample_definition("not-a-uuidv7", 2);
  auto bad_id     = repository.insert_definition(invalid_id);
  REQUIRE_FALSE(bad_id.has_value());
  CHECK(bad_id.error().code() == error_code::invalid_data);

  auto invalid_hash           = sample_definition("01980000-0000-7000-8000-000000000003", 2);
  invalid_hash.source_sha256_ = "not-a-sha256";
  auto invalid                = repository.insert_definition(invalid_hash);
  REQUIRE_FALSE(invalid.has_value());
  CHECK(invalid.error().code() == error_code::invalid_data);
}

TEST_CASE("workflow definition summary pages are bounded ordered and cursor stable",
          "[store][workflow][query][pagination][bounds]") {
  centurion::engine::store::testing::memory_database workspace("workflow-definition-page");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);

  auto empty = repository.definitions_page(std::nullopt, 2U);
  REQUIRE(empty.has_value());
  CHECK(empty->empty());

  auto zeta       = sample_definition("01980000-0000-7000-8000-000000000003", 1U);
  zeta.name_      = "zeta";
  auto alpha_two  = sample_definition("01980000-0000-7000-8000-000000000002", 2U);
  alpha_two.name_ = "alpha";
  auto alpha_one  = sample_definition("01980000-0000-7000-8000-000000000001", 1U);
  alpha_one.name_ = "alpha";
  REQUIRE(repository.insert_definition(zeta).has_value());
  REQUIRE(repository.insert_definition(alpha_two).has_value());
  REQUIRE(repository.insert_definition(alpha_one).has_value());

  auto first = repository.definitions_page(std::nullopt, 2U);
  REQUIRE(first.has_value());
  REQUIRE(first->size() == 2U);
  CHECK((*first)[0].id_ == alpha_one.id_);
  CHECK((*first)[1].id_ == alpha_two.id_);
  CHECK((*first)[0].source_sha256_ == alpha_one.source_sha256_);
  CHECK((*first)[0].origin_ == alpha_one.origin_);

  auto second = repository.definitions_page((*first)[1].id_, 2U);
  REQUIRE(second.has_value());
  REQUIRE(second->size() == 1U);
  CHECK(second->front().id_ == zeta.id_);
  auto exhausted = repository.definitions_page(second->front().id_, 2U);
  REQUIRE(exhausted.has_value());
  CHECK(exhausted->empty());

  auto missing = repository.definitions_page("01980000-0000-7000-8000-000000000099", 2U);
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == centurion::engine::store::error_code::invalid_data);
  CHECK(repository.definitions_page(std::nullopt, 0U).error().code() == centurion::engine::store::error_code::invalid_data);
  CHECK(repository.definitions_page(std::nullopt, 102U).error().code() == centurion::engine::store::error_code::invalid_data);
}

TEST_CASE("a request key is bound to its operation and digest", "[store][workflow][request]") {
  centurion::engine::store::testing::memory_database workspace("ledger-operation-conflict");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());

  const auto identity = centurion::engine::store::request_identity{
      .scope_            = "centurion:test:principal",
      .key_              = "01980000-0000-7000-8000-000000000099",
      .operation_digest_ = std::string(64, 'a'),
  };
  auto created = repository.create_run(sample_run(), identity);
  REQUIRE(created.has_value());

  auto conflicting_identity              = identity;
  conflicting_identity.operation_digest_ = std::string(64, 'f');
  auto conflict                          = repository.create_run(sample_run(), conflicting_identity);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::engine::store::error_code::conflict);

  auto replayed = repository.create_run(sample_run(), identity);
  REQUIRE(replayed.has_value());
  CHECK(replayed->id_ == created->id_);
  auto events = repository.events(created->id_);
  REQUIRE(events.has_value());
  CHECK(events->size() == 1U);
}

TEST_CASE("a request key is isolated by its scope", "[store][workflow][request][scope]") {
  centurion::engine::store::testing::memory_database workspace("ledger-principal-isolation");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());

  auto identity = centurion::engine::store::request_identity{
      .scope_            = "centurion:test:alice",
      .key_              = "01980000-0000-7000-8000-000000000097",
      .operation_digest_ = std::string(64, 'c'),
  };
  auto alice_request      = sample_run("01980000-0000-7000-8000-000000000020");
  alice_request.event_id_ = "01980000-0000-7000-8000-000000000021";
  auto alice              = repository.create_run(alice_request, identity);
  REQUIRE(alice.has_value());

  identity.scope_             = "centurion:test:bob";
  auto bob_request            = sample_run("01980000-0000-7000-8000-000000000022");
  bob_request.event_id_       = "01980000-0000-7000-8000-000000000023";
  bob_request.correlation_id_ = bob_request.id_;
  auto bob                    = repository.create_run(bob_request, identity);
  REQUIRE(bob.has_value());
  CHECK(alice->id_ != bob->id_);

  auto alice_events = repository.events(alice->id_);
  auto bob_events   = repository.events(bob->id_);
  REQUIRE(alice_events.has_value());
  REQUIRE(bob_events.has_value());
  CHECK(alice_events->size() == 1U);
  CHECK(bob_events->size() == 1U);
}

TEST_CASE("run creation rolls back the request row and the domain change together", "[store][workflow][request][transaction]") {
  centurion::engine::store::testing::memory_database workspace("ledger-atomic-rollback");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());

  const auto identity = centurion::engine::store::request_identity{
      .scope_            = "centurion:test:rollback",
      .key_              = "01980000-0000-7000-8000-000000000098",
      .operation_digest_ = std::string(64, 'b'),
  };
  auto request = sample_run(identity.key_);
  auto failed  = repository.create_run(
      request, identity,
      [](const centurion::engine::store::workflow_definition&) -> std::expected<std::string, centurion::engine::store::error> {
        return std::unexpected(
            centurion::engine::store::error(centurion::engine::store::error_code::invalid_data, "injected payload failure"));
      });
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == centurion::engine::store::error_code::invalid_data);
  auto absent = repository.run(request.id_);
  REQUIRE(absent.has_value());
  CHECK_FALSE(absent->has_value());

  auto retried = repository.create_run(
      request, identity,
      [](const centurion::engine::store::workflow_definition&) -> std::expected<std::string, centurion::engine::store::error> {
        return R"json({"schema_version":1})json";
      });
  REQUIRE(retried.has_value());
  CHECK(retried->id_ == request.id_);
  auto events = repository.events(request.id_);
  REQUIRE(events.has_value());
  CHECK(events->size() == 1U);
}

TEST_CASE("run creation and event history survive database reopen", "[store][workflow][recovery]") {
  centurion::engine::store::testing::file_database workspace("workflow-reopen");
  const auto                                       database_path = workspace.database_path();

  {
    auto connection = open_database(database_path);
    migrate_database(connection);
    centurion::engine::store::workflow_repository repository(connection);
    REQUIRE(repository.insert_definition(sample_definition()).has_value());

    auto created = repository.create_run(sample_run());
    INFO((created.has_value() ? std::string_view{} : created.error().message()));
    REQUIRE(created.has_value());
    CHECK(created->status_ == centurion::engine::store::run_status::pending);
    CHECK(created->root_run_id_ == created->id_);
    CHECK(created->last_event_sequence_ == 1U);
  }

  auto                                          reopened = open_database(database_path, false);
  centurion::engine::store::workflow_repository repository(reopened);
  auto                                          run = repository.run("01980000-0000-7000-8000-000000000010");
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::engine::store::run_status::pending);
  CHECK((**run).input_json_ == R"json({"goal":"prove durability"})json");

  auto events = repository.events((**run).id_);
  REQUIRE(events.has_value());
  REQUIRE(events->size() == 1U);
  CHECK(events->front().sequence_ == 1U);
  CHECK(events->front().event_type_ == "workflow.started");
}

TEST_CASE("child and continuation runs inherit their durable root", "[store][workflow][lineage]") {
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("workflow-lineage");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  auto root = repository.create_run(sample_run());
  REQUIRE(root.has_value());

  auto child                = sample_run("01980000-0000-7000-8000-000000000100");
  child.parent_run_id_      = root->id_;
  child.parent_command_key_ = "child-one";
  child.event_id_           = "01980000-0000-7000-8000-000000000101";
  child.correlation_id_     = "01980000-0000-7000-8000-000000000102";
  auto created_child        = repository.create_run(child);
  INFO((created_child.has_value() ? std::string_view{} : created_child.error().message()));
  REQUIRE(created_child.has_value());
  CHECK(created_child->root_run_id_ == root->id_);
  CHECK(created_child->policy_snapshot_json_ == root->policy_snapshot_json_);
  CHECK(created_child->budget_snapshot_json_ == root->budget_snapshot_json_);

  auto continuation                   = sample_run("01980000-0000-7000-8000-000000000110");
  continuation.continued_from_run_id_ = root->id_;
  continuation.history_generation_    = 1;
  continuation.event_id_              = "01980000-0000-7000-8000-000000000111";
  continuation.correlation_id_        = "01980000-0000-7000-8000-000000000112";
  auto created_continuation           = repository.create_run(continuation);
  REQUIRE(created_continuation.has_value());
  CHECK(created_continuation->root_run_id_ == root->id_);
  CHECK(created_continuation->policy_snapshot_json_ == root->policy_snapshot_json_);
  CHECK(created_continuation->budget_snapshot_json_ == root->budget_snapshot_json_);

  auto forged_child                  = sample_run("01980000-0000-7000-8000-000000000130");
  forged_child.parent_run_id_        = root->id_;
  forged_child.parent_command_key_   = "child-forged";
  forged_child.policy_snapshot_json_ = "forged-policy";
  forged_child.budget_snapshot_json_ = "forged-budget";
  forged_child.event_id_             = "01980000-0000-7000-8000-000000000131";
  forged_child.correlation_id_       = "01980000-0000-7000-8000-000000000132";
  auto rejected_child                = repository.create_run(forged_child);
  REQUIRE_FALSE(rejected_child.has_value());
  CHECK(rejected_child.error().code() == error_code::invalid_data);

  auto forged_continuation                   = sample_run("01980000-0000-7000-8000-000000000140");
  forged_continuation.continued_from_run_id_ = root->id_;
  forged_continuation.history_generation_    = 1;
  forged_continuation.policy_snapshot_json_  = "forged-policy";
  forged_continuation.budget_snapshot_json_  = "forged-budget";
  forged_continuation.event_id_              = "01980000-0000-7000-8000-000000000141";
  forged_continuation.correlation_id_        = "01980000-0000-7000-8000-000000000142";
  auto rejected_continuation                 = repository.create_run(forged_continuation);
  REQUIRE_FALSE(rejected_continuation.has_value());
  CHECK(rejected_continuation.error().code() == error_code::invalid_data);

  auto invalid_continuation                   = sample_run("01980000-0000-7000-8000-000000000120");
  invalid_continuation.continued_from_run_id_ = root->id_;
  invalid_continuation.event_id_              = "01980000-0000-7000-8000-000000000121";
  invalid_continuation.correlation_id_        = "01980000-0000-7000-8000-000000000122";
  auto rejected                               = repository.create_run(invalid_continuation);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::invalid_data);
}

TEST_CASE("run admission rejects correctly fingerprinted policy values beyond resolver ceilings", "[store][workflow][budget]") {
  using centurion::engine::store::error_code;

  const std::array requests{
      admission_snapshots(1'073'741'825U),
      admission_snapshots(1'048'576U, 1'048'576U, 1'048'576U, 65'537U),
      admission_snapshots(1'048'576U, 1'048'576U, 1'048'576U, 4U, 1'048'577U), // ADR-0015: attempts reach 2^20
      admission_snapshots(1'048'576U, 1'048'576U, 1'048'576U, 4U, 16U, 86'400'001U),
      admission_snapshots(1'048'576U, 1'048'576U, 1'048'576U, 4U, 16U, 1'800'000U, 86'400'001U),
  };
  for (std::size_t index = 0; index < requests.size(); ++index) {
    centurion::engine::store::testing::memory_database workspace(std::format("workflow-admission-ceiling-{}", index));
    auto                                               connection = open_database(workspace.database_path());
    migrate_database(connection);
    centurion::engine::store::workflow_repository repository(connection);
    REQUIRE(repository.insert_definition(sample_definition()).has_value());
    auto request                  = sample_run(std::format("01980000-0000-7000-8000-{:012x}", 0x900U + index));
    request.policy_snapshot_json_ = requests[index].first;
    request.budget_snapshot_json_ = requests[index].second;
    request.event_id_             = std::format("01980000-0000-7000-8000-{:012x}", 0xa00U + index);
    request.correlation_id_       = std::format("01980000-0000-7000-8000-{:012x}", 0xb00U + index);
    auto rejected                 = repository.create_run(request);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == error_code::invalid_data);
  }
}

TEST_CASE("run projection and event append commit atomically", "[store][workflow][transaction]") {
  using centurion::engine::store::error_code;

  centurion::engine::store::testing::memory_database workspace("workflow-atomicity");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());

  auto invalid_request                  = sample_run();
  invalid_request.started_payload_json_ = "not-json";
  auto rejected                         = repository.create_run(invalid_request);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::invalid_data);

  auto absent = repository.run(invalid_request.id_);
  REQUIRE(absent.has_value());
  CHECK_FALSE(absent->has_value());
  auto no_events = repository.events(invalid_request.id_);
  REQUIRE(no_events.has_value());
  CHECK(no_events->empty());
}

TEST_CASE("legal run transitions preserve ordered history", "[store][workflow][state-machine]") {
  using centurion::engine::store::error_code;
  using centurion::engine::store::run_status;

  centurion::engine::store::testing::memory_database workspace("workflow-transitions");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  REQUIRE(repository.create_run(sample_run()).has_value());

  auto runnable = repository.transition_run(
      transition_to(run_status::pending, 1, run_status::runnable, "01980000-0000-7000-8000-000000000020", "workflow.resumed", 2));
  INFO((runnable.has_value() ? std::string_view{} : runnable.error().message()));
  REQUIRE(runnable.has_value());
  CHECK(runnable->last_event_sequence_ == 2U);

  auto running = repository.transition_run(
      transition_to(run_status::runnable, 2, run_status::running, "01980000-0000-7000-8000-000000000021", "workflow.running", 3));
  REQUIRE(running.has_value());
  CHECK(running->started_at_ == test_time(3));

  auto completed = repository.transition_run(transition_to(run_status::running, 3, run_status::completed,
                                                           "01980000-0000-7000-8000-000000000022", "workflow.completed", 4));
  REQUIRE(completed.has_value());
  REQUIRE(completed->result_json_.has_value());
  CHECK(completed->completed_at_ == test_time(4));
  CHECK(completed->last_event_sequence_ == 4U);

  auto illegal = repository.transition_run(transition_to(run_status::completed, 4, run_status::runnable,
                                                         "01980000-0000-7000-8000-000000000023", "workflow.resumed", 5));
  REQUIRE_FALSE(illegal.has_value());
  CHECK(illegal.error().code() == error_code::invalid_state);

  auto tail = repository.events(completed->id_, 2);
  REQUIRE(tail.has_value());
  REQUIRE(tail->size() == 2U);
  CHECK((*tail)[0].sequence_ == 3U);
  CHECK((*tail)[1].sequence_ == 4U);
}

TEST_CASE("startup scan returns only non-terminal workflow runs", "[store][workflow][recovery]") {
  using centurion::engine::store::run_status;

  centurion::engine::store::testing::memory_database workspace("workflow-recovery-scan");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  REQUIRE(repository.create_run(sample_run()).has_value());

  auto pending = repository.non_terminal_runs();
  REQUIRE(pending.has_value());
  REQUIRE(pending->size() == 1U);
  CHECK(pending->front().status_ == run_status::pending);

  REQUIRE(repository
              .transition_run(transition_to(run_status::pending, 1, run_status::runnable, "01980000-0000-7000-8000-000000000040",
                                            "workflow.runnable", 2))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::runnable, 2, run_status::paused, "01980000-0000-7000-8000-000000000041",
                                            "workflow.paused", 3))
              .has_value());
  auto paused = repository.non_terminal_runs();
  REQUIRE(paused.has_value());
  REQUIRE(paused->size() == 1U);
  CHECK(paused->front().status_ == run_status::paused);

  REQUIRE(repository
              .transition_run(transition_to(run_status::paused, 3, run_status::cancelled, "01980000-0000-7000-8000-000000000042",
                                            "workflow.cancelled", 4))
              .has_value());
  auto terminal = repository.non_terminal_runs();
  REQUIRE(terminal.has_value());
  CHECK(terminal->empty());
}

TEST_CASE("resuming a suspended workflow increments its durable recovery count", "[store][workflow][recovery]") {
  using centurion::engine::store::run_status;

  centurion::engine::store::testing::memory_database workspace("workflow-resume-count");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  REQUIRE(repository.create_run(sample_run()).has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::pending, 1, run_status::runnable, "01980000-0000-7000-8000-000000000050",
                                            "workflow.runnable", 2))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::runnable, 2, run_status::running, "01980000-0000-7000-8000-000000000051",
                                            "workflow.running", 3))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::running, 3, run_status::suspended, "01980000-0000-7000-8000-000000000052",
                                            "workflow.suspended", 4))
              .has_value());
  auto resumed = repository.transition_run(transition_to(run_status::suspended, 4, run_status::runnable,
                                                         "01980000-0000-7000-8000-000000000053", "workflow.resumed", 5));
  REQUIRE(resumed.has_value());
  CHECK(resumed->resume_count_ == 1U);
}

TEST_CASE("concurrent stale transitions accept exactly one writer", "[store][workflow][concurrency]") {
  using centurion::engine::store::error_code;
  using centurion::engine::store::run_status;

  centurion::engine::store::testing::file_database workspace("workflow-concurrency");
  const auto                                       database_path = workspace.database_path();
  auto                                             owner         = open_database(database_path);
  migrate_database(owner);
  centurion::engine::store::workflow_repository owner_repository(owner);
  REQUIRE(owner_repository.insert_definition(sample_definition()).has_value());
  REQUIRE(owner_repository.create_run(sample_run()).has_value());

  auto         first_connection  = open_database(database_path, false);
  auto         second_connection = open_database(database_path, false);
  std::barrier gate(3);
  std::optional<std::expected<centurion::engine::store::workflow_run, centurion::engine::store::error>> first_result;
  std::optional<std::expected<centurion::engine::store::workflow_run, centurion::engine::store::error>> second_result;

  std::jthread first([&] {
    centurion::engine::store::workflow_repository repository(first_connection);
    gate.arrive_and_wait();
    first_result = repository.transition_run(transition_to(run_status::pending, 1, run_status::runnable,
                                                           "01980000-0000-7000-8000-000000000030", "workflow.resumed", 2));
  });
  std::jthread second([&] {
    centurion::engine::store::workflow_repository repository(second_connection);
    gate.arrive_and_wait();
    second_result = repository.transition_run(transition_to(run_status::pending, 1, run_status::runnable,
                                                            "01980000-0000-7000-8000-000000000031", "workflow.resumed", 2));
  });
  gate.arrive_and_wait();
  first.join();
  second.join();

  REQUIRE(first_result.has_value());
  REQUIRE(second_result.has_value());
  const auto accepted = static_cast<int>(first_result->has_value()) + static_cast<int>(second_result->has_value());
  CHECK(accepted == 1);
  if (!first_result->has_value()) {
    CHECK(first_result->error().code() == error_code::conflict);
  }
  if (!second_result->has_value()) {
    CHECK(second_result->error().code() == error_code::conflict);
  }

  auto run = owner_repository.run("01980000-0000-7000-8000-000000000010");
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == run_status::runnable);
  CHECK((**run).last_event_sequence_ == 2U);
  auto events = owner_repository.events((**run).id_);
  REQUIRE(events.has_value());
  CHECK(events->size() == 2U);
}

TEST_CASE("a recorded refusal is replayed for the same request", "[store][workflow][request]") {
  centurion::engine::store::testing::memory_database workspace("request-refusal");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());

  auto const identity = centurion::engine::store::request_identity{
      .scope_ = "operator", .key_ = "start-1", .operation_digest_ = std::string(64, 'd')};
  auto refused = repository.create_run(
      sample_run(), identity, {},
      centurion::engine::store::request_failure{.error_code_ = "invalid_argument", .error_message_ = "input is not an object"});
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == centurion::engine::store::error_code::invalid_state);
  CHECK(refused.error().message() == "invalid_argument\ninput is not an object");

  // A retry without the refusal still replays it, and creates nothing.
  auto replayed = repository.create_run(sample_run(), identity);
  REQUIRE_FALSE(replayed.has_value());
  CHECK(replayed.error().message() == "invalid_argument\ninput is not an object");
  CHECK_FALSE(repository.run(sample_run().id_)->has_value());
}

TEST_CASE("a missing definition is a recorded not_found refusal", "[store][workflow][request]") {
  centurion::engine::store::testing::memory_database workspace("request-not-found");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);

  auto const identity = centurion::engine::store::request_identity{
      .scope_ = "operator", .key_ = "start-2", .operation_digest_ = std::string(64, 'e')};
  auto const factory =
      [](const centurion::engine::store::workflow_definition&) -> std::expected<std::string, centurion::engine::store::error> {
    return R"json({"schema_version":1})json";
  };
  auto first = repository.create_run(sample_run(), identity, factory);
  REQUIRE_FALSE(first.has_value());
  CHECK(first.error().message() == "not_found\nworkflow definition does not exist");

  // The refusal stands even once the definition exists: a request key names one outcome.
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  auto again = repository.create_run(sample_run(), identity, factory);
  REQUIRE_FALSE(again.has_value());
  CHECK(again.error().message() == "not_found\nworkflow definition does not exist");
}

TEST_CASE("request identities and bundle admissions are validated before any write", "[store][workflow][request]") {
  using centurion::engine::store::error_code;
  centurion::engine::store::testing::memory_database workspace("request-validation");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());

  auto const valid = centurion::engine::store::request_identity{
      .scope_ = "operator", .key_ = "start-3", .operation_digest_ = std::string(64, 'a')};
  auto empty_scope               = valid;
  empty_scope.scope_             = "";
  auto long_key                  = valid;
  long_key.key_                  = std::string(257, 'k');
  auto upper_digest              = valid;
  upper_digest.operation_digest_ = std::string(64, 'A');
  auto short_digest              = valid;
  short_digest.operation_digest_ = "abc";
  for (auto const& bad : {empty_scope, long_key, upper_digest, short_digest}) {
    auto result = repository.create_run(sample_run(), bad);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code() == error_code::invalid_data);
  }

  auto const bundle      = centurion::engine::store::new_bundle_admission{.bundle_id_ = "b", .principal_ = "operator"};
  auto       no_identity = repository.create_run(sample_run(), std::nullopt, {}, std::nullopt, bundle);
  REQUIRE_FALSE(no_identity.has_value());
  CHECK(no_identity.error().code() == error_code::invalid_data);
  auto other_scope       = bundle;
  other_scope.principal_ = "someone-else";
  auto mismatched        = repository.create_run(sample_run(), valid, {}, std::nullopt, other_scope);
  REQUIRE_FALSE(mismatched.has_value());
  CHECK(mismatched.error().code() == error_code::invalid_data);

  auto refusal_without_identity = repository.create_run(
      sample_run(), std::nullopt, {}, centurion::engine::store::request_failure{.error_code_ = "x", .error_message_ = "y"});
  REQUIRE_FALSE(refusal_without_identity.has_value());
  CHECK(refusal_without_identity.error().code() == error_code::invalid_data);
  CHECK_FALSE(repository.run(sample_run().id_)->has_value());
}

TEST_CASE("run creation composes into a caller's transaction", "[store][workflow][compose]") {
  centurion::engine::store::testing::memory_database workspace("compose");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  std::vector<std::string>                      notified;
  centurion::engine::store::workflow_repository repository(
      connection, [&notified](std::string_view run_id, std::uint64_t) { notified.emplace_back(run_id); });
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  auto* raw = connection.native_handle();

  SECTION("the caller rolls back, and the run goes with it") {
    {
      centurion::engine::store::sqlite::writer_transaction outer(raw);
      REQUIRE(outer.begin("consumer admission").has_value());
      auto created = repository.create_run(sample_run());
      REQUIRE(created.has_value());
      // Destroyed without commit.
    }
    CHECK_FALSE(repository.run(sample_run().id_)->has_value());
    CHECK(notified.empty());
  }
  SECTION("the caller commits, and the run is durable; the caller signals") {
    {
      centurion::engine::store::sqlite::writer_transaction outer(raw);
      REQUIRE(outer.begin("consumer admission").has_value());
      REQUIRE(repository.create_run(sample_run()).has_value());
      CHECK(notified.empty());
      REQUIRE(outer.commit("consumer admission").has_value());
    }
    CHECK(repository.run(sample_run().id_)->has_value());
    CHECK(notified.empty());
  }
  SECTION("on its own, run creation notifies after its commit") {
    REQUIRE(repository.create_run(sample_run()).has_value());
    CHECK(notified == std::vector<std::string>{sample_run().id_});
  }
}

TEST_CASE("a consumer's built-in definition reconciles once and refuses drift", "[store][workflow][builtin]") {
  using centurion::engine::store::builtin_reconciliation;
  centurion::engine::store::testing::memory_database workspace("builtin");
  auto                                               connection = open_database(workspace.database_path());
  migrate_database(connection);
  centurion::engine::store::workflow_repository repository(connection);

  auto builtin    = sample_definition("01980000-0000-7000-8000-0000000000f1");
  builtin.origin_ = centurion::engine::store::workflow_origin::builtin;
  CHECK(repository.reconcile_builtin(builtin).value() == builtin_reconciliation::inserted);
  CHECK(repository.reconcile_builtin(builtin).value() == builtin_reconciliation::unchanged);

  // Only the creation time may differ between the stored and the declared definition.
  auto later        = builtin;
  later.created_at_ = test_time(1'000);
  CHECK(repository.reconcile_builtin(later).value() == builtin_reconciliation::unchanged);

  auto drifted    = builtin;
  drifted.source_ = "return workflow.complete({ ok = false })\n";
  auto refused    = repository.reconcile_builtin(drifted);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == centurion::engine::store::error_code::conflict);
  CHECK(repository.definition(builtin.id_)->value().source_ == builtin.source_);

  // A frozen older version is just another definition to reconcile.
  auto older     = sample_definition("01980000-0000-7000-8000-0000000000f0", 0);
  older.origin_  = centurion::engine::store::workflow_origin::builtin;
  older.version_ = 2;
  CHECK(repository.reconcile_builtin(older).value() == builtin_reconciliation::inserted);
}
