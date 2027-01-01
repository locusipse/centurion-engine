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

/// A run as a database file holds it, read by `runs_in_file`.
export struct file_run {
  std::string               id_;          ///< The run's id.
  std::string               root_run_id_; ///< The root of its tree; its own id for a root run.
  std::string               workflow_;    ///< The name of its workflow definition; empty when the file lacks it.
  std::uint64_t             version_{};   ///< The version of that definition; 0 when the file lacks it.
  std::optional<run_status> status_;      ///< Its status; empty for one this engine does not know, which counts as not ended.
  std::string               status_name_; ///< The status as the file holds it.
  std::vector<std::string>  principals_;  ///< Its owners' principals, the first owner's first; empty for a run without one.
};

/// How the name of a folder begins that `runs_in_file` makes in the temporary directory for its copy.
export inline constexpr std::string_view file_copy_prefix = "centurion-engine-runs-";

/// Lists the runs in the database file @p database, of every principal: it checks no principal, and is for a caller that
/// may read the file itself. It needs no runtime or daemon, reads every schema of this program and older without
/// migrating, and writes and makes nothing beside the file: no log, shared memory or lock file, and it takes none of the
/// engine's locks.
///
/// A file with no `-wal` or `-journal` beside it is read in place, as a file that does not change. One with either is
/// read from a copy of the file and that log, so the caller passes the database itself and makes no copy of its own. A
/// link is followed first: the log is the one beside the file it leads to. The copy is made in a new folder of the
/// temporary directory (`TMPDIR`), open to its owner only and named `centurion-engine-runs-` and six characters, and is
/// removed as soon as SQLite has it open, before a row is read. A process killed while it copies leaves that folder,
/// which holds the whole database: remove it. A file that a writer changes during the read is not answered from: stop
/// its writers, or call again.
///
/// A log or journal is absent only when there is no entry of its name: a link to nowhere, a folder, a pipe or a file that
/// cannot be looked at is an error. A log that is there is taken to be the file's own, as SQLite takes it, and nothing in
/// a database says that it had one. So a database copied or linked without its log, or with a log that was cut short,
/// gives an older list, and one left beside a log that is not its own gives the list of the pair; neither can be told
/// apart from a right answer. Move, copy or replace a database together with its log.
///
/// Do not call it in a process that has the same database open: it opens and closes the file itself, which drops the
/// locks SQLite holds on it in that process.
/// @param database The database file.
/// @param filter Which runs: `live_only_` for those that haven't ended, `status_` for one status. Default: every run.
/// @return The runs, oldest first, or the error: `not_found` when there is no file; `not_database` when it is not a
///         SQLite database; `not_engine_database` when it is one without the engine's schema, an empty file too;
///         `missing_migration` when its schema is newer than this program's; `conflict` when it changed while it was
///         read; `io` when it cannot be read, a damaged one too, and when no copy can be made.
export [[nodiscard]] auto runs_in_file(std::filesystem::path const& database, run_filter const& filter = {})
    -> std::expected<std::vector<file_run>, error>;

} // namespace centurion::engine::store
