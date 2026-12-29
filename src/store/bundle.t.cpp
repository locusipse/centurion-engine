// Verifies immutable host-installed workflow bundles and non-console run admission (migration 0026).
// The suite covers idempotent installation on the whole frozen tuple, refusal of a redefinition, row immutability,
// the ledger-principal and bidirectional console-link fences on an admission, authorized enumeration, and a populated
// migration up/down/up roundtrip together with the downgrade refusal.
// Moved from Centurion tests/store (b98cb4aa), without the migration-history cases and the
// console fences, which run owners replace (see the run-owner cases).
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.store;
import std;

#include "store_testing.hpp"

namespace {

constexpr auto bundle_time(std::int64_t offset = 0) -> centurion::engine::store::timestamp {
  return centurion::engine::store::timestamp(std::chrono::milliseconds(1'792'000'000'000 + offset));
}

auto bundle_uuid(std::uint64_t value) -> std::string {
  return std::format("019f0000-0000-7000-8000-{:012x}", value);
}

auto open_database(const std::filesystem::path& path) -> centurion::engine::store::database {
  auto connection = centurion::engine::store::database::open(centurion::engine::store::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto load_migrations() -> centurion::engine::store::migrator {
  auto migrations = centurion::engine::store::engine_migrations();
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  return std::move(*migrations);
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

/** Run one raw statement and report the trigger message it aborted with, if any. */
auto raw_failure(const std::filesystem::path& path, std::string_view sql) -> std::string {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "PRAGMA foreign_keys = ON", nullptr, nullptr, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code     = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  const auto reported = message == nullptr ? std::string{} : std::string(message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  CHECK(code != SQLITE_OK);
  return reported;
}

/** Run one raw statement that must succeed, so a later refusal cannot be an artifact of invalid setup. */
auto raw_ok(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "PRAGMA foreign_keys = ON", nullptr, nullptr, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code     = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  const auto reported = message == nullptr ? std::string{} : std::string(message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  INFO(reported);
  REQUIRE(code == SQLITE_OK);
}

auto reindex_definition(std::string id = bundle_uuid(0x01), std::string source = "return function() end")
    -> centurion::engine::store::workflow_definition {
  return centurion::engine::store::workflow_definition{
      .id_                    = std::move(id),
      .name_                  = "acme.reindex",
      .version_               = 1,
      .source_                = std::move(source),
      .source_sha256_         = std::string(64, 'a'),
      .lua_version_           = "lua-5.5",
      .engine_version_        = "centurion-1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = centurion::engine::store::workflow_origin::file,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = bundle_time(),
  };
}

constexpr std::string_view minimal_contract = R"json({"schema_version":1,"required":{},"additional_properties":true})json";

auto reindex_identity(std::vector<std::string> principals = {"centurion:host:a"})
    -> centurion::engine::store::workflow_bundle_identity {
  return centurion::engine::store::workflow_bundle_identity{
      .name_                  = "acme.reindex",
      .version_               = 1,
      .input_contract_json_   = std::string(minimal_contract),
      .input_contract_sha256_ = std::string(64, 'c'),
      .authorized_principals_ = std::move(principals),
      .manifest_json_         = "{}",
  };
}

auto install_request(std::string id, centurion::engine::store::workflow_bundle_identity identity,
                     centurion::engine::store::workflow_definition definition)
    -> centurion::engine::store::install_workflow_bundle_request {
  return centurion::engine::store::install_workflow_bundle_request{.id_           = std::move(id),
                                                                   .identity_     = std::move(identity),
                                                                   .definition_   = std::move(definition),
                                                                   .installed_at_ = bundle_time()};
}

} // namespace

TEST_CASE("a bundle without its manifest is not installed", "[store][bundle]") {
  centurion::engine::store::testing::memory_database workspace("install-bare");
  auto                                               connection = open_database(workspace.database_path());
  auto                                               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::engine::store::bundle_repository bundles(connection);

  auto identity = reindex_identity();
  identity.manifest_json_.clear();
  auto refused = bundles.install(install_request(bundle_uuid(0x10), identity, reindex_definition()));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == centurion::engine::store::error_code::invalid_data);
  CHECK(refused.error().message() == "a workflow bundle requires its manifest");
  auto found = bundles.find("acme.reindex", 1);
  REQUIRE(found.has_value());
  CHECK_FALSE(found->has_value());
}

TEST_CASE("installing an unchanged bundle is idempotent and a changed one is refused", "[store][bundle]") {
  centurion::engine::store::testing::memory_database workspace("install");
  auto                                               connection = open_database(workspace.database_path());
  auto                                               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::engine::store::bundle_repository bundles(connection);

  auto first = bundles.install(install_request(bundle_uuid(0x10), reindex_identity(), reindex_definition()));
  INFO((first.has_value() ? std::string_view{} : first.error().message()));
  REQUIRE(first.has_value());
  CHECK_FALSE(first->reinstalled_);
  CHECK(first->bundle_.qualified_name_ == "acme.reindex@1");
  CHECK(first->bundle_.definition_id_ == bundle_uuid(0x01));

  // A host restart mints a fresh definition identifier for unchanged source, so
  // identity must be decided by content: the reinstall recovers the original row
  // rather than colliding or minting a second definition.
  auto again = bundles.install(install_request(bundle_uuid(0x11), reindex_identity(), reindex_definition(bundle_uuid(0x02))));
  INFO((again.has_value() ? std::string_view{} : again.error().message()));
  REQUIRE(again.has_value());
  CHECK(again->reinstalled_);
  CHECK(again->bundle_.id_ == first->bundle_.id_);
  CHECK(again->bundle_.definition_id_ == first->bundle_.definition_id_);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundles") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_definitions") == 1);

  // A changed authorization set under an installed name and version is a
  // redefinition of an admission contract, which is exactly what immutability
  // forbids. Selection must stay unambiguous, so this is a conflict rather than
  // a second row.
  auto widened = bundles.install(
      install_request(bundle_uuid(0x12), reindex_identity({"centurion:host:a", "centurion:host:b"}), reindex_definition()));
  REQUIRE_FALSE(widened.has_value());
  CHECK(widened.error().code() == centurion::engine::store::error_code::conflict);

  // So is a changed implementation behind the same name and version.
  auto reimplemented = bundles.install(install_request(bundle_uuid(0x13), reindex_identity(),
                                                       reindex_definition(bundle_uuid(0x03), "return function() return 1 end")));
  REQUIRE_FALSE(reimplemented.has_value());
  CHECK(reimplemented.error().code() == centurion::engine::store::error_code::conflict);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundles") == 1);
}

TEST_CASE("an installed bundle row cannot be rewritten or removed", "[store][bundle]") {
  centurion::engine::store::testing::memory_database workspace("immutable");
  auto                                               connection = open_database(workspace.database_path());
  auto                                               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::engine::store::bundle_repository bundles(connection);
  REQUIRE(bundles.install(install_request(bundle_uuid(0x20), reindex_identity(), reindex_definition())).has_value());
  REQUIRE(connection.close().has_value());

  CHECK(raw_failure(workspace.database_path(),
                    R"sql(update workflow_bundles set authorized_principals_json = '["centurion:host:b"]')sql") ==
        "workflow bundles are immutable");
  CHECK(raw_failure(workspace.database_path(), "delete from workflow_bundles") == "workflow bundles are immutable");
}

TEST_CASE("authorized enumeration excludes a bundle the principal cannot start", "[store][bundle]") {
  centurion::engine::store::testing::memory_database workspace("enumerate");
  auto                                               connection = open_database(workspace.database_path());
  auto                                               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::engine::store::bundle_repository bundles(connection);

  REQUIRE(bundles.install(install_request(bundle_uuid(0x30), reindex_identity({"centurion:host:a"}), reindex_definition()))
              .has_value());
  auto other_identity      = reindex_identity({"centurion:host:b"});
  other_identity.name_     = "acme.report";
  auto other_definition    = reindex_definition(bundle_uuid(0x04));
  other_definition.name_   = "acme.report";
  other_definition.source_ = "return function() return 2 end";
  REQUIRE(bundles.install(install_request(bundle_uuid(0x31), other_identity, other_definition)).has_value());

  auto visible = bundles.authorized_bundles("centurion:host:a", std::nullopt, 10);
  INFO((visible.has_value() ? std::string_view{} : visible.error().message()));
  REQUIRE(visible.has_value());
  REQUIRE(visible->size() == 1);
  CHECK(visible->front().bundle_.identity_.name_ == "acme.reindex");

  auto stranger = bundles.authorized_bundles("centurion:host:z", std::nullopt, 10);
  REQUIRE(stranger.has_value());
  CHECK(stranger->empty());

  // An empty authorization set is not a wildcard: a bundle nobody is authorized
  // for is inert rather than open.
  auto open_identity      = reindex_identity({});
  open_identity.name_     = "acme.inert";
  auto open_definition    = reindex_definition(bundle_uuid(0x05));
  open_definition.name_   = "acme.inert";
  open_definition.source_ = "return function() return 3 end";
  REQUIRE(bundles.install(install_request(bundle_uuid(0x32), open_identity, open_definition)).has_value());
  auto still_hidden = bundles.authorized_bundles("centurion:host:z", std::nullopt, 10);
  REQUIRE(still_hidden.has_value());
  CHECK(still_hidden->empty());
}

namespace {

// Builds a plain (non-bundle) run row, so the fence under test is the only thing that can refuse an admission.
auto plain_run(std::string id, std::string definition_id, std::string event_id, std::int64_t offset)
    -> centurion::engine::store::new_workflow_run {
  auto correlation = id;
  return centurion::engine::store::new_workflow_run{.id_                    = std::move(id),
                                                    .definition_id_         = std::move(definition_id),
                                                    .parent_run_id_         = std::nullopt,
                                                    .root_run_id_           = std::nullopt,
                                                    .continued_from_run_id_ = std::nullopt,
                                                    .history_generation_    = 0,
                                                    .parent_command_key_    = std::nullopt,
                                                    .input_json_            = "{}",
                                                    .policy_snapshot_json_  = "{}",
                                                    .budget_snapshot_json_  = "{}",
                                                    .auto_resume_           = true,
                                                    .event_id_              = std::move(event_id),
                                                    .correlation_id_        = std::move(correlation),
                                                    .started_payload_json_  = "{}",
                                                    .created_at_            = bundle_time(offset)};
}

auto ledger_identity(std::string principal, std::string request_id, char digest) -> centurion::engine::store::request_identity {
  return centurion::engine::store::request_identity{
      .scope_ = std::move(principal), .key_ = std::move(request_id), .operation_digest_ = std::string(64, digest)};
}

// The raw admission insert the fence case attempts, parameterized only by what the case is fencing.
auto admission_insert(std::string_view run_id, std::string_view bundle_id, std::string_view principal,
                      std::string_view request_id) -> std::string {
  return std::format("insert into bundle_run_admissions (run_id, bundle_id, principal, engine_request_id, admitted_at) "
                     "values ('{}', '{}', '{}', (select id from engine_requests where request_key = '{}'), 1)",
                     run_id, bundle_id, principal, request_id);
}

} // namespace

// Migration 0027. Migration 0026 made the admission's
// *identity* structural but left its *authorization* to one call site in
// run_service. The admission row is the read-authorization target for the run, so
// a row recorded for a principal the frozen bundle never authorized would durably
// grant read access to a run that principal could not have started. This asserts
// the fence at the schema, where a second call site cannot route around it.

TEST_CASE("a bundle admission is refused for a principal the bundle does not authorize", "[store][bundle][fence][migration]") {
  centurion::engine::store::testing::memory_database workspace("admission-authorization");
  auto                                               connection = open_database(workspace.database_path());
  auto                                               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::engine::store::bundle_repository   bundles(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  // Authorizes host:a only.
  auto installed = bundles.install(install_request(bundle_uuid(0xb0), reindex_identity(), reindex_definition()));
  REQUIRE(installed.has_value());
  // An inert bundle: a valid, empty authorization array, which is not a wildcard.
  auto inert_identity      = reindex_identity({});
  inert_identity.name_     = "acme.inert";
  auto inert_definition    = reindex_definition(bundle_uuid(0xb1));
  inert_definition.name_   = "acme.inert";
  inert_definition.source_ = "return function() return 9 end";
  auto inert               = bundles.install(install_request(bundle_uuid(0xb2), inert_identity, inert_definition));
  REQUIRE(inert.has_value());

  // Two plain runs, each with a genuine ledger row whose principal matches the one
  // the admission will claim — so 0026's identity fence passes and cannot be the
  // reason anything below is refused.
  REQUIRE(workflows
              .create_run(plain_run(bundle_uuid(0xb3), installed->bundle_.definition_id_, bundle_uuid(0xb4), 0),
                          ledger_identity("centurion:host:b", bundle_uuid(0xb5), 'd'), {}, std::nullopt)
              .has_value());
  REQUIRE(workflows
              .create_run(plain_run(bundle_uuid(0xb6), installed->bundle_.definition_id_, bundle_uuid(0xb7), 10),
                          ledger_identity("centurion:host:a", bundle_uuid(0xb8), 'e'), {}, std::nullopt)
              .has_value());
  REQUIRE(workflows
              .create_run(plain_run(bundle_uuid(0xb9), inert->bundle_.definition_id_, bundle_uuid(0xba), 20),
                          ledger_identity("centurion:host:a", bundle_uuid(0xbb), 'f'), {}, std::nullopt)
              .has_value());
  REQUIRE(connection.close().has_value());

  // host:b holds a genuine authenticated request under its own identity, and the
  // bundle simply does not authorize it. The schema refuses the row.
  CHECK(raw_failure(workspace.database_path(),
                    admission_insert(bundle_uuid(0xb3), installed->bundle_.id_, "centurion:host:b", bundle_uuid(0xb5))) ==
        "a bundle run admission must name a principal the bundle authorizes");

  // An empty authorization array is not a wildcard here either: the same principal
  // the other bundle authorizes is still refused by the inert one.
  CHECK(raw_failure(workspace.database_path(),
                    admission_insert(bundle_uuid(0xb9), inert->bundle_.id_, "centurion:host:a", bundle_uuid(0xbb))) ==
        "a bundle run admission must name a principal the bundle authorizes");
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 0);

  // Positive control: an authorized principal is admitted through the identical
  // statement, so the two refusals above are the authorization fence and not a
  // statement this case could never have made succeed.
  raw_ok(workspace.database_path(),
         admission_insert(bundle_uuid(0xb6), installed->bundle_.id_, "centurion:host:a", bundle_uuid(0xb8)));
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 1);
}

// ---------------------------------------------------------------------------
// Mutable admission lifecycle (migration 0028). The rows above are
// immutable, so publication and retirement are state alongside them: these cases
// assert that the state decides what admits new runs and that it never rewrites
// what already ran.
// ---------------------------------------------------------------------------

namespace {

/** A second version of the same bundle name, backed by its own definition so "which source ran" is observable. */
auto versioned_definition(std::uint64_t version, std::string id) -> centurion::engine::store::workflow_definition {
  auto definition           = reindex_definition(std::move(id), std::format("return function() return {} end", version));
  definition.version_       = version;
  definition.source_sha256_ = std::format("{:0>64}", version); // Distinct per version, so a reused definition would be visible.
  return definition;
}

auto install_version(centurion::engine::store::bundle_repository& bundles, std::uint64_t version, std::uint64_t bundle_id_value,
                     std::uint64_t definition_id_value) -> centurion::engine::store::workflow_bundle {
  auto identity     = reindex_identity();
  identity.version_ = version;
  auto installed    = bundles.install(
      install_request(bundle_uuid(bundle_id_value), identity, versioned_definition(version, bundle_uuid(definition_id_value))));
  INFO((installed.has_value() ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());
  return installed->bundle_;
}

auto lifecycle_state(const std::filesystem::path& path, std::string_view bundle_id) -> std::string {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(connection, "select admission_state from workflow_bundle_lifecycle where bundle_id = ?1", -1, &query,
                             nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(query, 1, bundle_id.data(), static_cast<int>(bundle_id.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  std::string state;
  if (sqlite3_step(query) == SQLITE_ROW) {
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(query, 0));
    state            = text == nullptr ? std::string{} : std::string(text);
  }
  sqlite3_finalize(query);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return state;
}

} // namespace

TEST_CASE("publishing selects one version for new starts and rolling back rewrites no history", "[store][bundle][lifecycle]") {
  centurion::engine::store::testing::memory_database workspace("publish");
  auto                                               connection = open_database(workspace.database_path());
  auto                                               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::engine::store::bundle_repository bundles(connection);

  const auto first  = install_version(bundles, 1, 0xc0, 0xc1);
  const auto second = install_version(bundles, 2, 0xc2, 0xc3);
  // Installation is not publication: a newly installed version does not silently
  // take over the name's selection, so an upgrade is a decision rather than a
  // side effect of deploying a binary that happens to install one more bundle.
  auto unselected = bundles.published("acme.reindex");
  REQUIRE(unselected.has_value());
  CHECK_FALSE(unselected->has_value());

  auto upgraded = bundles.publish("acme.reindex", 1, bundle_time(1));
  INFO((upgraded.has_value() ? std::string_view{} : upgraded.error().message()));
  REQUIRE(upgraded.has_value());
  auto selected = bundles.published("acme.reindex");
  REQUIRE(selected.has_value());
  REQUIRE(selected->has_value());
  CHECK((*selected)->id_ == first.id_);

  // The upgrade. Publishing v2 demotes v1 in the same transaction, so the name
  // never has two selections and never has none.
  REQUIRE(bundles.publish("acme.reindex", 2, bundle_time(2)).has_value());
  auto after_upgrade = bundles.published("acme.reindex");
  REQUIRE(after_upgrade.has_value());
  REQUIRE(after_upgrade->has_value());
  CHECK((*after_upgrade)->id_ == second.id_);
  // v1's frozen source is untouched by the upgrade, which is what lets a run
  // already admitted under it keep replaying the implementation it started with.
  CHECK((*after_upgrade)->definition_id_ != first.definition_id_);

  // The rollback: selecting the older compatible version again. It is a new
  // selection, not a reversal — nothing about either installed row changes.
  REQUIRE(bundles.publish("acme.reindex", 1, bundle_time(3)).has_value());
  auto rolled_back = bundles.published("acme.reindex");
  REQUIRE(rolled_back.has_value());
  REQUIRE(rolled_back->has_value());
  CHECK((*rolled_back)->id_ == first.id_);
  CHECK(lifecycle_state(workspace.database_path(), second.id_) == "installed");

  // Publishing the already-published version is idempotent, so a host that
  // converges on a desired selection at every startup writes no churn.
  REQUIRE(bundles.publish("acme.reindex", 1, bundle_time(4)).has_value());
  CHECK(lifecycle_state(workspace.database_path(), first.id_) == "published");

  // No history was rewritten by any of it: both immutable rows and both
  // definitions are exactly as installed.
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundles") == 2);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_definitions") == 2);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundle_lifecycle") == 2);
  REQUIRE(connection.close().has_value());

  // NEGATIVE CONTROL for atomicity. Publication is a demote plus a promote, and a
  // reader must never observe both versions selected. That is guaranteed by the
  // partial unique index rather than by the order of two statements, so the index
  // is asserted directly: with it reverted, the write below would succeed and
  // `published()` would resolve a name to two different versions.
  CHECK(raw_failure(
            workspace.database_path(),
            std::format("update workflow_bundle_lifecycle set admission_state = 'published' where bundle_id = '{}'", second.id_))
            .contains("UNIQUE constraint failed"));
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundle_lifecycle where admission_state = 'published'") ==
        1);
}

TEST_CASE("an invalid publication leaves the previous selection intact", "[store][bundle][lifecycle]") {
  centurion::engine::store::testing::memory_database workspace("invalid-publication");
  auto                                               connection = open_database(workspace.database_path());
  auto                                               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::engine::store::bundle_repository bundles(connection);
  const auto                                  first  = install_version(bundles, 1, 0xd0, 0xd1);
  const auto                                  second = install_version(bundles, 2, 0xd2, 0xd3);
  REQUIRE(bundles.publish("acme.reindex", 1, bundle_time(1)).has_value());

  // A version nobody installed. The implementation is missing, so it is refused
  // outright rather than substituted by the nearest version that does exist.
  auto absent = bundles.publish("acme.reindex", 7, bundle_time(2));
  REQUIRE_FALSE(absent.has_value());
  CHECK(absent.error().code() == centurion::engine::store::error_code::not_found);
  auto unknown_name = bundles.publish("acme.absent", 1, bundle_time(2));
  REQUIRE_FALSE(unknown_name.has_value());
  CHECK(unknown_name.error().code() == centurion::engine::store::error_code::not_found);

  // A withdrawn version cannot be brought back by publishing it.
  REQUIRE(bundles.retire("acme.reindex", 2, bundle_time(3)).has_value());
  auto retired = bundles.publish("acme.reindex", 2, bundle_time(4));
  REQUIRE_FALSE(retired.has_value());
  CHECK(retired.error().code() == centurion::engine::store::error_code::invalid_state);

  // After all three refusals the catalog still selects exactly what it selected
  // before them: a failed publication demotes nothing, so it can never leave a
  // name publishing nothing.
  auto still_selected = bundles.published("acme.reindex");
  REQUIRE(still_selected.has_value());
  REQUIRE(still_selected->has_value());
  CHECK((*still_selected)->id_ == first.id_);
  CHECK(lifecycle_state(workspace.database_path(), first.id_) == "published");
  CHECK(lifecycle_state(workspace.database_path(), second.id_) == "retired");

  // Positive control: the same call publishes a version that is installed and not
  // retired, so the three refusals above are the rules under test rather than a
  // publication path this case could never have made succeed.
  const auto third = install_version(bundles, 3, 0xd4, 0xd5);
  REQUIRE(bundles.publish("acme.reindex", 3, bundle_time(5)).has_value());
  auto promoted = bundles.published("acme.reindex");
  REQUIRE(promoted.has_value());
  REQUIRE(promoted->has_value());
  CHECK((*promoted)->id_ == third.id_);
}

TEST_CASE("a retired version admits no new run and is retained for the runs it already admitted", "[store][bundle][lifecycle]") {
  centurion::engine::store::testing::file_database workspace("retire");
  auto                                             connection = open_database(workspace.database_path());
  auto                                             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::engine::store::bundle_repository   bundles(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  const auto                                    first  = install_version(bundles, 1, 0xe0, 0xe1);
  const auto                                    second = install_version(bundles, 2, 0xe2, 0xe3);

  // One unfinished run admitted under v1, through the same durable path admission
  // uses, so what retention has to preserve is a real admission rather than a row
  // this case invented.
  REQUIRE(
      workflows
          .create_run(plain_run(bundle_uuid(0xe4), first.definition_id_, bundle_uuid(0xe5), 0),
                      ledger_identity("centurion:host:a", bundle_uuid(0xe6), 'd'), {}, std::nullopt,
                      centurion::engine::store::new_bundle_admission{.bundle_id_ = first.id_, .principal_ = "centurion:host:a"})
          .has_value());

  REQUIRE(bundles.retire("acme.reindex", 1, bundle_time(1)).has_value());

  // Retained: the frozen row, the definition it starts, and the admission that
  // authorizes the unfinished run all still resolve after the withdrawal.
  auto retained = bundles.find("acme.reindex", 1);
  REQUIRE(retained.has_value());
  REQUIRE(retained->has_value());
  CHECK((*retained)->definition_id_ == first.definition_id_);
  auto admission = bundles.admission(bundle_uuid(0xe4));
  REQUIRE(admission.has_value());
  REQUIRE(admission->has_value());
  CHECK((*admission)->bundle_id_ == first.id_);

  // Withdrawn: it is off the catalog the host still offers, while the version
  // that was not retired stays on it.
  auto catalog = bundles.authorized_bundles("centurion:host:a", std::nullopt, 10);
  REQUIRE(catalog.has_value());
  REQUIRE(catalog->size() == 1);
  CHECK(catalog->front().bundle_.id_ == second.id_);

  // Retiring twice is the same answer, so a converging host need not remember
  // whether it already withdrew a version.
  REQUIRE(bundles.retire("acme.reindex", 1, bundle_time(2)).has_value());
  REQUIRE(connection.close().has_value());

  // NEGATIVE CONTROL for retention. Retention is only meaningful if withdrawal
  // actually stopped something: this asserts that a *new* admission under the
  // retired version is refused at the schema, where no call site can route around
  // it. Revert the trigger and this insert succeeds — and the retention checks
  // above would then be passing against a bundle that never stopped admitting.
  auto                                          reopened = open_database(workspace.database_path());
  centurion::engine::store::workflow_repository more_runs(reopened);
  REQUIRE(more_runs
              .create_run(plain_run(bundle_uuid(0xe7), first.definition_id_, bundle_uuid(0xe8), 10),
                          ledger_identity("centurion:host:a", bundle_uuid(0xe9), 'e'), {}, std::nullopt)
              .has_value());
  REQUIRE(more_runs
              .create_run(plain_run(bundle_uuid(0xea), second.definition_id_, bundle_uuid(0xeb), 20),
                          ledger_identity("centurion:host:a", bundle_uuid(0xec), 'f'), {}, std::nullopt)
              .has_value());
  REQUIRE(reopened.close().has_value());
  CHECK(raw_failure(workspace.database_path(),
                    admission_insert(bundle_uuid(0xe7), first.id_, "centurion:host:a", bundle_uuid(0xe9))) ==
        "a bundle run admission requires a bundle that still admits new runs");

  // Positive control: the identical insert against the version that was not
  // retired is admitted, so the refusal above is the withdrawal fence and not a
  // setup defect that would refuse any admission this case could construct.
  raw_ok(workspace.database_path(), admission_insert(bundle_uuid(0xea), second.id_, "centurion:host:a", bundle_uuid(0xec)));
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 2);

  // Withdrawal is terminal and is never a deletion, so no later write can quietly
  // return the version to service or erase the fact that it was withdrawn.
  CHECK(raw_failure(workspace.database_path(),
                    std::format("update workflow_bundle_lifecycle set admission_state = 'installed' where bundle_id = '{}'",
                                first.id_)) == "a retired workflow bundle cannot admit new runs again");
  CHECK(raw_failure(workspace.database_path(), "delete from workflow_bundle_lifecycle") ==
        "workflow bundle lifecycle rows are not deleted");
}

TEST_CASE("uninstall drains admission for every version while preserving durable state", "[store][bundle][lifecycle]") {
  centurion::engine::store::testing::memory_database workspace("uninstall");
  auto                                               connection = open_database(workspace.database_path());
  auto                                               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::engine::store::bundle_repository   bundles(connection);
  centurion::engine::store::workflow_repository workflows(connection);

  // An empty installed catalog is a valid state, not a degraded one.
  auto empty = bundles.authorized_bundles("centurion:host:a", std::nullopt, 10);
  REQUIRE(empty.has_value());
  CHECK(empty->empty());
  auto nothing_published = bundles.published("acme.reindex");
  REQUIRE(nothing_published.has_value());
  CHECK_FALSE(nothing_published->has_value());

  const auto first  = install_version(bundles, 1, 0xf0, 0xf1);
  const auto second = install_version(bundles, 2, 0xf2, 0xf3);
  REQUIRE(bundles.publish("acme.reindex", 2, bundle_time(1)).has_value());
  REQUIRE(
      workflows
          .create_run(plain_run(bundle_uuid(0xf4), second.definition_id_, bundle_uuid(0xf5), 0),
                      ledger_identity("centurion:host:a", bundle_uuid(0xf6), 'd'), {}, std::nullopt,
                      centurion::engine::store::new_bundle_admission{.bundle_id_ = second.id_, .principal_ = "centurion:host:a"})
          .has_value());

  auto drained = bundles.uninstall("acme.reindex", bundle_time(2));
  INFO((drained.has_value() ? std::string_view{} : drained.error().message()));
  REQUIRE(drained.has_value());
  CHECK(*drained == 2);

  // Drained: nothing of that name admits a new run, and the name selects nothing.
  auto after = bundles.authorized_bundles("centurion:host:a", std::nullopt, 10);
  REQUIRE(after.has_value());
  CHECK(after->empty());
  auto unpublished = bundles.published("acme.reindex");
  REQUIRE(unpublished.has_value());
  CHECK_FALSE(unpublished->has_value());
  CHECK(lifecycle_state(workspace.database_path(), first.id_) == "retired");
  CHECK(lifecycle_state(workspace.database_path(), second.id_) == "retired");

  // Preserved: uninstall deleted nothing. No sweep removed a bundle row, a
  // definition, an admission, a run, or its events.
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundles") == 2);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_definitions") == 2);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundle_lifecycle") == 2);
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_events") >= 1);
  auto surviving_admission = bundles.admission(bundle_uuid(0xf4));
  REQUIRE(surviving_admission.has_value());
  CHECK(surviving_admission->has_value());

  // Uninstalling again drains nothing and is not an error: an uninstalled name is
  // an empty catalog, which is valid.
  auto again = bundles.uninstall("acme.reindex", bundle_time(3));
  REQUIRE(again.has_value());
  CHECK(*again == 0);
  // A name that was never installed is the same answer, for the same reason.
  auto unknown = bundles.uninstall("acme.absent", bundle_time(3));
  REQUIRE(unknown.has_value());
  CHECK(*unknown == 0);
}

TEST_CASE("a converged reinstall does not return a withdrawn bundle to service", "[store][bundle][lifecycle]") {
  centurion::engine::store::testing::memory_database workspace("reinstall-after-retire");
  auto                                               connection = open_database(workspace.database_path());
  auto                                               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::engine::store::bundle_repository bundles(connection);
  const auto                                  installed = install_version(bundles, 1, 0x100, 0x101);
  REQUIRE(bundles.retire("acme.reindex", 1, bundle_time(1)).has_value());

  // A host restart reinstalls the identical bundle. Installation is idempotent on
  // the frozen tuple, and it must stay idempotent about the lifecycle too: a
  // restart is not an operator decision to re-offer something an operator
  // withdrew.
  auto identity     = reindex_identity();
  identity.version_ = 1;
  auto reinstalled  = bundles.install(install_request(bundle_uuid(0x102), identity, versioned_definition(1, bundle_uuid(0x103))));
  INFO((reinstalled.has_value() ? std::string_view{} : reinstalled.error().message()));
  REQUIRE(reinstalled.has_value());
  CHECK(reinstalled->reinstalled_);
  CHECK(reinstalled->bundle_.id_ == installed.id_);

  auto state = bundles.admission_state(installed.id_);
  REQUIRE(state.has_value());
  REQUIRE(state->has_value());
  CHECK(**state == centurion::engine::store::bundle_admission_state::retired);
  auto catalog = bundles.authorized_bundles("centurion:host:a", std::nullopt, 10);
  REQUIRE(catalog.has_value());
  CHECK(catalog->empty());
}

TEST_CASE("a bundle start records its request, admission and owner, and replays", "[store][bundle][request]") {
  using centurion::engine::store::error_code;
  centurion::engine::store::testing::memory_database workspace("bundle-start");
  auto                                               connection = open_database(workspace.database_path());
  REQUIRE(load_migrations().run(connection).has_value());
  centurion::engine::store::bundle_repository      bundles(connection);
  centurion::engine::store::workflow_repository    workflows(connection);
  centurion::engine::store::run_control_repository controls(connection);
  auto const                                       definition = reindex_definition();
  REQUIRE(bundles.install(install_request(bundle_uuid(0x40), reindex_identity({"centurion:host:a"}), definition)).has_value());

  auto const identity = ledger_identity("centurion:host:a", "start-1", 'a');
  auto       run      = plain_run(bundle_uuid(0x41), definition.id_, bundle_uuid(0x42), 5);
  auto       created  = workflows.create_run(
      run, identity, {}, std::nullopt,
      centurion::engine::store::new_bundle_admission{.bundle_id_ = bundle_uuid(0x40), .principal_ = "centurion:host:a"});
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());

  auto admission = bundles.admission(run.id_);
  REQUIRE(admission.has_value());
  REQUIRE(admission->has_value());
  CHECK((**admission).principal_ == "centurion:host:a");
  CHECK((**admission).engine_request_id_ > 0);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from run_owners where principal = 'centurion:host:a' and lineage_kind = 'bundle' "
               "and lineage_ref is null") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from engine_requests where operation = 'bundle.start'") == 1);

  // The same request replays the same run, and replay_start finds it.
  auto replayed = workflows.create_run(
      run, identity, {}, std::nullopt,
      centurion::engine::store::new_bundle_admission{.bundle_id_ = bundle_uuid(0x40), .principal_ = "centurion:host:a"});
  REQUIRE(replayed.has_value());
  CHECK(replayed->id_ == run.id_);
  CHECK(bundles.replay_start(identity).value() == std::optional<std::string>{run.id_});

  // A bundle-admitted run never takes owners of another lineage kind.
  auto console = controls.add_owner({.run_id_       = run.id_,
                                     .principal_    = "centurion:host:a",
                                     .lineage_kind_ = "console",
                                     .lineage_ref_  = "console-1",
                                     .created_at_   = bundle_time(6)});
  REQUIRE_FALSE(console.has_value());
  CHECK(console.error().code() == error_code::conflict);
}

TEST_CASE("a run's admission returns the request key its start carried", "[store][bundle][request]") {
  centurion::engine::store::testing::memory_database workspace("bundle-admission-key");
  auto                                               connection = open_database(workspace.database_path());
  REQUIRE(load_migrations().run(connection).has_value());
  centurion::engine::store::bundle_repository   bundles(connection);
  centurion::engine::store::workflow_repository workflows(connection);
  auto const                                    definition = reindex_definition();
  REQUIRE(bundles.install(install_request(bundle_uuid(0x50), reindex_identity({"centurion:host:a"}), definition)).has_value());

  // Two starts under different keys, so a read that returned some other row's key would be caught.
  auto const first_identity  = ledger_identity("centurion:host:a", "key-K", 'a');
  auto const second_identity = ledger_identity("centurion:host:a", "key-L", 'b');
  auto       first           = plain_run(bundle_uuid(0x51), definition.id_, bundle_uuid(0x52), 5);
  auto       second          = plain_run(bundle_uuid(0x53), definition.id_, bundle_uuid(0x54), 6);
  for (auto const& [run, identity] : {std::pair{first, first_identity}, std::pair{second, second_identity}}) {
    auto created = workflows.create_run(
        run, identity, {}, std::nullopt,
        centurion::engine::store::new_bundle_admission{.bundle_id_ = bundle_uuid(0x50), .principal_ = "centurion:host:a"});
    INFO((created.has_value() ? std::string_view{} : created.error().message()));
    REQUIRE(created.has_value());
  }

  auto admitted_first = bundles.admission(first.id_);
  REQUIRE(admitted_first.has_value());
  REQUIRE(admitted_first->has_value());
  CHECK((**admitted_first).request_key_ == "key-K");
  auto admitted_second = bundles.admission(second.id_);
  REQUIRE(admitted_second.has_value());
  REQUIRE(admitted_second->has_value());
  CHECK((**admitted_second).request_key_ == "key-L");

  // A replay of the same start reads the same key.
  auto replayed = workflows.create_run(
      first, first_identity, {}, std::nullopt,
      centurion::engine::store::new_bundle_admission{.bundle_id_ = bundle_uuid(0x50), .principal_ = "centurion:host:a"});
  REQUIRE(replayed.has_value());
  auto after_replay = bundles.admission(first.id_);
  REQUIRE(after_replay.has_value());
  REQUIRE(after_replay->has_value());
  CHECK((**after_replay).request_key_ == "key-K");

  // A run with no admission still reads as absent.
  auto unknown = bundles.admission(bundle_uuid(0x5f));
  REQUIRE(unknown.has_value());
  CHECK_FALSE(unknown->has_value());
}

TEST_CASE("a refused bundle start is recorded and replayed, and replay_start reports nothing", "[store][bundle][request]") {
  using centurion::engine::store::error_code;
  centurion::engine::store::testing::memory_database workspace("bundle-refusal");
  auto                                               connection = open_database(workspace.database_path());
  REQUIRE(load_migrations().run(connection).has_value());
  centurion::engine::store::bundle_repository bundles(connection);

  auto const identity = ledger_identity("centurion:host:a", "start-2", 'b');
  auto       refused  = bundles.fail_request(
      identity, centurion::engine::store::request_failure{.error_code_ = "not_found", .error_message_ = "no such bundle"},
      bundle_time(1));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == error_code::invalid_state);
  CHECK(refused.error().message() == "not_found\nno such bundle");
  CHECK(bundles.replay_start(identity).value() == std::nullopt);

  // The key is bound to its operation and digest.
  auto other_digest              = identity;
  other_digest.operation_digest_ = std::string(64, 'c');
  CHECK(bundles.replay_start(other_digest).error().code() == error_code::conflict);
  // A malformed identity was never admitted, so there is nothing to replay.
  auto malformed   = identity;
  malformed.scope_ = "";
  CHECK(bundles.replay_start(malformed).value() == std::nullopt);
}
