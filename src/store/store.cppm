/// @file
/// @brief The engine's durable store: its schema and its repositories.
///
/// Re-exports the SQLite layer (`centurion.engine.store.sqlite`) and its vocabulary under
/// `centurion::engine::store`. The engine's schema is its own migration series, embedded in the library and
/// recorded in `_engine_migrations`, so it shares a database file with a consumer's own series (ADR-0005).
export module centurion.engine.store;

export import :api;

import std;

namespace centurion::engine::store {

/// The version table that records the engine's own migrations.
export inline constexpr std::string_view migrations_table = "_engine_migrations";

/// The embedded engine migration scripts (generated from `migrations/`).
/// @return One entry per `.up.sql` and `.down.sql` file.
export [[nodiscard]] auto embedded_migration_files() -> std::vector<sqlite::migration_file>;

/// Builds the migrator for the engine's schema from the embedded scripts.
/// @return The migrator, or an error if the embedded scripts are malformed.
export [[nodiscard]] auto engine_migrations() -> std::expected<migrator, error>;

/// The policy and budget snapshots a root run gets when its admission names
/// none: bounded defaults, as canonical JSON with a matching fingerprint.
/// @return The policy snapshot and the budget snapshot.
export [[nodiscard]] auto default_admission_snapshots() -> std::pair<std::string_view, std::string_view>;

/// Applies every pending engine migration to @p target.
/// @param target The open database.
/// @return How many migrations were applied, or an error.
export auto migrate(database& target) -> std::expected<std::size_t, error>;

} // namespace centurion::engine::store
