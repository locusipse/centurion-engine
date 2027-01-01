/// @file
/// @brief Implements the SQLite connection, transactions, helpers and the migration runner.
module;

#include <sqlite3.h>

module centurion.engine.store.sqlite;

import std;
import centurion.engine.crypto;
import centurion.engine.telemetry;

namespace centurion::engine::store::sqlite {

auto code_name(error_code code) noexcept -> std::string_view {
  switch (code) {
  case error_code::invalid_configuration:
    return "invalid_configuration";
  case error_code::sqlite:
    return "sqlite";
  case error_code::io:
    return "io";
  case error_code::invalid_migration:
    return "invalid_migration";
  case error_code::sequence_gap:
    return "sequence_gap";
  case error_code::checksum_mismatch:
    return "checksum_mismatch";
  case error_code::missing_migration:
    return "missing_migration";
  case error_code::dirty_migration:
    return "dirty_migration";
  case error_code::closed:
    return "closed";
  case error_code::not_found:
    return "not_found";
  case error_code::already_exists:
    return "already_exists";
  case error_code::conflict:
    return "conflict";
  case error_code::invalid_state:
    return "invalid_state";
  case error_code::invalid_data:
    return "invalid_data";
  case error_code::read_only:
    return "read_only";
  case error_code::schema_older:
    return "schema_older";
  case error_code::not_database:
    return "not_database";
  case error_code::not_engine_database:
    return "not_engine_database";
  }
  return "unknown";
}

namespace {

struct loaded_migration {
  std::int64_t              version_;
  std::string               description_;
  std::string               up_sql_;
  std::string               down_sql_;
  std::array<std::byte, 48> checksum_;
};

struct applied_migration {
  std::int64_t           version_;
  bool                   success_;
  std::vector<std::byte> checksum_;
};

struct parsed_filename {
  std::int64_t version_;
  std::string  description_;
  bool         is_up_;
};

auto read_file(std::filesystem::path const& path) -> std::expected<std::string, error> {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return std::unexpected(error(error_code::io, std::format("cannot read migration {}", path.string())));
  }
  std::string contents(std::istreambuf_iterator<char>(stream), {});
  if (stream.bad()) {
    return std::unexpected(error(error_code::io, std::format("failed while reading migration {}", path.string())));
  }
  return contents;
}

auto parse_filename(std::string_view filename) -> std::expected<parsed_filename, error> {
  constexpr std::string_view up_suffix   = ".up.sql";
  constexpr std::string_view down_suffix = ".down.sql";

  bool             is_up  = false;
  std::string_view suffix = down_suffix;
  if (filename.ends_with(up_suffix)) {
    is_up  = true;
    suffix = up_suffix;
  } else if (!filename.ends_with(down_suffix)) {
    return std::unexpected(error(error_code::invalid_migration, std::format("unsupported migration filename {}", filename)));
  }

  auto const separator = filename.find('_');
  if (separator == std::string_view::npos || separator < 4U || separator + 1U >= filename.size() - suffix.size()) {
    return std::unexpected(
        error(error_code::invalid_migration, std::format("migration {} must match NNNN_name.{{up,down}}.sql", filename)));
  }

  std::int64_t version             = 0;
  auto const*  begin               = filename.data();
  auto const*  end                 = begin + separator;
  auto const [parsed, parse_error] = std::from_chars(begin, end, version);
  if (parse_error != std::errc{} || parsed != end || version <= 0) {
    return std::unexpected(error(error_code::invalid_migration, std::format("migration {} has an invalid version", filename)));
  }
  return parsed_filename{
      .version_     = version,
      .description_ = std::string{filename.substr(separator + 1U, filename.size() - separator - 1U - suffix.size())},
      .is_up_       = is_up,
  };
}

// A version table name goes into SQL text, so it must be a plain identifier.
auto valid_table_name(std::string_view table) -> bool {
  if (table.empty() || table.size() > 64U || std::isdigit(static_cast<unsigned char>(table.front())) != 0) {
    return false;
  }
  return std::ranges::all_of(
      table, [](char character) { return std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_'; });
}

// Whether the main database has no file behind it: `:memory:`, a shared-cache memory URI, or a
// memdb VFS name. SQLite reports no file name for these, and they cannot be in WAL mode.
auto in_memory(sqlite3* connection) -> bool {
  auto const* file = sqlite3_db_filename(connection, "main");
  return file == nullptr || *file == '\0';
}

// Changing the journal mode answers `SQLITE_BUSY` at once, without the busy handler, when another connection is
// changing it too, as programs that create one database at the same moment do: so it is retried for the busy timeout.
auto configure_journal(sqlite3* connection, std::chrono::milliseconds patience) -> std::expected<void, error> {
  statement journal;
  if (auto prepared = journal.prepare(connection, "PRAGMA journal_mode = WAL"); !prepared) {
    return prepared;
  }
  auto const deadline = std::chrono::steady_clock::now() + patience;
  auto       result   = sqlite3_step(journal.get());
  while ((result & 0xff) == SQLITE_BUSY && std::chrono::steady_clock::now() < deadline) {
    sqlite3_reset(journal.get());
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
    result = sqlite3_step(journal.get());
  }
  if (result != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "enable WAL journal mode"));
  }
  auto const* mode = reinterpret_cast<char const*>(sqlite3_column_text(journal.get(), 0));
  if (mode == nullptr || (!in_memory(connection) && std::string_view(mode) != "wal")) {
    return std::unexpected(error(error_code::sqlite, "SQLite did not enter WAL journal mode"));
  }
  return {};
}

auto ensure_version_table(sqlite3* connection, std::string_view table) -> std::expected<void, error> {
  return execute_sql(connection,
                     std::format(R"sql(
CREATE TABLE IF NOT EXISTS {} (
    version BIGINT PRIMARY KEY,
    description TEXT NOT NULL,
    installed_on TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
    success BOOLEAN NOT NULL,
    checksum BLOB NOT NULL,
    execution_time BIGINT NOT NULL
);
)sql",
                                 table),
                     std::format("create migration version table {}", table));
}

auto read_applied(sqlite3* connection, std::string_view table) -> std::expected<std::vector<applied_migration>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, std::format("SELECT version, success, checksum FROM {} ORDER BY version", table));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }

  std::vector<applied_migration> applied;
  while (true) {
    auto const result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, std::format("read migration versions from {}", table)));
    }
    auto const* checksum      = static_cast<std::byte const*>(sqlite3_column_blob(query.get(), 2));
    auto const  checksum_size = sqlite3_column_bytes(query.get(), 2);
    if (checksum == nullptr || checksum_size < 0) {
      return std::unexpected(error(error_code::sqlite, std::format("{} contains a null checksum", table)));
    }
    applied.push_back(applied_migration{
        .version_  = sqlite3_column_int64(query.get(), 0),
        .success_  = sqlite3_column_int(query.get(), 1) != 0,
        .checksum_ = std::vector<std::byte>(checksum, checksum + checksum_size),
    });
  }
  return applied;
}

auto find_migration(std::vector<loaded_migration> const& migrations, std::int64_t version) -> loaded_migration const* {
  auto const iterator = std::ranges::find(migrations, version, &loaded_migration::version_);
  return iterator == migrations.end() ? nullptr : std::addressof(*iterator);
}

auto validate_applied(std::vector<loaded_migration> const& migrations, std::vector<applied_migration> const& applied)
    -> std::expected<void, error> {
  for (auto const& record : applied) {
    if (!record.success_) {
      return std::unexpected(
          error(error_code::dirty_migration, std::format("migration {} is recorded as partially applied", record.version_)));
    }
    auto const* migration = find_migration(migrations, record.version_);
    if (migration == nullptr) {
      return std::unexpected(
          error(error_code::missing_migration, std::format("applied migration {} is missing from the source", record.version_)));
    }
    if (record.checksum_.size() != migration->checksum_.size() || !std::ranges::equal(record.checksum_, migration->checksum_)) {
      return std::unexpected(error(error_code::checksum_mismatch,
                                   std::format("applied migration {} has a different SHA-384 checksum", record.version_)));
    }
  }
  return {};
}

auto record_applied(sqlite3* connection, std::string_view table, loaded_migration const& migration)
    -> std::expected<void, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, std::format("INSERT INTO {} "
                                                             "(version, description, success, checksum, execution_time) "
                                                             "VALUES (?1, ?2, TRUE, ?3, -1)",
                                                             table));
      !prepared) {
    return prepared;
  }
  auto* value = insert.get();
  if (sqlite3_bind_int64(value, 1, migration.version_) != SQLITE_OK ||
      sqlite3_bind_text(value, 2, migration.description_.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK ||
      sqlite3_bind_blob(value, 3, migration.checksum_.data(), static_cast<int>(migration.checksum_.size()), SQLITE_TRANSIENT) !=
          SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind migration version"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "record migration version"));
  }
  return {};
}

auto update_execution_time(sqlite3* connection, std::string_view table, std::int64_t version, std::chrono::nanoseconds elapsed)
    -> std::expected<void, error> {
  statement update;
  if (auto prepared = update.prepare(connection, std::format("UPDATE {} SET execution_time = ?1 WHERE version = ?2", table));
      !prepared) {
    return prepared;
  }
  if (sqlite3_bind_int64(update.get(), 1, elapsed.count()) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 2, version) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "update migration execution time"));
  }
  return {};
}

// Checks foreign keys across the whole file, consumer tables included, so a
// migration that rebuilds a table cannot strand rows that reference it.
auto finalize_migration_foreign_keys(sqlite3* connection, std::string_view context) -> std::expected<void, error> {
  statement check;
  if (auto prepared = check.prepare(connection, "PRAGMA foreign_key_check"); !prepared) {
    return prepared;
  }
  auto const result = sqlite3_step(check.get());
  if (result == SQLITE_ROW) {
    auto const* table  = reinterpret_cast<char const*>(sqlite3_column_text(check.get(), 0));
    auto const* parent = reinterpret_cast<char const*>(sqlite3_column_text(check.get(), 2));
    return std::unexpected(error(error_code::invalid_migration,
                                 std::format("{} leaves an invalid foreign key from {} to {}", context,
                                             table == nullptr ? "<unknown>" : table, parent == nullptr ? "<unknown>" : parent)));
  }
  if (result != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, std::format("validate foreign keys after {}", context)));
  }
  return execute_sql(connection, "PRAGMA defer_foreign_keys = OFF",
                     std::format("clear transient deferred foreign keys after {}", context));
}

// Applies @p migration, and answers `false` when another connection applied it first.
auto apply_one(sqlite3* connection, std::string_view table, loaded_migration const& migration) -> std::expected<bool, error> {
  auto const started = std::chrono::steady_clock::now();
  if (auto result = execute_sql(connection, "BEGIN IMMEDIATE", "begin migration transaction"); !result) {
    return std::unexpected(std::move(result.error()));
  }
  auto fail = [connection](std::expected<void, error> result) -> std::expected<bool, error> {
    rollback(connection);
    return std::unexpected(std::move(result.error()));
  };
  // Read again under the write lock: what was pending a moment ago may have been applied since.
  auto applied = read_applied(connection, table);
  if (!applied) {
    return fail(std::unexpected(std::move(applied.error())));
  }
  if (std::ranges::find(*applied, migration.version_, &applied_migration::version_) != applied->end()) {
    rollback(connection);
    return false;
  }
  if (auto result = execute_sql(connection, migration.up_sql_, std::format("execute migration {}", migration.version_));
      !result) {
    return fail(std::move(result));
  }
  if (auto result = finalize_migration_foreign_keys(connection, std::format("migration {}", migration.version_)); !result) {
    return fail(std::move(result));
  }
  if (auto result = record_applied(connection, table, migration); !result) {
    return fail(std::move(result));
  }
  if (auto result = execute_sql(connection, "COMMIT", "commit migration transaction"); !result) {
    return fail(std::move(result));
  }
  return update_execution_time(connection, table, migration.version_,
                               std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started))
      .transform([] { return true; });
}

auto revert_one(sqlite3* connection, std::string_view table, loaded_migration const& migration) -> std::expected<void, error> {
  if (auto result = execute_sql(connection, "BEGIN IMMEDIATE", "begin revert transaction"); !result) {
    return result;
  }
  auto fail = [connection](std::expected<void, error> result) {
    rollback(connection);
    return result;
  };
  if (auto result = execute_sql(connection, migration.down_sql_, std::format("revert migration {}", migration.version_));
      !result) {
    return fail(std::move(result));
  }
  if (auto result = finalize_migration_foreign_keys(connection, std::format("migration {} revert", migration.version_));
      !result) {
    return fail(std::move(result));
  }
  statement remove;
  if (auto prepared = remove.prepare(connection, std::format("DELETE FROM {} WHERE version = ?1", table)); !prepared) {
    return fail(std::move(prepared));
  }
  if (sqlite3_bind_int64(remove.get(), 1, migration.version_) != SQLITE_OK || sqlite3_step(remove.get()) != SQLITE_DONE) {
    return fail(std::unexpected(sqlite_error(connection, "delete migration version")));
  }
  if (auto result = execute_sql(connection, "COMMIT", "commit revert transaction"); !result) {
    return fail(std::move(result));
  }
  return {};
}

// A loaded script pair, before sequencing.
struct script_pair {
  std::string                description_;
  std::optional<std::string> up_sql_;
  std::optional<std::string> down_sql_;
};

auto add_script(std::map<std::int64_t, script_pair>& pairs, std::string_view filename, std::string sql)
    -> std::expected<void, error> {
  auto parsed = parse_filename(filename);
  if (!parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  auto& pair = pairs[parsed->version_];
  if (!pair.description_.empty() && pair.description_ != parsed->description_) {
    return std::unexpected(
        error(error_code::invalid_migration, std::format("migration {} uses different up/down descriptions", parsed->version_)));
  }
  pair.description_ = std::move(parsed->description_);
  auto& direction   = parsed->is_up_ ? pair.up_sql_ : pair.down_sql_;
  if (direction) {
    return std::unexpected(
        error(error_code::invalid_migration, std::format("migration {} has duplicate files", parsed->version_)));
  }
  direction = std::move(sql);
  return {};
}

auto sequence(std::map<std::int64_t, script_pair>& pairs) -> std::expected<std::vector<loaded_migration>, error> {
  std::vector<loaded_migration> migrations;
  std::int64_t                  expected_version = 1;
  for (auto& [version, pair] : pairs) {
    if (version != expected_version) {
      return std::unexpected(
          error(error_code::sequence_gap, std::format("expected migration version {}, found {}", expected_version, version)));
    }
    if (!pair.up_sql_ || !pair.down_sql_) {
      return std::unexpected(
          error(error_code::invalid_migration, std::format("migration {} must have matching up and down files", version)));
    }
    if (pair.up_sql_->starts_with("-- no-transaction") || pair.down_sql_->starts_with("-- no-transaction")) {
      return std::unexpected(
          error(error_code::invalid_migration, std::format("migration {} opts out of required transactions", version)));
    }
    auto description = pair.description_;
    std::ranges::replace(description, '_', ' ');
    auto const checksum = crypto::sha384(*pair.up_sql_);
    migrations.push_back(loaded_migration{
        .version_     = version,
        .description_ = std::move(description),
        .up_sql_      = std::move(*pair.up_sql_),
        .down_sql_    = std::move(*pair.down_sql_),
        .checksum_    = checksum,
    });
    ++expected_version;
  }
  return migrations;
}

} // namespace

// ---------------------------------------------------------------------------
// helpers

auto sqlite_error(sqlite3* connection, std::string_view context) -> error {
  auto const* message = connection == nullptr ? "unknown SQLite error" : sqlite3_errmsg(connection);
  return error(error_code::sqlite, std::format("{}: {}", context, message));
}

auto constraint_error(sqlite3* connection, std::string_view context) -> error {
  switch (sqlite3_extended_errcode(connection)) {
  case SQLITE_CONSTRAINT_PRIMARYKEY:
  case SQLITE_CONSTRAINT_UNIQUE:
    return error(error_code::already_exists, std::format("{}: {}", context, sqlite3_errmsg(connection)));
  case SQLITE_CONSTRAINT_TRIGGER:
    return error(error_code::conflict, std::format("{}: {}", context, sqlite3_errmsg(connection)));
  case SQLITE_CONSTRAINT_CHECK:
  case SQLITE_CONSTRAINT_FOREIGNKEY:
  case SQLITE_CONSTRAINT_NOTNULL:
    return error(error_code::invalid_data, std::format("{}: {}", context, sqlite3_errmsg(connection)));
  default:
    return sqlite_error(connection, context);
  }
}

// ---------------------------------------------------------------------------
// after_commit and the store's telemetry

namespace {

using commit_steady = std::chrono::steady_clock;

// What one connection holds between a transaction's start and its end.
struct commit_state {
  std::vector<std::function<void()>>       pending_;  // actions to run when the outermost transaction commits
  std::optional<commit_steady::time_point> began_;    // when a watched transaction began
  bool                                     hooked_{}; // the rollback hook is installed
};

auto commit_states_mutex() -> std::mutex& {
  static std::mutex value;
  return value;
}

auto commit_states() -> std::unordered_map<sqlite3*, commit_state>& {
  static std::unordered_map<sqlite3*, commit_state> value;
  return value;
}

auto milliseconds_since(commit_steady::time_point since) -> double {
  return std::chrono::duration<double, std::milli>(commit_steady::now() - since).count();
}

auto record_transaction(commit_steady::time_point began, std::string_view outcome) -> void {
  telemetry::emit(telemetry::metric_point{.name_       = "engine.store.transaction.duration",
                                          .unit_       = "ms",
                                          .instrument_ = telemetry::instrument::histogram,
                                          .value_      = milliseconds_since(began),
                                          .attributes_ = {{.key_ = "outcome", .value_ = std::string{outcome}}},
                                          .time_       = std::chrono::system_clock::now()});
}

// SQLite calls this for every rollback of a transaction, explicit or automatic; not for a savepoint's.
auto on_rollback(void* connection) -> void {
  auto began = std::optional<commit_steady::time_point>{};
  {
    std::scoped_lock const lock{commit_states_mutex()};
    auto const             found = commit_states().find(static_cast<sqlite3*>(connection));
    if (found == commit_states().end()) {
      return;
    }
    found->second.pending_.clear();
    began = std::exchange(found->second.began_, std::nullopt);
  }
  if (began) {
    record_transaction(*began, "rollback");
  }
}

// Under the lock: the connection's state, with the rollback hook installed.
auto hooked_state(sqlite3* connection) -> commit_state& {
  auto& state = commit_states()[connection];
  if (!state.hooked_) {
    sqlite3_rollback_hook(connection, on_rollback, connection);
    state.hooked_ = true;
  }
  return state;
}

auto transaction_began(sqlite3* connection, commit_steady::time_point started) -> void {
  {
    std::scoped_lock const lock{commit_states_mutex()};
    hooked_state(connection).began_ = commit_steady::now();
  }
  telemetry::emit(telemetry::metric_point{.name_       = "engine.store.busy_wait",
                                          .unit_       = "ms",
                                          .instrument_ = telemetry::instrument::histogram,
                                          .value_      = milliseconds_since(started),
                                          .attributes_ = {},
                                          .time_       = std::chrono::system_clock::now()});
}

// The outermost transaction ended and was not rolled back: it committed.
auto transaction_ended(sqlite3* connection) -> void {
  auto ready = std::vector<std::function<void()>>{};
  auto began = std::optional<commit_steady::time_point>{};
  {
    std::scoped_lock const lock{commit_states_mutex()};
    auto const             found = commit_states().find(connection);
    if (found == commit_states().end()) {
      return;
    }
    ready = std::exchange(found->second.pending_, {});
    began = std::exchange(found->second.began_, std::nullopt);
  }
  for (auto& action : ready) {
    action();
  }
  if (began) {
    record_transaction(*began, "commit");
  }
}

auto pending_count(sqlite3* connection) -> std::size_t {
  std::scoped_lock const lock{commit_states_mutex()};
  auto const             found = commit_states().find(connection);
  return found == commit_states().end() ? 0 : found->second.pending_.size();
}

auto discard_pending_after(sqlite3* connection, std::size_t mark) -> void {
  std::scoped_lock const lock{commit_states_mutex()};
  if (auto const found = commit_states().find(connection);
      found != commit_states().end() && found->second.pending_.size() > mark) {
    found->second.pending_.resize(mark);
  }
}

auto forget_connection(sqlite3* connection) -> void {
  std::scoped_lock const lock{commit_states_mutex()};
  commit_states().erase(connection);
}

} // namespace

namespace {

// Marks a connection opened with `options::read_only_`. SQLite's own `sqlite3_db_readonly` also answers for a file the
// process may not write, which is not this.
constexpr auto const* reading_only_mark = "centurion-engine:read-only";

auto reading_only(sqlite3* connection) noexcept -> bool {
  return sqlite3_get_clientdata(connection, reading_only_mark) != nullptr;
}

auto write_refused(std::string_view context) -> error {
  return error(error_code::read_only, std::format("{}: the database is open for reading only", context));
}

} // namespace

auto after_commit(sqlite3* connection, std::function<void()> action) -> void {
  if (sqlite3_get_autocommit(connection) != 0) {
    action();
    return;
  }
  std::scoped_lock const lock{commit_states_mutex()};
  hooked_state(connection).pending_.push_back(std::move(action));
}

auto execute_sql(sqlite3* connection, std::string_view sql, std::string_view context) -> std::expected<void, error> {
  // Every writing transaction of the store begins so: refused here, before any of it runs.
  if (sql.starts_with("BEGIN IMMEDIATE") && reading_only(connection)) {
    return std::unexpected(write_refused(context));
  }
  std::string const terminated_sql(sql);
  auto const        watched = telemetry::installed() && sqlite3_get_autocommit(connection) != 0;
  auto const        started = watched ? commit_steady::now() : commit_steady::time_point{};
  char*             message = nullptr;
  auto const        result  = sqlite3_exec(connection, terminated_sql.c_str(), nullptr, nullptr, &message);
  if (result == SQLITE_OK) {
    if (sqlite3_get_autocommit(connection) != 0) {
      transaction_ended(connection);
    } else if (watched) {
      transaction_began(connection, started);
    }
    return {};
  }
  std::string diagnostic = message == nullptr ? sqlite3_errmsg(connection) : message;
  sqlite3_free(message);
  return std::unexpected(error(error_code::sqlite, std::format("{}: {}", context, diagnostic)));
}

auto rollback(sqlite3* connection) noexcept -> void {
  sqlite3_exec(connection, "ROLLBACK", nullptr, nullptr, nullptr);
}

auto bind_text(sqlite3* connection, sqlite3_stmt* target, int index, std::string_view value, std::string_view context)
    -> std::expected<void, error> {
  if (sqlite3_bind_text64(target, index, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, context));
  }
  return {};
}

auto bind_optional_text(sqlite3* connection, sqlite3_stmt* target, int index, std::optional<std::string> const& value,
                        std::string_view context) -> std::expected<void, error> {
  if (value) {
    return bind_text(connection, target, index, *value, context);
  }
  if (sqlite3_bind_null(target, index) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, context));
  }
  return {};
}

auto bind_optional_timestamp(sqlite3* connection, sqlite3_stmt* target, int index, std::optional<timestamp> const& value,
                             std::string_view context) -> std::expected<void, error> {
  auto const result = value ? sqlite3_bind_int64(target, index, to_milliseconds(*value)) : sqlite3_bind_null(target, index);
  if (result != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, context));
  }
  return {};
}

auto sqlite_integer(std::uint64_t value, std::string_view field) -> std::expected<std::int64_t, error> {
  if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return std::unexpected(error(error_code::invalid_data, std::format("{} exceeds SQLite integer range", field)));
  }
  return static_cast<std::int64_t>(value);
}

auto to_milliseconds(timestamp value) noexcept -> std::int64_t {
  return value.time_since_epoch().count();
}

auto from_milliseconds(std::int64_t value) noexcept -> timestamp {
  return timestamp(std::chrono::milliseconds(value));
}

auto required_text(sqlite3_stmt* source, int column, std::string_view field) -> std::expected<std::string, error> {
  auto const* value = reinterpret_cast<char const*>(sqlite3_column_text(source, column));
  if (value == nullptr) {
    return std::unexpected(error(error_code::sqlite, std::format("{} unexpectedly contains NULL", field)));
  }
  return std::string(value, static_cast<std::size_t>(sqlite3_column_bytes(source, column)));
}

auto optional_text(sqlite3_stmt* source, int column) -> std::optional<std::string> {
  if (sqlite3_column_type(source, column) == SQLITE_NULL) {
    return std::nullopt;
  }
  auto const* value = reinterpret_cast<char const*>(sqlite3_column_text(source, column));
  if (value == nullptr) {
    return std::nullopt;
  }
  return std::string(value, static_cast<std::size_t>(sqlite3_column_bytes(source, column)));
}

auto column_timestamp(sqlite3_stmt* row, int column) -> std::optional<timestamp> {
  return sqlite3_column_type(row, column) == SQLITE_NULL ? std::nullopt
                                                         : std::optional{from_milliseconds(sqlite3_column_int64(row, column))};
}

auto valid_utf8(std::string_view value) noexcept -> bool {
  std::size_t index{};
  while (index < value.size()) {
    auto const    lead = static_cast<unsigned char>(value[index]);
    std::size_t   width{};
    std::uint32_t codepoint{};
    if (lead <= 0x7fU) {
      width     = 1U;
      codepoint = lead;
    } else if (lead >= 0xc2U && lead <= 0xdfU) {
      width     = 2U;
      codepoint = lead & 0x1fU;
    } else if (lead >= 0xe0U && lead <= 0xefU) {
      width     = 3U;
      codepoint = lead & 0x0fU;
    } else if (lead >= 0xf0U && lead <= 0xf4U) {
      width     = 4U;
      codepoint = lead & 0x07U;
    } else {
      return false;
    }
    if (index + width > value.size()) {
      return false;
    }
    for (std::size_t offset = 1U; offset < width; ++offset) {
      auto const continuation = static_cast<unsigned char>(value[index + offset]);
      if ((continuation & 0xc0U) != 0x80U) {
        return false;
      }
      codepoint = (codepoint << 6U) | (continuation & 0x3fU);
    }
    if ((width == 2U && codepoint < 0x80U) || (width == 3U && codepoint < 0x800U) || (width == 4U && codepoint < 0x10000U) ||
        codepoint > 0x10ffffU || (codepoint >= 0xd800U && codepoint <= 0xdfffU)) {
      return false;
    }
    index += width;
  }
  return true;
}

// ---------------------------------------------------------------------------
// statement and writer_transaction

statement::~statement() {
  sqlite3_finalize(_value);
}

auto statement::prepare(sqlite3* connection, std::string_view sql) -> std::expected<void, error> {
  sqlite3_finalize(_value);
  _value = nullptr;
  std::string const terminated_sql(sql);
  if (sqlite3_prepare_v2(connection, terminated_sql.c_str(), -1, &_value, nullptr) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "prepare SQL statement"));
  }
  // A write outside a transaction.
  if (reading_only(connection) && sqlite3_stmt_readonly(_value) == 0) {
    sqlite3_finalize(_value);
    _value = nullptr;
    return std::unexpected(write_refused("prepare SQL statement"));
  }
  return {};
}

auto statement::get() const noexcept -> sqlite3_stmt* {
  return _value;
}

writer_transaction::writer_transaction(sqlite3* connection) : _connection(connection) {
}

writer_transaction::~writer_transaction() {
  if (!_active) {
    return;
  }
  if (_savepoint.empty()) {
    rollback(_connection);
  } else {
    discard_pending_after(_connection, _mark);
    static_cast<void>(execute_sql(_connection, std::format("ROLLBACK TO {}", _savepoint), "rollback nested transaction"));
    static_cast<void>(execute_sql(_connection, std::format("RELEASE {}", _savepoint), "release rolled back transaction"));
  }
}

auto writer_transaction::begin(std::string_view context) -> std::expected<void, error> {
  static std::atomic_uint64_t next_savepoint{};
  if (sqlite3_get_autocommit(_connection) == 0) {
    _savepoint = std::format("engine_nested_{}", next_savepoint.fetch_add(1U, std::memory_order_relaxed));
    _mark      = pending_count(_connection);
  }
  auto result =
      execute_sql(_connection, _savepoint.empty() ? "BEGIN IMMEDIATE" : std::format("SAVEPOINT {}", _savepoint), context);
  _active = result.has_value();
  return result;
}

auto writer_transaction::commit(std::string_view context) -> std::expected<void, error> {
  auto result = execute_sql(_connection, _savepoint.empty() ? "COMMIT" : std::format("RELEASE {}", _savepoint), context);
  if (result) {
    _active = false;
  }
  return result;
}

auto writer_transaction::nested() const noexcept -> bool {
  return !_savepoint.empty();
}

// ---------------------------------------------------------------------------
// database

/// @cond internal
struct database::impl {
  sqlite3*              connection_{};
  std::filesystem::path path_;

  impl()                               = default;
  impl(impl const&)                    = delete;
  auto operator=(impl const&) -> impl& = delete;
  ~impl() {
    if (connection_ != nullptr) {
      forget_connection(connection_);
      sqlite3_close_v2(connection_);
    }
  }
};
/// @endcond

database::database(std::unique_ptr<impl> implementation) : _impl(std::move(implementation)) {
}

database::~database()                                            = default;
database::database(database&& other) noexcept                    = default;
auto database::operator=(database&& other) noexcept -> database& = default;

auto database::open(options configuration) -> std::expected<database, error> {
  if (configuration.path_.empty()) {
    return std::unexpected(error(error_code::invalid_configuration, "database path cannot be empty"));
  }
  if (configuration.busy_timeout_.count() < 0 || configuration.busy_timeout_.count() > std::numeric_limits<int>::max()) {
    return std::unexpected(error(error_code::invalid_configuration, "busy timeout must fit a non-negative SQLite integer"));
  }

  auto implementation   = std::make_unique<impl>();
  implementation->path_ = std::move(configuration.path_);
  auto const path_text  = implementation->path_.string();
  auto       flags =
      (configuration.read_only_ ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE) | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_URI;
  if (configuration.read_only_ && path_text == ":memory:") {
    return std::unexpected(error(error_code::invalid_configuration, "a database in memory cannot be opened for reading only"));
  }
  if (configuration.create_ && !configuration.read_only_) {
    flags |= SQLITE_OPEN_CREATE;
  }
  if (sqlite3_open_v2(path_text.c_str(), &implementation->connection_, flags, nullptr) != SQLITE_OK) {
    return std::unexpected(sqlite_error(implementation->connection_, std::format("open database {}", path_text)));
  }

  sqlite3_extended_result_codes(implementation->connection_, 1);
  if (configuration.read_only_ &&
      sqlite3_set_clientdata(implementation->connection_, reading_only_mark, implementation.get(), nullptr) != SQLITE_OK) {
    return std::unexpected(sqlite_error(implementation->connection_, "mark the connection as read-only"));
  }
  if (sqlite3_busy_timeout(implementation->connection_, static_cast<int>(configuration.busy_timeout_.count())) != SQLITE_OK) {
    return std::unexpected(sqlite_error(implementation->connection_, "configure busy timeout"));
  }
  if (auto result = execute_sql(implementation->connection_, "PRAGMA foreign_keys = ON", "enable foreign keys"); !result) {
    return std::unexpected(std::move(result.error()));
  }
  // The journal mode is the file's: setting it writes.
  if (!configuration.read_only_) {
    if (auto result = configure_journal(implementation->connection_, configuration.busy_timeout_); !result) {
      return std::unexpected(std::move(result.error()));
    }
  }
  auto const* synchronous =
      configuration.durability_ == durability::full ? "PRAGMA synchronous = FULL" : "PRAGMA synchronous = NORMAL";
  if (auto result = execute_sql(implementation->connection_, synchronous, "configure synchronous durability"); !result) {
    return std::unexpected(std::move(result.error()));
  }
  return database(std::move(implementation));
}

auto database::is_open() const noexcept -> bool {
  return _impl != nullptr && _impl->connection_ != nullptr;
}

auto database::path() const noexcept -> std::filesystem::path const& {
  static std::filesystem::path const empty_path;
  return _impl == nullptr ? empty_path : _impl->path_;
}

auto database::read_only() const noexcept -> bool {
  return is_open() && reading_only(_impl->connection_);
}

auto database::native_handle() const noexcept -> sqlite3* {
  return _impl == nullptr ? nullptr : _impl->connection_;
}

auto database::close() -> std::expected<void, error> {
  if (!is_open()) {
    return {};
  }
  forget_connection(_impl->connection_);
  if (sqlite3_close(_impl->connection_) != SQLITE_OK) {
    return std::unexpected(sqlite_error(_impl->connection_, "close database"));
  }
  _impl->connection_ = nullptr;
  return {};
}

// ---------------------------------------------------------------------------
// migrator

/// @cond internal
struct migrator::impl {
  std::filesystem::path         source_;
  std::string                   table_;
  std::vector<loaded_migration> migrations_;
};
/// @endcond

migrator::migrator(std::unique_ptr<impl> implementation) : _impl(std::move(implementation)) {
}

migrator::~migrator()                                            = default;
migrator::migrator(migrator&& other) noexcept                    = default;
auto migrator::operator=(migrator&& other) noexcept -> migrator& = default;

auto migrator::load(std::filesystem::path source, std::string table) -> std::expected<migrator, error> {
  if (!valid_table_name(table)) {
    return std::unexpected(
        error(error_code::invalid_configuration, std::format("'{}' is not a valid version table name", table)));
  }
  std::error_code filesystem_error;
  auto            canonical_source = std::filesystem::canonical(source, filesystem_error);
  if (filesystem_error || !std::filesystem::is_directory(canonical_source, filesystem_error)) {
    return std::unexpected(
        error(error_code::io, std::format("migration source {} is not a readable directory", source.string())));
  }

  std::map<std::int64_t, script_pair> pairs;
  for (std::filesystem::directory_iterator iterator(canonical_source, filesystem_error), end;
       iterator != end && !filesystem_error; iterator.increment(filesystem_error)) {
    if (!iterator->is_regular_file(filesystem_error)) {
      if (filesystem_error) {
        break;
      }
      continue;
    }
    auto const filename = iterator->path().filename().string();
    if (!filename.ends_with(".sql")) {
      continue;
    }
    // Validate the name before reading, so a stray file fails with its name.
    if (auto parsed = parse_filename(filename); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
    auto sql = read_file(iterator->path());
    if (!sql) {
      return std::unexpected(std::move(sql.error()));
    }
    if (auto added = add_script(pairs, filename, std::move(*sql)); !added) {
      return std::unexpected(std::move(added.error()));
    }
  }
  if (filesystem_error) {
    return std::unexpected(error(error_code::io, std::format("cannot enumerate migration source {}", canonical_source.string())));
  }

  auto migrations = sequence(pairs);
  if (!migrations) {
    return std::unexpected(std::move(migrations.error()));
  }
  return migrator(std::make_unique<impl>(std::move(canonical_source), std::move(table), std::move(*migrations)));
}

auto migrator::from_files(std::span<migration_file const> files, std::string label, std::string table)
    -> std::expected<migrator, error> {
  if (!valid_table_name(table)) {
    return std::unexpected(
        error(error_code::invalid_configuration, std::format("'{}' is not a valid version table name", table)));
  }
  std::map<std::int64_t, script_pair> pairs;
  for (auto const& file : files) {
    if (auto added = add_script(pairs, file.name_, std::string{file.sql_}); !added) {
      return std::unexpected(std::move(added.error()));
    }
  }
  auto migrations = sequence(pairs);
  if (!migrations) {
    return std::unexpected(std::move(migrations.error()));
  }
  return migrator(std::make_unique<impl>(std::filesystem::path{std::move(label)}, std::move(table), std::move(*migrations)));
}

auto migrator::run(database& target) const -> std::expected<std::size_t, error> {
  if (!target.is_open()) {
    return std::unexpected(error(error_code::closed, "cannot migrate a closed database"));
  }
  auto* connection = target.native_handle();
  if (reading_only(connection)) {
    return std::unexpected(write_refused("migrate"));
  }
  if (auto result = ensure_version_table(connection, _impl->table_); !result) {
    return std::unexpected(std::move(result.error()));
  }
  auto applied = read_applied(connection, _impl->table_);
  if (!applied) {
    return std::unexpected(std::move(applied.error()));
  }
  if (auto result = validate_applied(_impl->migrations_, *applied); !result) {
    return std::unexpected(std::move(result.error()));
  }

  std::size_t applied_count = 0;
  for (auto const& migration : _impl->migrations_) {
    if (std::ranges::find(*applied, migration.version_, &applied_migration::version_) != applied->end()) {
      continue;
    }
    auto applied_now = apply_one(connection, _impl->table_, migration);
    if (!applied_now) {
      return std::unexpected(std::move(applied_now.error()));
    }
    applied_count += *applied_now ? 1U : 0U;
  }
  return applied_count;
}

auto migrator::revert(database& target) const -> std::expected<std::optional<std::int64_t>, error> {
  if (!target.is_open()) {
    return std::unexpected(error(error_code::closed, "cannot migrate a closed database"));
  }
  auto* connection = target.native_handle();
  if (reading_only(connection)) {
    return std::unexpected(write_refused("revert a migration"));
  }
  if (auto result = ensure_version_table(connection, _impl->table_); !result) {
    return std::unexpected(std::move(result.error()));
  }
  auto applied = read_applied(connection, _impl->table_);
  if (!applied) {
    return std::unexpected(std::move(applied.error()));
  }
  if (auto result = validate_applied(_impl->migrations_, *applied); !result) {
    return std::unexpected(std::move(result.error()));
  }
  if (applied->empty()) {
    return std::optional<std::int64_t>{};
  }

  auto const  version   = applied->back().version_;
  auto const* migration = find_migration(_impl->migrations_, version);
  if (migration == nullptr) {
    return std::unexpected(error(error_code::missing_migration, std::format("cannot revert missing migration {}", version)));
  }
  if (auto result = revert_one(connection, _impl->table_, *migration); !result) {
    return std::unexpected(std::move(result.error()));
  }
  return std::optional<std::int64_t>{version};
}

auto migrator::status(database& target) const -> std::expected<std::vector<migration_status>, error> {
  if (!target.is_open()) {
    return std::unexpected(error(error_code::closed, "cannot inspect a closed database"));
  }
  auto* connection = target.native_handle();
  // A connection that may not write does not make the table: without one, nothing is applied.
  auto present = true;
  if (reading_only(connection)) {
    statement table;
    if (auto prepared = table.prepare(connection, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?1"); !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, table.get(), 1, _impl->table_, "bind the version table name"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    auto const found = sqlite3_step(table.get());
    if (found != SQLITE_ROW && found != SQLITE_DONE) {
      return std::unexpected(sqlite_error(connection, "look for the version table"));
    }
    present = found == SQLITE_ROW;
  } else if (auto result = ensure_version_table(connection, _impl->table_); !result) {
    return std::unexpected(std::move(result.error()));
  }
  auto applied = present ? read_applied(connection, _impl->table_) : decltype(read_applied(connection, _impl->table_)){};
  if (!applied) {
    return std::unexpected(std::move(applied.error()));
  }
  if (auto result = validate_applied(_impl->migrations_, *applied); !result) {
    return std::unexpected(std::move(result.error()));
  }

  std::vector<migration_status> statuses;
  statuses.reserve(_impl->migrations_.size());
  for (auto const& migration : _impl->migrations_) {
    statuses.push_back(migration_status{
        .version_     = migration.version_,
        .description_ = migration.description_,
        .applied_     = std::ranges::find(*applied, migration.version_, &applied_migration::version_) != applied->end(),
    });
  }
  return statuses;
}

auto migrator::source() const noexcept -> std::filesystem::path const& {
  static std::filesystem::path const empty_path;
  return _impl == nullptr ? empty_path : _impl->source_;
}

auto migrator::table() const noexcept -> std::string_view {
  return _impl == nullptr ? std::string_view{} : std::string_view{_impl->table_};
}

} // namespace centurion::engine::store::sqlite
