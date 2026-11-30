// Verifies extension contract recording and missing-contract diagnostics produced without dispatch.
// The suite proves that authorized descriptors record idempotent durable contracts, that a persisted contract
// with no live implementation, an incompatible implementation, or an unauthorized implementation is classified
// and counted, and that producing the report claims and dispatches nothing.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.store;
import std;

namespace {

class diagnostic_workspace {
  std::filesystem::path _path;

public:
  diagnostic_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-contract-diagnostics-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~diagnostic_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  diagnostic_workspace(const diagnostic_workspace&)                    = delete;
  auto operator=(const diagnostic_workspace&) -> diagnostic_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto diagnostic_time(std::int64_t offset = 0) -> centurion::engine::store::timestamp {
  return centurion::engine::store::timestamp(std::chrono::milliseconds(1'800'000'000'000 + offset));
}

auto diagnostic_uuid(std::uint64_t value) -> std::string {
  return std::format("019e0000-0000-7000-8000-{:012x}", value);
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

auto descriptor(std::string name, std::string digest = std::string(64, 'a'))
    -> centurion::engine::extension::activity_descriptor {
  return centurion::engine::extension::activity_descriptor{
      .namespace_               = "acme",
      .name_                    = std::move(name),
      .contract_version_        = 2,
      .input_schema_digest_     = std::move(digest),
      .result_schema_digest_    = std::string(64, 'b'),
      .result_nullable_         = false,
      .effect_                  = centurion::engine::store::activity_effect::pure,
      .required_capabilities_   = {"network.outbound"},
      .max_concurrent_attempts_ = 2,
  };
}

class null_handler : public centurion::engine::extension::activity_handler {
public:
  auto execute(centurion::engine::async::task_scope&, centurion::engine::activity::activity_context)
      -> centurion::engine::async::task<centurion::engine::activity::execution_result> override {
    FAIL("a diagnostic must never dispatch an extension handler");
    co_return centurion::engine::activity::execution_result{
        .status_        = centurion::engine::activity::execution_status::failed,
        .result_json_   = std::nullopt,
        .error_class_   = "unreachable",
        .error_message_ = "unreachable",
        .error_json_    = R"json({"code":"internal","retryable":false})json",
        .retry_after_   = std::nullopt,
    };
  }
};

auto register_descriptor(centurion::engine::extension::registry& registry, centurion::engine::async::executor& executor,
                         const centurion::engine::extension::activity_descriptor& value, bool authorize) -> void {
  auto registered = registry.register_extension(value, [] { return std::make_unique<null_handler>(); }, executor);
  INFO((registered.has_value() ? std::string_view{} : registered.error().message()));
  REQUIRE(registered.has_value());
  if (authorize) {
    auto authorized = registry.authorize(value.qualified_name(), value.required_capabilities_);
    INFO((authorized.has_value() ? std::string_view{} : authorized.error().message()));
    REQUIRE(authorized.has_value());
  }
}

auto prepare_running_workflow(centurion::engine::store::workflow_repository& workflows, const std::string& run_id,
                              std::uint64_t event_base, bool insert_definition) -> centurion::engine::store::workflow_run {
  if (insert_definition) {
    REQUIRE(workflows
                .insert_definition(centurion::engine::store::workflow_definition{
                    .id_                    = diagnostic_uuid(1),
                    .name_                  = "contract-diagnostics",
                    .version_               = 1,
                    .source_                = "return activity.run()\n",
                    .source_sha256_         = std::string(64, 'c'),
                    .lua_version_           = "5.5",
                    .engine_version_        = "1",
                    .capabilities_json_     = "{}",
                    .default_policy_json_   = "{}",
                    .origin_                = centurion::engine::store::workflow_origin::builtin,
                    .created_by_session_id_ = std::nullopt,
                    .created_at_            = diagnostic_time(),
                })
                .has_value());
  }
  auto created = workflows.create_run(centurion::engine::store::new_workflow_run{
      .id_                    = run_id,
      .definition_id_         = diagnostic_uuid(1),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = diagnostic_uuid(event_base),
      .correlation_id_        = run_id,
      .started_payload_json_  = "{}",
      .created_at_            = diagnostic_time(1),
  });
  REQUIRE(created.has_value());
  auto runnable = workflows.transition_run(centurion::engine::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::engine::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::engine::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = diagnostic_uuid(event_base + 1),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = diagnostic_time(2),
  });
  REQUIRE(runnable.has_value());
  auto running = workflows.transition_run(centurion::engine::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::engine::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::engine::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = diagnostic_uuid(event_base + 2),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = diagnostic_time(3),
  });
  REQUIRE(running.has_value());
  return std::move(*running);
}

auto pin_activity(centurion::engine::store::activity_repository& activities, const centurion::engine::store::workflow_run& run,
                  std::uint64_t activity_id, const std::string& activity_type, const std::string& contract_id,
                  std::uint64_t event_id) -> centurion::engine::store::activity {
  auto scheduled = activities.schedule(centurion::engine::store::schedule_activity_request{
      .id_                         = diagnostic_uuid(activity_id),
      .run_id_                     = run.id_,
      .command_key_                = std::format("command-{:x}", activity_id),
      .activity_type_              = activity_type,
      .effect_                     = centurion::engine::store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"value":1})json",
      .input_sha256_               = std::string(64, 'd'),
      .retry_policy_json_          = R"json({"max_attempts":1})json",
      .timeout_at_                 = std::nullopt,
      .expected_run_status_        = centurion::engine::store::run_status::running,
      .expected_run_sequence_      = run.last_event_sequence_,
      .event_id_                   = diagnostic_uuid(event_id),
      .correlation_id_             = run.id_,
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = diagnostic_time(4),
      .contract_id_                = contract_id,
  });
  INFO((scheduled.has_value() ? std::string_view{} : scheduled.error().message()));
  REQUIRE(scheduled.has_value());
  return std::move(*scheduled);
}

class identifier_sequence {
  std::uint64_t _next;

public:
  explicit identifier_sequence(std::uint64_t first) : _next(first) {
  }

  auto operator()() -> std::string {
    return diagnostic_uuid(_next++);
  }
};

} // namespace

TEST_CASE("recording authorized contracts is idempotent across host restarts", "[extension][contract][SCN-2656]") {
  diagnostic_workspace                          workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::activity_repository activities(connection);
  centurion::engine::async::manual_executor     executor;
  centurion::engine::extension::registry        registry;
  register_descriptor(registry, executor, descriptor("ship"), true);
  register_descriptor(registry, executor, descriptor("bill"), false);

  identifier_sequence first_ids(0x10);
  auto                first = centurion::engine::extension::record_contracts(registry, activities, first_ids, diagnostic_time());
  INFO((first.has_value() ? std::string_view{} : first.error().message()));
  REQUIRE(first.has_value());
  // Only the authorized descriptor is admissible, so only its contract is recorded.
  CHECK(first->size() == 1U);

  identifier_sequence second_ids(0x40);
  auto second = centurion::engine::extension::record_contracts(registry, activities, second_ids, diagnostic_time(900));
  REQUIRE(second.has_value());
  CHECK(*second == *first);

  auto recorded = activities.find_contract(first->front());
  REQUIRE(recorded.has_value());
  REQUIRE(recorded->has_value());
  CHECK((**recorded).identity_ == centurion::engine::extension::contract_identity(descriptor("ship")));
  CHECK((**recorded).identity_.qualified_name_ == "acme.ship@2");
  CHECK((**recorded).identity_.required_capabilities_json_ == R"json(["network.outbound"])json");
}

TEST_CASE("missing contracts are classified and counted without dispatching anything", "[extension][contract][SCN-2657]") {
  diagnostic_workspace                          workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  centurion::engine::async::manual_executor     executor;

  // Three persisted contracts, admitted by an earlier host.
  identifier_sequence                    ids(0x10);
  centurion::engine::extension::registry admitting;
  register_descriptor(admitting, executor, descriptor("ship"), true);
  register_descriptor(admitting, executor, descriptor("bill", std::string(64, 'e')), true);
  register_descriptor(admitting, executor, descriptor("audit"), true);
  auto admitted = centurion::engine::extension::record_contracts(admitting, activities, ids, diagnostic_time());
  REQUIRE(admitted.has_value());
  REQUIRE(admitted->size() == 3U);

  auto ship_contract = activities.record_contract(centurion::engine::store::record_activity_contract_request{
      .id_          = diagnostic_uuid(0x90),
      .identity_    = centurion::engine::extension::contract_identity(descriptor("ship")),
      .recorded_at_ = diagnostic_time()});
  REQUIRE(ship_contract.has_value());
  auto bill_contract = activities.record_contract(centurion::engine::store::record_activity_contract_request{
      .id_          = diagnostic_uuid(0x91),
      .identity_    = centurion::engine::extension::contract_identity(descriptor("bill", std::string(64, 'e'))),
      .recorded_at_ = diagnostic_time()});
  REQUIRE(bill_contract.has_value());
  auto audit_contract = activities.record_contract(centurion::engine::store::record_activity_contract_request{
      .id_          = diagnostic_uuid(0x92),
      .identity_    = centurion::engine::extension::contract_identity(descriptor("audit")),
      .recorded_at_ = diagnostic_time()});
  REQUIRE(audit_contract.has_value());

  auto ship_run     = prepare_running_workflow(workflows, diagnostic_uuid(0x20), 0x30, true);
  auto bill_run     = prepare_running_workflow(workflows, diagnostic_uuid(0x21), 0x34, false);
  auto audit_run    = prepare_running_workflow(workflows, diagnostic_uuid(0x22), 0x38, false);
  auto pinned_ship  = pin_activity(activities, ship_run, 0x50, "acme.ship@2", ship_contract->id_, 0x60);
  auto pinned_bill  = pin_activity(activities, bill_run, 0x51, "acme.bill@2", bill_contract->id_, 0x61);
  auto pinned_audit = pin_activity(activities, audit_run, 0x52, "acme.audit@2", audit_contract->id_, 0x62);

  // The current host implements ship exactly, redefined bill, and registered audit without authorizing it.
  centurion::engine::extension::registry current;
  register_descriptor(current, executor, descriptor("ship"), true);
  register_descriptor(current, executor, descriptor("bill"), true);
  register_descriptor(current, executor, descriptor("audit"), false);
  identifier_sequence current_ids(0xa0);
  auto resolvable = centurion::engine::extension::record_contracts(current, activities, current_ids, diagnostic_time(10));
  REQUIRE(resolvable.has_value());

  auto findings = centurion::engine::extension::missing_contracts(current, activities, *resolvable);
  INFO((findings.has_value() ? std::string_view{} : findings.error().message()));
  REQUIRE(findings.has_value());
  REQUIRE(findings->size() == 2U);

  const auto& audit_finding = findings->at(0);
  CHECK(audit_finding.qualified_name_ == "acme.audit@2");
  CHECK(audit_finding.availability_ == centurion::engine::extension::contract_availability::unauthorized);
  CHECK(audit_finding.blocked_activities_ == 1U);
  CHECK(audit_finding.blocked_runs_ == 1U);

  const auto& bill_finding = findings->at(1);
  CHECK(bill_finding.qualified_name_ == "acme.bill@2");
  CHECK(bill_finding.availability_ == centurion::engine::extension::contract_availability::incompatible);
  CHECK(bill_finding.blocked_activities_ == 1U);

  // Producing the report leaves every pinned activity exactly as it was.
  for (const auto& pinned : {pinned_ship, pinned_bill, pinned_audit}) {
    auto current_row = activities.find(pinned.id_);
    REQUIRE(current_row.has_value());
    REQUIRE(current_row->has_value());
    CHECK((**current_row).status_ == centurion::engine::store::activity_status::pending);
    CHECK((**current_row).attempt_count_ == 0U);
    auto attempts = activities.attempts(pinned.id_);
    REQUIRE(attempts.has_value());
    CHECK(attempts->empty());
  }
}

TEST_CASE("a persisted contract with no registration at all is reported as unregistered", "[extension][contract][SCN-2657]") {
  diagnostic_workspace                          workspace;
  auto                                          connection = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository workflows(connection);
  centurion::engine::store::activity_repository activities(connection);
  centurion::engine::async::manual_executor     executor;

  auto retired = activities.record_contract(centurion::engine::store::record_activity_contract_request{
      .id_          = diagnostic_uuid(0x90),
      .identity_    = centurion::engine::extension::contract_identity(descriptor("retired")),
      .recorded_at_ = diagnostic_time()});
  REQUIRE(retired.has_value());
  auto run = prepare_running_workflow(workflows, diagnostic_uuid(0x20), 0x30, true);
  pin_activity(activities, run, 0x50, "acme.retired@2", retired->id_, 0x60);

  centurion::engine::extension::registry empty;
  auto                                   findings = centurion::engine::extension::missing_contracts(empty, activities, {});
  REQUIRE(findings.has_value());
  REQUIRE(findings->size() == 1U);
  CHECK(findings->front().availability_ == centurion::engine::extension::contract_availability::unregistered);
  CHECK(findings->front().contract_id_ == retired->id_);
  CHECK(findings->front().detail_.contains("acme.retired@2"));
}
