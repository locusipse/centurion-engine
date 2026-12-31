/// @file
/// @brief The engine's durable store: its schema and its repositories.
///
/// Re-exports the SQLite layer (`centurion.engine.store.sqlite`) and its vocabulary under
/// `centurion::engine::store`. The engine's schema is its own migration series, embedded in the library and
/// recorded in `_engine_migrations`, so it shares a database file with a consumer's own series.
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

/// Where one admission value came from, recorded as its provenance in the run's policy snapshot.
export enum class admission_source : std::uint8_t {
  defaults,   ///< The engine's compiled default.
  profile,    ///< The runtime's own default for the runs it starts.
  invocation, ///< The request that started the run.
};

/// One budget value and where it came from.
export struct admission_value {
  std::uint64_t    amount_{};                           ///< The value: bytes, a count, or milliseconds.
  admission_source source_{admission_source::defaults}; ///< Its provenance.
};

/// A root run's resource budget, value by value. The defaults are the engine's compiled ones.
export struct admission_budget {
  admission_value input_bytes_{.amount_ = 1048576};         ///< Canonical input bytes, 1 to 1 GiB.
  admission_value result_bytes_{.amount_ = 1048576};        ///< Canonical result bytes, 1 to 1 GiB.
  admission_value evidence_bytes_{.amount_ = 1048576};      ///< Canonical evidence bytes, 1 to 1 GiB.
  admission_value activity_concurrency_{.amount_ = 4};      ///< Live attempts, 1 to 65,536.
  admission_value attempt_ceiling_{.amount_ = 16};          ///< Admitted attempts, 1 to 65,536.
  admission_value run_deadline_ms_{.amount_ = 30 * 60'000}; ///< Admission deadline after creation, 1 ms to 24 h.
};

/// Builds the canonical policy and budget snapshots for a root run with @p budget, with the fingerprint and
/// provenance the store validates. The policy's own times are the compiled defaults.
/// @param budget The budget.
/// @return The policy snapshot and the budget snapshot; a value outside its bounds is refused by `create_run`.
export [[nodiscard]] auto admission_snapshots(admission_budget const& budget) -> std::pair<std::string, std::string>;

/// The newest of the engine's migrations this program knows: the schema it reads and writes.
/// @return The version.
export [[nodiscard]] auto schema_version() -> std::uint64_t;

/// Applies every pending engine migration to @p target. With one pending and another process holding the database's
/// daemon lock (`<database>.serve.lock`), it applies nothing: stop that daemon first. A daemon takes its lock before
/// it opens its database, and so migrates its own. Programs may call this at once; each migration is applied once.
/// @param target The open database.
/// @return How many migrations this call applied, `conflict` when another process's daemon serves the database,
///         `read_only` for a database opened for reading only, which takes and makes no lock, or another error.
export auto migrate(database& target) -> std::expected<std::size_t, error>;

/// Says whether @p target has the schema of this program, and changes nothing, so it suits a database opened for reading
/// only.
/// @param target The open database.
/// @return Success; `schema_older` when a migration is not applied, also in a database that has none; the migrator's error
///         for a schema this program does not know.
export auto check_schema(database& target) -> std::expected<void, error>;

} // namespace centurion::engine::store
