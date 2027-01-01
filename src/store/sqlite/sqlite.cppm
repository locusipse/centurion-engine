/// @file
/// @brief The SQLite layer shared by the engine store and consumer repositories.
///
/// A configured connection (`database`), transactions that nest as savepoints, a statement owner, the bind and column
/// helpers, the store's classified errors, and a checked runner for paired migrations whose version table is named
/// by its owner. Moved from Centurion's `centurion.store` (b98cb4aa); the migrator gained a table name and embedded
/// sources, and the connection is reachable through `native_handle()` instead of `friend` access.
module;

#include <sqlite3.h>

export module centurion.engine.store.sqlite;

import std;
import centurion.engine.error;

namespace centurion::engine::store::sqlite {

/// SQLite synchronous durability applied to store connections.
export enum class durability {
  normal, ///< Sync at critical WAL checkpoints; the local development default.
  full,   ///< Sync every committed transaction for stronger durability.
};

/// Stable classification for store and migration failures.
export enum class error_code {
  invalid_configuration, ///< A connection or migrator option is invalid.
  sqlite,                ///< SQLite rejected an operation.
  io,                    ///< A migration file or directory could not be read.
  invalid_migration,     ///< A migration filename, pair, or script is invalid.
  sequence_gap,          ///< Sequential migration versions contain a gap.
  checksum_mismatch,     ///< An applied migration differs from its source.
  missing_migration,     ///< An applied migration is absent from the source.
  dirty_migration,       ///< The version table records a failed partial migration.
  closed,                ///< An operation requires an open database.
  not_found,             ///< A requested durable record does not exist.
  already_exists,        ///< A unique durable identity or version already exists.
  conflict,              ///< Optimistic state or sequence expectations are stale.
  invalid_state,         ///< A requested state transition is illegal.
  invalid_data,          ///< Durable input violates a schema invariant.
  read_only,             ///< A write was asked of a database opened for reading only.
  schema_older,          ///< A database opened for reading only has a schema older than this program's.
  not_database,          ///< A file read as a database is not a SQLite database.
  not_engine_database,   ///< A SQLite database has no engine schema.
};

/// Classified error returned by the store.
export using error = centurion::engine::error::basic_error<error_code>;

/// Returns the stable name of @p code: its enumerator in lower-case words with underscores, such as `not_found`. A log
/// record or a span carries this instead of the error's message, which can name a database path or a statement.
/// @param code The classification.
/// @return Its name.
export [[nodiscard]] auto code_name(error_code code) noexcept -> std::string_view;

/// Millisecond-resolution UTC time, stored as integer milliseconds since the epoch.
export using timestamp = std::chrono::sys_time<std::chrono::milliseconds>;

/// Configuration applied whenever a database is opened.
export struct options {
  std::filesystem::path     path_{"centurion-engine.db"};    ///< Database path or `:memory:`.
  std::chrono::milliseconds busy_timeout_{5000};             ///< Lock wait before failure.
  durability                durability_{durability::normal}; ///< Sync policy.
  bool                      create_{true};                   ///< Create the database when absent.
  /// Open with SQLite's read-only flag: the file is never created (`create_` is not read) and its journal mode is left as
  /// it is. A writing transaction, and preparing a statement that writes, are refused with `error_code::read_only`; SQL
  /// run directly that writes fails with `error_code::sqlite`. `:memory:` is refused.
  bool read_only_{false};
};

/// Move-only owner of one configured SQLite connection: extended result codes,
/// foreign keys on, WAL journal, the configured busy timeout and durability.
export class database {
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit database(std::unique_ptr<impl> implementation);

public:
  /// Closes the connection if it is still open.
  ~database();
  /// Moves ownership of a connection.
  /// @param other The handle to move from.
  database(database&& other) noexcept;
  /// Replaces this connection with another.
  /// @param other The handle to move from.
  /// @return This handle.
  auto operator=(database&& other) noexcept -> database&;
  database(database const&)                    = delete;
  auto operator=(database const&) -> database& = delete;

  /// Opens and configures a connection.
  /// @param configuration Path, timeout, creation and durability settings.
  /// @return The open database, or a classified error.
  [[nodiscard]] static auto open(options configuration) -> std::expected<database, error>;

  /// Returns whether this handle owns an open connection.
  /// @return `true` while open.
  [[nodiscard]] auto is_open() const noexcept -> bool;

  /// Returns the configured path.
  /// @return The path.
  [[nodiscard]] auto path() const noexcept -> std::filesystem::path const&;

  /// Whether the connection was opened with `options::read_only_`.
  /// @return Whether it was.
  [[nodiscard]] auto read_only() const noexcept -> bool;

  /// Returns the raw connection, for repositories built on this layer. The
  /// handle keeps ownership; do not close it.
  /// @return The connection, or null when closed.
  [[nodiscard]] auto native_handle() const noexcept -> sqlite3*;

  /// Closes the connection explicitly.
  /// @return Success, or a SQLite close error.
  auto close() -> std::expected<void, error>;
};

/// Composition-owned recipe for minting configured connections to one database.
export class database_connection_factory {
  std::filesystem::path                           _database_path;
  std::function<std::expected<database, error>()> _open;

public:
  /// Constructs a factory.
  /// @param database_path The path every minted connection uses.
  /// @param open Opens one configured, independently owned connection.
  database_connection_factory(std::filesystem::path database_path, std::function<std::expected<database, error>()> open)
      : _database_path(std::move(database_path)), _open(std::move(open)) {
  }

  /// Mints one connection.
  /// @return The connection, or an invalid-configuration or store error.
  [[nodiscard]] auto open() const -> std::expected<database, error> {
    if (!_open) {
      return std::unexpected(error(error_code::invalid_configuration, "database connection factory is empty"));
    }
    return _open();
  }

  /// Returns the path shared by every minted connection.
  /// @return The path.
  [[nodiscard]] auto database_path() const noexcept -> std::filesystem::path const& {
    return _database_path;
  }
};

/// Owns one prepared statement and finalizes it on destruction.
export class statement {
  sqlite3_stmt* _value{};

public:
  /// Constructs an empty statement.
  statement() = default;
  /// Finalizes the statement.
  ~statement();
  statement(statement const&)                    = delete;
  auto operator=(statement const&) -> statement& = delete;

  /// Prepares @p sql on @p connection.
  /// @param connection The connection.
  /// @param sql The SQL text.
  /// @return Success, or a SQLite error.
  auto prepare(sqlite3* connection, std::string_view sql) -> std::expected<void, error>;

  /// Returns the prepared statement.
  /// @return The statement handle, or null before `prepare`.
  [[nodiscard]] auto get() const noexcept -> sqlite3_stmt*;
};

/// A writer transaction that composes: on a connection with no open
/// transaction it is `BEGIN IMMEDIATE`; inside one it is a savepoint, so an
/// engine operation called inside a consumer's transaction commits or rolls
/// back with it. Rolls back on destruction unless committed.
export class writer_transaction {
  sqlite3*    _connection{};
  bool        _active{};
  std::string _savepoint;
  std::size_t _mark{}; // actions `after_commit` held when a savepoint began, kept if the savepoint rolls back

public:
  /// Binds the transaction to a connection without starting it.
  /// @param connection The connection.
  explicit writer_transaction(sqlite3* connection);
  /// Rolls back if still active.
  ~writer_transaction();
  writer_transaction(writer_transaction const&)                    = delete;
  auto operator=(writer_transaction const&) -> writer_transaction& = delete;

  /// Starts the transaction, or a savepoint when one is already open.
  /// @param context Text for the error message.
  /// @return Success, or a SQLite error.
  auto begin(std::string_view context) -> std::expected<void, error>;

  /// Commits the transaction, or releases the savepoint.
  /// @param context Text for the error message.
  /// @return Success, or a SQLite error.
  auto commit(std::string_view context) -> std::expected<void, error>;

  /// Returns whether this transaction is a savepoint inside an outer one.
  /// @return `true` when nested.
  [[nodiscard]] auto nested() const noexcept -> bool;
};

/// Builds a `sqlite` error from the connection's last message.
/// @param connection The connection, or null.
/// @param context What was being done.
/// @return The error.
export [[nodiscard]] auto sqlite_error(sqlite3* connection, std::string_view context) -> error;

/// Classifies a constraint failure: unique and primary key as `already_exists`,
/// trigger aborts as `conflict`, check, foreign key and not-null as
/// `invalid_data`, anything else as `sqlite`.
/// @param connection The connection.
/// @param context What was being done.
/// @return The error.
export [[nodiscard]] auto constraint_error(sqlite3* connection, std::string_view context) -> error;

/// Executes one or more SQL statements with no results. A statement that ends the outermost transaction runs the
/// actions `after_commit` queued; with telemetry installed, one that begins a transaction records
/// `engine.store.busy_wait`, and the end of that transaction `engine.store.transaction.duration`.
/// @param connection The connection.
/// @param sql The SQL text.
/// @param context What was being done.
/// @return Success, or a SQLite error.
export auto execute_sql(sqlite3* connection, std::string_view sql, std::string_view context) -> std::expected<void, error>;

/// Runs @p action once the transaction open on @p connection commits, or at once when none is open. A rollback,
/// or rolling back the savepoint it was queued in, drops it. "Commits" means the outermost transaction ends through
/// `execute_sql` or `writer_transaction`, so an action queued inside a consumer's transaction waits for it. Actions
/// run on the committing thread, in the order queued, after the commit succeeded; they must not use the connection.
/// The engine's telemetry is emitted this way.
/// @param connection The connection.
/// @param action What to run.
export auto after_commit(sqlite3* connection, std::function<void()> action) -> void;

/// Rolls back the open transaction, ignoring failure.
/// @param connection The connection.
export auto rollback(sqlite3* connection) noexcept -> void;

/// Binds text to a parameter, copying it.
/// @param connection The connection, for errors.
/// @param target The statement.
/// @param index The 1-based parameter index.
/// @param value The text.
/// @param context What was being done.
/// @return Success, or a SQLite error.
export auto bind_text(sqlite3* connection, sqlite3_stmt* target, int index, std::string_view value, std::string_view context)
    -> std::expected<void, error>;

/// Binds text, or null when empty.
/// @param connection The connection, for errors.
/// @param target The statement.
/// @param index The 1-based parameter index.
/// @param value The optional text.
/// @param context What was being done.
/// @return Success, or a SQLite error.
export auto bind_optional_text(sqlite3* connection, sqlite3_stmt* target, int index, std::optional<std::string> const& value,
                               std::string_view context) -> std::expected<void, error>;

/// Binds a timestamp as milliseconds, or null when empty.
/// @param connection The connection, for errors.
/// @param target The statement.
/// @param index The 1-based parameter index.
/// @param value The optional timestamp.
/// @param context What was being done.
/// @return Success, or a SQLite error.
export auto bind_optional_timestamp(sqlite3* connection, sqlite3_stmt* target, int index, std::optional<timestamp> const& value,
                                    std::string_view context) -> std::expected<void, error>;

/// Converts an unsigned count to SQLite's signed integer range.
/// @param value The value.
/// @param field The field name, for the error.
/// @return The value, or `invalid_data` above `int64_t`'s range.
export [[nodiscard]] auto sqlite_integer(std::uint64_t value, std::string_view field) -> std::expected<std::int64_t, error>;

/// Converts a timestamp to stored milliseconds.
/// @param value The timestamp.
/// @return Milliseconds since the epoch.
export [[nodiscard]] auto to_milliseconds(timestamp value) noexcept -> std::int64_t;

/// Converts stored milliseconds to a timestamp.
/// @param value Milliseconds since the epoch.
/// @return The timestamp.
export [[nodiscard]] auto from_milliseconds(std::int64_t value) noexcept -> timestamp;

/// Reads a non-null text column.
/// @param source The statement on a row.
/// @param column The 0-based column.
/// @param field The field name, for the error.
/// @return The text, or a `sqlite` error when null.
export [[nodiscard]] auto required_text(sqlite3_stmt* source, int column, std::string_view field)
    -> std::expected<std::string, error>;

/// Reads a nullable text column.
/// @param source The statement on a row.
/// @param column The 0-based column.
/// @return The text, or empty when null.
export [[nodiscard]] auto optional_text(sqlite3_stmt* source, int column) -> std::optional<std::string>;

/// Reads a nullable millisecond timestamp column.
/// @param row The statement on a row.
/// @param column The 0-based column.
/// @return The timestamp, or empty when null.
export [[nodiscard]] auto column_timestamp(sqlite3_stmt* row, int column) -> std::optional<timestamp>;

/// Returns whether @p value is well-formed UTF-8 (no overlong forms or surrogates).
/// @param value The bytes.
/// @return Whether they are valid UTF-8.
export [[nodiscard]] auto valid_utf8(std::string_view value) noexcept -> bool;

/// Returns whether @p value is a lowercase hexadecimal digit.
/// @param value The character.
/// @return Whether it is `0`-`9` or `a`-`f`.
export [[nodiscard]] constexpr auto is_lower_hex(char value) noexcept -> bool {
  return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

/// Returns whether @p value is a canonical lowercase UUIDv7.
/// @param value The text.
/// @return Whether it is a canonical UUIDv7.
export [[nodiscard]] constexpr auto is_canonical_uuid_v7(std::string_view value) noexcept -> bool {
  if (value.size() != 36U || value[8] != '-' || value[13] != '-' || value[14] != '7' || value[18] != '-' ||
      (value[19] != '8' && value[19] != '9' && value[19] != 'a' && value[19] != 'b') || value[23] != '-') {
    return false;
  }
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (index == 8U || index == 13U || index == 18U || index == 23U) {
      continue;
    }
    if (!is_lower_hex(value[index])) {
      return false;
    }
  }
  return true;
}

/// One migration script, for a migrator built from embedded sources.
export struct migration_file {
  std::string_view name_; ///< `NNNN_name.up.sql` or `NNNN_name.down.sql`.
  std::string_view sql_;  ///< The script.
};

/// Application state of one migration.
export struct migration_status {
  std::int64_t version_;     ///< Positive sequential version.
  std::string  description_; ///< The name, with underscores as spaces.
  bool         applied_;     ///< Whether the version table records it.
};

/// The version table a consumer's migrations used before this layer existed
/// (Centurion's, written by SQLx).
export inline constexpr std::string_view sqlx_migrations_table = "_sqlx_migrations";

/// A checked runner for paired, sequential migrations (`NNNN_name.up.sql` and
/// `.down.sql`). Each set of migrations records itself in its own version
/// table, so the engine's series and a consumer's share one database file.
/// Each migration runs in one transaction, and foreign keys are
/// checked across the whole file before it commits.
export class migrator {
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit migrator(std::unique_ptr<impl> implementation);

public:
  /// Releases the loaded migrations.
  ~migrator();
  /// Moves a loaded set.
  /// @param other The set to move from.
  migrator(migrator&& other) noexcept;
  /// Replaces this set with another.
  /// @param other The set to move from.
  /// @return This migrator.
  auto operator=(migrator&& other) noexcept -> migrator&;
  migrator(migrator const&)                    = delete;
  auto operator=(migrator const&) -> migrator& = delete;

  /// Loads and validates migrations from a directory.
  /// @param source The directory.
  /// @param table The version table, a plain SQL identifier.
  /// @return The migrator, or a classified source error.
  [[nodiscard]] static auto load(std::filesystem::path source, std::string table = std::string{sqlx_migrations_table})
      -> std::expected<migrator, error>;

  /// Builds and validates migrations from embedded scripts.
  /// @param files The scripts, in any order.
  /// @param label A name for the source, returned by `source()`.
  /// @param table The version table, a plain SQL identifier.
  /// @return The migrator, or a classified source error.
  [[nodiscard]] static auto from_files(std::span<migration_file const> files, std::string label, std::string table)
      -> std::expected<migrator, error>;

  /// Applies every pending migration in ascending order.
  /// @param target The open database.
  /// @return How many were applied, or an error.
  auto run(database& target) const -> std::expected<std::size_t, error>;

  /// Reverts the latest applied migration.
  /// @param target The open database.
  /// @return The reverted version, empty when none is applied, or an error.
  auto revert(database& target) const -> std::expected<std::optional<std::int64_t>, error>;

  /// Compares the loaded migrations with the version table.
  /// @param target The open database.
  /// @return Each migration's state, or a consistency error.
  [[nodiscard]] auto status(database& target) const -> std::expected<std::vector<migration_status>, error>;

  /// Returns the source directory, or the label of embedded sources.
  /// @return The source.
  [[nodiscard]] auto source() const noexcept -> std::filesystem::path const&;

  /// Returns the version table's name.
  /// @return The table name.
  [[nodiscard]] auto table() const noexcept -> std::string_view;
};

} // namespace centurion::engine::store::sqlite
