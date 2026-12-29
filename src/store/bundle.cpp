/// @file
/// @brief Implements host-installed workflow bundles: installation, lifecycle and run admission.
module;

#include <sqlite3.h>

module centurion.engine.store;

import std;
import centurion.engine.crypto;
import :detail;

namespace centurion::engine::store {

using namespace detail;
using namespace sqlite;

namespace {

// Whether a bundle's stored definition is the one offered.
//
// Its capabilities hold the digest of the bundle's own files. When that is equal, the files are, and a difference of
// the modules can only be the host's: the definition stays as it was first stored, with the modules it had, so nothing
// changes under a run. One stored with no capabilities, as an earlier engine stored every bundle, says nothing about
// which modules were the host's, so it must match in all of them; it can never be written again.
auto same_bundle_definition(workflow_definition const& stored, workflow_definition offered) -> bool {
  if (stored.capabilities_json_ == "{}") {
    offered.capabilities_json_ = "{}";
  } else if (stored.capabilities_json_ == offered.capabilities_json_) {
    offered.modules_ = stored.modules_;
  }
  return same_definition_content(stored, offered);
}

auto other_modules(workflow_definition const& stored, workflow_definition const& offered) -> bool {
  return !std::ranges::equal(stored.modules_, offered.modules_, [](auto const& one, auto const& other) {
    return one.name_ == other.name_ && one.source_sha256_ == other.source_sha256_;
  });
}

} // namespace

bundle_repository::bundle_repository(database& target) noexcept : _database(&target) {
}

auto bundle_repository::install(const install_workflow_bundle_request& request)
    -> std::expected<installed_workflow_bundle, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot install a workflow bundle into a closed database"));
  }
  const auto& identity = request.identity_;
  if (identity.name_.empty()) {
    return std::unexpected(error(error_code::invalid_data, "a workflow bundle requires a name"));
  }
  if (identity.version_ == 0U) {
    return std::unexpected(error(error_code::invalid_data, "a workflow bundle version must be greater than zero"));
  }
  if (identity.manifest_json_.empty()) {
    return std::unexpected(error(error_code::invalid_data, "a workflow bundle requires its manifest"));
  }
  if (identity.input_contract_json_.empty()) {
    return std::unexpected(error(error_code::invalid_data, "a workflow bundle requires an input contract"));
  }
  if (!is_lowercase_sha256(identity.input_contract_sha256_)) {
    return std::unexpected(error(error_code::invalid_data, "a workflow bundle input contract digest must be lowercase SHA-256"));
  }
  for (const auto& principal : identity.authorized_principals_) {
    if (principal.empty()) {
      return std::unexpected(error(error_code::invalid_data, "a workflow bundle cannot authorize an empty principal"));
    }
  }
  if (!is_canonical_uuid_v7(request.id_)) {
    return std::unexpected(error(error_code::invalid_data, "a workflow bundle identity must be a canonical UUIDv7"));
  }
  if (!is_canonical_uuid_v7(request.definition_.id_)) {
    return std::unexpected(error(error_code::invalid_data, "a workflow bundle definition identity must be a canonical UUIDv7"));
  }
  auto version = sqlite_integer(identity.version_, "workflow bundle version");
  if (!version) {
    return std::unexpected(std::move(version.error()));
  }
  auto definition_version = sqlite_integer(request.definition_.version_, "workflow bundle definition version");
  if (!definition_version) {
    return std::unexpected(std::move(definition_version.error()));
  }
  const auto principals_json = canonical_principals_json(identity.authorized_principals_);
  auto       bundle_pools    = identity.pools_;
  std::ranges::sort(bundle_pools, {}, &pool_use::pool_);
  for (auto const& use : bundle_pools) {
    if (!valid_pool_name(use.pool_) || use.slots_ == 0U || use.slots_ > max_pool_slots) {
      return std::unexpected(error(error_code::invalid_data, "a workflow bundle pool needs a pool name and at least one slot"));
    }
  }
  if (std::ranges::adjacent_find(bundle_pools, {}, &pool_use::pool_) != bundle_pools.end()) {
    return std::unexpected(error(error_code::invalid_data, "a workflow bundle names a pool twice"));
  }
  auto bundle_grants = sorted_grants(identity.grants_);
  if (!bundle_grants) {
    return std::unexpected(std::move(bundle_grants.error()));
  }
  const auto qualified_name = std::format("{}@{}", identity.name_, identity.version_);

  auto* connection = _database->native_handle();
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin workflow bundle installation"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }

  {
    statement existing;
    if (auto prepared = existing.prepare(
            connection,
            std::format("SELECT {} FROM workflow_bundles WHERE bundle_name = ?1 AND bundle_version = ?2", bundle_columns));
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, existing.get(), 1, identity.name_, "bind bundle name"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(existing.get(), 2, *version) != SQLITE_OK) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "bind bundle version"));
    }
    const auto step = sqlite3_step(existing.get());
    if (step == SQLITE_ROW) {
      auto installed = read_bundle_row(connection, existing.get());
      if (!installed) {
        rollback(connection);
        return std::unexpected(std::move(installed.error()));
      }
      // Identity is the whole frozen tuple plus the definition content. A host
      // that restarts mints a fresh definition identifier for unchanged source,
      // so content — not the minted identifier — decides whether this is the
      // same bundle.
      auto installed_definition = read_definition_by_id(connection, installed->definition_id_);
      if (!installed_definition) {
        rollback(connection);
        return std::unexpected(std::move(installed_definition.error()));
      }
      if (!*installed_definition) {
        rollback(connection);
        return std::unexpected(error(error_code::sqlite, "installed workflow bundle references a missing definition"));
      }
      const auto unchanged = installed->identity_.input_contract_json_ == identity.input_contract_json_ &&
                             installed->identity_.input_contract_sha256_ == identity.input_contract_sha256_ &&
                             canonical_principals_json(installed->identity_.authorized_principals_) == principals_json &&
                             installed->identity_.grants_ == *bundle_grants && installed->identity_.pools_ == bundle_pools &&
                             installed->identity_.manifest_json_ == identity.manifest_json_ &&
                             same_bundle_definition(**installed_definition, request.definition_);
      if (!unchanged) {
        rollback(connection);
        return std::unexpected(
            error(error_code::conflict, "an installed workflow bundle cannot be redefined; install a new bundle version"));
      }
      if (auto committed = execute_sql(connection, "COMMIT", "commit workflow bundle reinstallation"); !committed) {
        rollback(connection);
        return std::unexpected(std::move(committed.error()));
      }
      return installed_workflow_bundle{.bundle_            = std::move(*installed),
                                       .reinstalled_       = true,
                                       .capabilities_json_ = (**installed_definition).capabilities_json_,
                                       .kept_modules_      = other_modules(**installed_definition, request.definition_)};
    }
    if (step != SQLITE_DONE) {
      auto failure = sqlite_error(connection, "read installed workflow bundle");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
  }

  // The definition is immutable and unique on (name, version): reuse an exact
  // content match, and refuse a bundle that would silently start a different
  // implementation under a name and version that already mean something.
  auto existing_definition = read_definition_by_name(connection, request.definition_.name_, *definition_version);
  if (!existing_definition) {
    rollback(connection);
    return std::unexpected(std::move(existing_definition.error()));
  }
  std::string definition_id = request.definition_.id_;
  std::string capabilities  = request.definition_.capabilities_json_;
  if (*existing_definition) {
    if (!same_bundle_definition(**existing_definition, request.definition_)) {
      rollback(connection);
      return std::unexpected(
          error(error_code::conflict, "a different workflow definition is already installed under that name and version"));
    }
    definition_id = (**existing_definition).id_;
    capabilities  = (**existing_definition).capabilities_json_;
  } else if (auto inserted = insert_bundle_definition(connection, request.definition_, *definition_version); !inserted) {
    auto failure = std::move(inserted.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO workflow_bundles (
    id, bundle_name, bundle_version, qualified_name, definition_id,
    input_contract_json, input_contract_sha256, authorized_principals_json, installed_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array bindings{
      std::tuple{1, std::string_view(request.id_), std::string_view("bind bundle id")},
      std::tuple{2, std::string_view(identity.name_), std::string_view("bind bundle name")},
      std::tuple{4, std::string_view(qualified_name), std::string_view("bind bundle qualified name")},
      std::tuple{5, std::string_view(definition_id), std::string_view("bind bundle definition id")},
      std::tuple{6, std::string_view(identity.input_contract_json_), std::string_view("bind bundle input contract")},
      std::tuple{7, std::string_view(identity.input_contract_sha256_), std::string_view("bind bundle input contract digest")},
      std::tuple{8, std::string_view(principals_json), std::string_view("bind bundle authorized principals")},
  };
  for (const auto& [index, text, context] : bindings) {
    if (auto bound = bind_text(connection, insert.get(), index, text, context); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(insert.get(), 3, *version) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 9, to_milliseconds(request.installed_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "insert workflow bundle");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (auto granted = insert_grants(connection, "workflow_bundle_grants", "bundle_id", request.id_, *bundle_grants); !granted) {
    rollback(connection);
    return std::unexpected(std::move(granted.error()));
  }

  {
    statement kept;
    if (auto prepared =
            kept.prepare(connection, "INSERT INTO workflow_bundle_manifests (bundle_id, manifest_json) VALUES (?1, ?2)");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    auto bound = bind_text(connection, kept.get(), 1, request.id_, "bind bundle manifest owner");
    if (bound) {
      bound = bind_text(connection, kept.get(), 2, identity.manifest_json_, "bind bundle manifest");
    }
    if (!bound || sqlite3_step(kept.get()) != SQLITE_DONE) {
      auto failure = constraint_error(connection, "insert workflow bundle manifest");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
  }

  for (auto const& use : bundle_pools) {
    statement stated;
    if (auto prepared =
            stated.prepare(connection, "INSERT INTO workflow_bundle_pools (bundle_id, pool, slots) VALUES (?1, ?2, ?3)");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    auto bound = bind_text(connection, stated.get(), 1, request.id_, "bind bundle pool owner");
    if (bound) {
      bound = bind_text(connection, stated.get(), 2, use.pool_, "bind bundle pool");
    }
    if (!bound || sqlite3_bind_int64(stated.get(), 3, use.slots_) != SQLITE_OK || sqlite3_step(stated.get()) != SQLITE_DONE) {
      auto failure = constraint_error(connection, "insert workflow bundle pool");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
  }

  // Every installed bundle gets its lifecycle row in the installing transaction,
  // so a bundle can never exist in a state where nothing decides whether it
  // admits new runs. It starts merely `installed`: publication is a decision the
  // host makes explicitly, and installing a new version must not silently
  // reroute the name's existing selection to it.
  {
    statement lifecycle;
    if (auto prepared = lifecycle.prepare(connection, R"sql(
INSERT INTO workflow_bundle_lifecycle (bundle_id, bundle_name, bundle_version, admission_state, updated_at)
VALUES (?1, ?2, ?3, 'installed', ?4)
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, lifecycle.get(), 1, request.id_, "bind bundle lifecycle id"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, lifecycle.get(), 2, identity.name_, "bind bundle lifecycle name"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(lifecycle.get(), 3, *version) != SQLITE_OK ||
        sqlite3_bind_int64(lifecycle.get(), 4, to_milliseconds(request.installed_at_)) != SQLITE_OK ||
        sqlite3_step(lifecycle.get()) != SQLITE_DONE) {
      auto failure = constraint_error(connection, "insert workflow bundle lifecycle row");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
  }

  auto installed = workflow_bundle{
      .id_             = request.id_,
      .identity_       = identity,
      .qualified_name_ = qualified_name,
      .definition_id_  = std::move(definition_id),
      .installed_at_   = request.installed_at_,
  };
  // The returned identity reports what was frozen, not what the caller wrote:
  // the row stores the canonical set, so an unsorted request must not read back
  // as if its order had been preserved.
  std::ranges::sort(installed.identity_.authorized_principals_);
  const auto duplicates = std::ranges::unique(installed.identity_.authorized_principals_);
  installed.identity_.authorized_principals_.erase(duplicates.begin(), duplicates.end());
  installed.identity_.grants_ = std::move(*bundle_grants);
  installed.identity_.pools_  = std::move(bundle_pools);
  if (auto committed = execute_sql(connection, "COMMIT", "commit workflow bundle installation"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  return installed_workflow_bundle{
      .bundle_ = std::move(installed), .reinstalled_ = false, .capabilities_json_ = std::move(capabilities)};
}

auto bundle_repository::find(std::string_view name, std::uint64_t version) const
    -> std::expected<std::optional<workflow_bundle>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a workflow bundle from a closed database"));
  }
  auto bounded_version = sqlite_integer(version, "workflow bundle version");
  if (!bounded_version) {
    return std::unexpected(std::move(bounded_version.error()));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared =
          query.prepare(connection, std::format("SELECT {} FROM workflow_bundles WHERE bundle_name = ?1 AND bundle_version = ?2",
                                                bundle_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, name, "bind bundle lookup name"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(query.get(), 2, *bounded_version) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind bundle lookup version"));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<workflow_bundle>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read workflow bundle"));
  }
  auto record = read_bundle_row(connection, query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<workflow_bundle>{std::move(*record)};
}

auto bundle_repository::find_by_id(std::string_view id) const -> std::expected<std::optional<workflow_bundle>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a workflow bundle from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, std::format("SELECT {} FROM workflow_bundles WHERE id = ?1", bundle_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind bundle lookup id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<workflow_bundle>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read workflow bundle"));
  }
  auto record = read_bundle_row(connection, query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<workflow_bundle>{std::move(*record)};
}

auto bundle_repository::authorized_bundles(std::string_view principal, std::optional<std::string_view> after_id,
                                           std::size_t limit) const -> std::expected<std::vector<bundle_catalog_entry>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read workflow bundles from a closed database"));
  }
  if (principal.empty()) {
    return std::unexpected(error(error_code::invalid_data, "an authenticated principal is required"));
  }
  if (limit == 0U || limit > 101U) {
    return std::unexpected(error(error_code::invalid_data, "workflow bundle page size must be between 1 and 101"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  // Authorization and withdrawal are both part of the query, not a post-filter,
  // so neither an unauthorized nor a retired bundle is ever read into memory and
  // neither can leak through a later change to how the page is projected. The
  // join is inner on purpose: a bundle whose lifecycle row is missing is off the
  // catalog, matching the schema fence that refuses to admit a run under it.
  const auto sql = std::format(R"sql(
SELECT {}, workflow_bundle_lifecycle.admission_state
FROM workflow_bundles
JOIN workflow_bundle_lifecycle ON workflow_bundle_lifecycle.bundle_id = workflow_bundles.id
WHERE EXISTS (
    SELECT 1 FROM json_each(workflow_bundles.authorized_principals_json)
    WHERE json_each.value = ?1
  )
  AND workflow_bundle_lifecycle.admission_state <> 'retired'
  AND (?2 IS NULL OR workflow_bundles.id > ?2)
ORDER BY workflow_bundles.bundle_name ASC, workflow_bundles.bundle_version ASC, workflow_bundles.id ASC
LIMIT ?3
)sql",
                               qualified_bundle_columns);
  if (auto prepared = query.prepare(connection, sql); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind bundle page principal"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (after_id) {
    if (auto bound = bind_text(connection, query.get(), 2, *after_id, "bind bundle page cursor"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  } else if (sqlite3_bind_null(query.get(), 2) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind bundle page cursor"));
  }
  if (sqlite3_bind_int64(query.get(), 3, static_cast<std::int64_t>(limit)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind bundle page limit"));
  }
  std::vector<bundle_catalog_entry> bundles;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      break;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read workflow bundle page"));
    }
    auto record = read_bundle_row(connection, query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    auto state_text = required_text(query.get(), 9, "workflow_bundle_lifecycle.admission_state");
    if (!state_text) {
      return std::unexpected(std::move(state_text.error()));
    }
    auto state = parse_admission_state(*state_text);
    if (!state) {
      return std::unexpected(std::move(state.error()));
    }
    bundles.push_back(bundle_catalog_entry{.bundle_ = std::move(*record), .state_ = *state});
  }
  return bundles;
}

auto bundle_repository::missing_pools(std::string_view id) const -> std::expected<std::vector<std::string>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a workflow bundle from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT pool FROM workflow_bundle_pools
WHERE bundle_id = ?1 AND pool NOT IN (SELECT name FROM resource_pools)
ORDER BY pool
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind bundle id for its pools"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  auto missing = std::vector<std::string>{};
  while (true) {
    auto const step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return missing;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read a workflow bundle's pools"));
    }
    auto name = required_text(query.get(), 0, "workflow_bundle_pools.pool");
    if (!name) {
      return std::unexpected(std::move(name.error()));
    }
    missing.push_back(std::move(*name));
  }
}

auto bundle_repository::admission_state(std::string_view id) const
    -> std::expected<std::optional<bundle_admission_state>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a workflow bundle lifecycle from a closed database"));
  }
  return read_admission_state(_database->native_handle(), id);
}

auto bundle_repository::published(std::string_view name) const -> std::expected<std::optional<workflow_bundle>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a workflow bundle from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  // The partial unique index makes this at most one row, so the selection is a
  // lookup rather than a ranking. A name that publishes nothing resolves to
  // nothing: no greatest-version fallback substitutes an implementation the host
  // did not select.
  const auto sql = std::format(R"sql(
SELECT {}
FROM workflow_bundles
JOIN workflow_bundle_lifecycle ON workflow_bundle_lifecycle.bundle_id = workflow_bundles.id
WHERE workflow_bundle_lifecycle.bundle_name = ?1 AND workflow_bundle_lifecycle.admission_state = 'published'
)sql",
                               qualified_bundle_columns);
  if (auto prepared = query.prepare(connection, sql); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, name, "bind published bundle name"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<workflow_bundle>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read published workflow bundle"));
  }
  auto record = read_bundle_row(connection, query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<workflow_bundle>{std::move(*record)};
}

auto bundle_repository::publish(std::string_view name, std::uint64_t version, timestamp selected_at)
    -> std::expected<workflow_bundle, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot publish a workflow bundle into a closed database"));
  }
  auto bounded_version = sqlite_integer(version, "workflow bundle version");
  if (!bounded_version) {
    return std::unexpected(std::move(bounded_version.error()));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin workflow bundle publication"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto target = read_bundle_by_selector(connection, name, *bounded_version);
  if (!target) {
    return std::unexpected(std::move(target.error()));
  }
  // Refused before anything is written, so an invalid publication leaves the
  // previous selection exactly as it was rather than emptying the catalog first
  // and discovering the target is unusable second.
  if (!*target) {
    return std::unexpected(error(error_code::not_found, "no workflow bundle is installed under that name and version"));
  }
  auto state = read_admission_state(connection, (**target).id_);
  if (!state) {
    return std::unexpected(std::move(state.error()));
  }
  if (!*state) {
    return std::unexpected(error(error_code::sqlite, "installed workflow bundle has no admission lifecycle row"));
  }
  if (**state == bundle_admission_state::retired) {
    return std::unexpected(error(error_code::invalid_state, "a retired workflow bundle cannot be published"));
  }
  if (**state == bundle_admission_state::published) {
    if (auto committed = transaction.commit("commit idempotent workflow bundle publication"); !committed) {
      return std::unexpected(std::move(committed.error()));
    }
    return std::move(**target);
  }

  // Demotion strictly precedes promotion: the partial unique index is checked
  // per statement, so the reverse order would refuse the promotion instead of
  // swapping the selection. One transaction covers both, so a reader sees the old
  // selection or the new one and never two of them or none.
  {
    statement demote;
    if (auto prepared = demote.prepare(connection, R"sql(
UPDATE workflow_bundle_lifecycle SET admission_state = 'installed', updated_at = ?1
WHERE bundle_name = ?2 AND admission_state = 'published'
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, demote.get(), 2, name, "bind demoted bundle name"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(demote.get(), 1, to_milliseconds(selected_at)) != SQLITE_OK ||
        sqlite3_step(demote.get()) != SQLITE_DONE) {
      return std::unexpected(constraint_error(connection, "demote the previously published workflow bundle"));
    }
  }
  auto promoted = write_admission_state(connection, (**target).id_, bundle_admission_state::published, selected_at);
  if (!promoted) {
    return std::unexpected(std::move(promoted.error()));
  }
  if (*promoted != 1) {
    return std::unexpected(error(error_code::sqlite, "workflow bundle publication updated no lifecycle row"));
  }
  if (auto committed = transaction.commit("commit workflow bundle publication"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return std::move(**target);
}

auto bundle_repository::retire(std::string_view name, std::uint64_t version, timestamp retired_at)
    -> std::expected<workflow_bundle, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot retire a workflow bundle in a closed database"));
  }
  auto bounded_version = sqlite_integer(version, "workflow bundle version");
  if (!bounded_version) {
    return std::unexpected(std::move(bounded_version.error()));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin workflow bundle retirement"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto target = read_bundle_by_selector(connection, name, *bounded_version);
  if (!target) {
    return std::unexpected(std::move(target.error()));
  }
  if (!*target) {
    return std::unexpected(error(error_code::not_found, "no workflow bundle is installed under that name and version"));
  }
  auto state = read_admission_state(connection, (**target).id_);
  if (!state) {
    return std::unexpected(std::move(state.error()));
  }
  if (!*state) {
    return std::unexpected(error(error_code::sqlite, "installed workflow bundle has no admission lifecycle row"));
  }
  // Retirement is terminal, so retiring twice is the same answer rather than an
  // error a converging host would have to special-case.
  if (**state != bundle_admission_state::retired) {
    auto retired = write_admission_state(connection, (**target).id_, bundle_admission_state::retired, retired_at);
    if (!retired) {
      return std::unexpected(std::move(retired.error()));
    }
    if (*retired != 1) {
      return std::unexpected(error(error_code::sqlite, "workflow bundle retirement updated no lifecycle row"));
    }
  }
  if (auto committed = transaction.commit("commit workflow bundle retirement"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return std::move(**target);
}

auto bundle_repository::uninstall(std::string_view name, timestamp retired_at) -> std::expected<std::size_t, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot uninstall a workflow bundle in a closed database"));
  }
  if (name.empty()) {
    return std::unexpected(error(error_code::invalid_data, "a workflow bundle name is required"));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin workflow bundle uninstallation"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  // A set-based update, so every version of the name stops admitting new runs at
  // the same instant: there is no window in which one version of an uninstalled
  // workflow is still startable. Nothing is deleted — this drains admission and
  // retains every row that records what already ran.
  statement retire_all;
  if (auto prepared = retire_all.prepare(connection, R"sql(
UPDATE workflow_bundle_lifecycle SET admission_state = 'retired', updated_at = ?1
WHERE bundle_name = ?2 AND admission_state <> 'retired'
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, retire_all.get(), 2, name, "bind uninstalled bundle name"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(retire_all.get(), 1, to_milliseconds(retired_at)) != SQLITE_OK ||
      sqlite3_step(retire_all.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "retire every version of a workflow bundle"));
  }
  const auto retired = sqlite3_changes(connection);
  if (auto committed = transaction.commit("commit workflow bundle uninstallation"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return static_cast<std::size_t>(retired);
}

auto bundle_repository::fail_request(const request_identity& request, const request_failure& failure, timestamp completed_at)
    -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot record a bundle admission failure in a closed database"));
  }
  auto*              connection = _database->native_handle();
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin durable bundle admission failure"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto admitted = admit_engine_request(connection, request, "bundle.start", completed_at);
  if (!admitted) {
    return std::unexpected(std::move(admitted.error()));
  }
  if (admitted->replay_ref_) {
    return std::unexpected(error(error_code::conflict, "request key already has a successful durable outcome"));
  }
  if (auto failed = fail_engine_request(connection, admitted->row_id_, failure, completed_at); !failed) {
    return std::unexpected(std::move(failed.error()));
  }
  if (auto committed = transaction.commit("commit durable bundle admission failure"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return std::unexpected(error(error_code::invalid_state, std::format("{}\n{}", failure.error_code_, failure.error_message_)));
}

auto bundle_repository::replay_start(const request_identity& request) const -> std::expected<std::optional<std::string>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot replay a bundle admission in a closed database"));
  }
  // An identity this malformed was never admitted, so there is nothing here to
  // replay and nothing to classify: the refusal path owns that answer, and this
  // read must not change which error a malformed identity gets.
  if (!valid_request_identity(request)) {
    return std::optional<std::string>{};
  }
  auto recorded = find_request(_database->native_handle(), request);
  if (!recorded) {
    return std::unexpected(std::move(recorded.error()));
  }
  if (!*recorded) {
    return std::optional<std::string>{};
  }
  // Exactly the fence admission applies, so reading ahead of admission never
  // admits an identity admission itself would refuse.
  if ((**recorded).operation_ != "bundle.start" || (**recorded).operation_digest_ != request.operation_digest_) {
    return std::unexpected(error(error_code::conflict, "request key was already used for a different operation"));
  }
  if ((**recorded).status_ != "completed" || !(**recorded).outcome_ref_) {
    return std::optional<std::string>{};
  }
  return std::optional<std::string>(std::move(*(**recorded).outcome_ref_));
}

auto bundle_repository::admission(std::string_view run_id) const -> std::expected<std::optional<bundle_run_admission>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a bundle admission from a closed database"));
  }
  auto*     connection = _database->native_handle();
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT a.run_id, a.bundle_id, a.principal, a.engine_request_id, a.admitted_at, r.request_key
FROM bundle_run_admissions AS a
JOIN engine_requests AS r ON r.id = a.engine_request_id
WHERE a.run_id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind bundle admission run id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<bundle_run_admission>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read bundle run admission"));
  }
  auto id          = required_text(query.get(), 0, "bundle_run_admissions.run_id");
  auto bundle_id   = required_text(query.get(), 1, "bundle_run_admissions.bundle_id");
  auto principal   = required_text(query.get(), 2, "bundle_run_admissions.principal");
  auto request_key = required_text(query.get(), 5, "engine_requests.request_key");
  if (!id || !bundle_id || !principal || !request_key) {
    return std::unexpected(error(error_code::sqlite, "bundle run admission row is malformed"));
  }
  return std::optional<bundle_run_admission>{bundle_run_admission{
      .run_id_            = std::move(*id),
      .bundle_id_         = std::move(*bundle_id),
      .principal_         = std::move(*principal),
      .engine_request_id_ = sqlite3_column_int64(query.get(), 3),
      .request_key_       = std::move(*request_key),
      .admitted_at_       = from_milliseconds(sqlite3_column_int64(query.get(), 4)),
  }};
}

} // namespace centurion::engine::store
