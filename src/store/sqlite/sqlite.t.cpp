// Tests for centurion.engine.store.sqlite: the migrator (moved from
// Centurion's tests/store/store_tests.cpp, minus its SQLx interop modes),
// version tables, embedded sources, transactions and helpers.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import std;
import centurion.engine.store.sqlite;

namespace sqlite = centurion::engine::store::sqlite;

namespace {

class temporary_directory {
  std::filesystem::path _path;

public:
  explicit temporary_directory(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-engine-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }
  ~temporary_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  temporary_directory(temporary_directory const&)                    = delete;
  auto operator=(temporary_directory const&) -> temporary_directory& = delete;

  [[nodiscard]] auto path() const noexcept -> std::filesystem::path const& {
    return _path;
  }
};

auto write_file(std::filesystem::path const& path, std::string_view contents) -> void {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << contents;
}

// The two-migration fixture Centurion's tests used.
auto write_fixtures(std::filesystem::path const& destination) -> void {
  std::filesystem::create_directories(destination);
  write_file(destination / "0001_create_alpha.up.sql",
             "create table alpha (\n  id integer primary key,\n  value text not null\n);\n");
  write_file(destination / "0001_create_alpha.down.sql", "drop table alpha;\n");
  write_file(destination / "0002_create_beta.up.sql",
             "create table beta (\n  id integer primary key,\n  alpha_id integer not null references alpha(id)\n);\n");
  write_file(destination / "0002_create_beta.down.sql", "drop table beta;\n");
}

auto load_migrations(std::filesystem::path const& source, std::string table = std::string{sqlite::sqlx_migrations_table})
    -> sqlite::migrator {
  auto migrations = sqlite::migrator::load(source, std::move(table));
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  return std::move(*migrations);
}

auto open_database(std::filesystem::path const& path, bool create = true) -> sqlite::database {
  auto connection = sqlite::database::open(sqlite::options{.path_ = path, .create_ = create});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto query_text(sqlite3* connection, std::string_view sql) -> std::string {
  sqlite::statement query;
  REQUIRE(query.prepare(connection, sql).has_value());
  REQUIRE(sqlite3_step(query.get()) == SQLITE_ROW);
  auto const* value = sqlite3_column_text(query.get(), 0);
  return std::string(value == nullptr ? "" : reinterpret_cast<char const*>(value));
}

} // namespace

TEST_CASE("migrations apply, revert, and survive reopen", "[sqlite][migration]") {
  temporary_directory workspace("migrations");
  auto const          source   = workspace.path() / "migrations";
  auto const          location = workspace.path() / "engine.db";
  write_fixtures(source);
  auto const migrations = load_migrations(source);

  {
    auto connection = open_database(location);
    auto applied    = migrations.run(connection);
    REQUIRE(applied.has_value());
    CHECK(*applied == 2U);
    CHECK(migrations.run(connection).value() == 0U);
    CHECK(query_text(connection.native_handle(), "select count(*) from beta") == "0");
  }
  {
    auto connection = open_database(location, false);
    auto status     = migrations.status(connection);
    REQUIRE(status.has_value());
    REQUIRE(status->size() == 2U);
    CHECK((*status)[0].description_ == "create alpha");
    CHECK((*status)[1].applied_);

    CHECK(migrations.revert(connection).value() == std::optional<std::int64_t>{2});
    CHECK(query_text(connection.native_handle(), "select count(*) from sqlite_master where name = 'beta'") == "0");
    CHECK(migrations.revert(connection).value() == std::optional<std::int64_t>{1});
    CHECK(migrations.revert(connection).value() == std::nullopt);
    CHECK(migrations.run(connection).value() == 2U);
  }
}

TEST_CASE("an applied migration is immutable", "[sqlite][migration]") {
  temporary_directory workspace("immutable");
  auto const          source = workspace.path() / "migrations";
  write_fixtures(source);
  auto connection = open_database(workspace.path() / "engine.db");
  REQUIRE(load_migrations(source).run(connection).has_value());

  write_file(source / "0001_create_alpha.up.sql", "create table alpha (id integer primary key);\n");
  auto changed = load_migrations(source).run(connection);
  REQUIRE_FALSE(changed.has_value());
  CHECK(changed.error().code() == sqlite::error_code::checksum_mismatch);
}

TEST_CASE("migration sources require pairs and sequential versions", "[sqlite][migration]") {
  temporary_directory workspace("sources");

  SECTION("a missing down file is rejected") {
    auto const source = workspace.path() / "missing-down";
    write_fixtures(source);
    std::filesystem::remove(source / "0002_create_beta.down.sql");
    auto loaded = sqlite::migrator::load(source);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().code() == sqlite::error_code::invalid_migration);
  }
  SECTION("a sequence gap is rejected") {
    auto const source = workspace.path() / "gap";
    write_fixtures(source);
    std::filesystem::rename(source / "0002_create_beta.up.sql", source / "0003_create_beta.up.sql");
    std::filesystem::rename(source / "0002_create_beta.down.sql", source / "0003_create_beta.down.sql");
    auto loaded = sqlite::migrator::load(source);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().code() == sqlite::error_code::sequence_gap);
  }
  SECTION("a badly named file is rejected") {
    auto const source = workspace.path() / "bad-name";
    write_fixtures(source);
    write_file(source / "notes.sql", "select 1;");
    auto loaded = sqlite::migrator::load(source);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().code() == sqlite::error_code::invalid_migration);
  }
}

TEST_CASE("an applied migration cannot disappear from the source", "[sqlite][migration]") {
  temporary_directory workspace("disappear");
  auto const          full    = workspace.path() / "full";
  auto const          reduced = workspace.path() / "reduced";
  write_fixtures(full);
  write_fixtures(reduced);
  std::filesystem::remove(reduced / "0002_create_beta.up.sql");
  std::filesystem::remove(reduced / "0002_create_beta.down.sql");

  auto connection = open_database(workspace.path() / "engine.db");
  REQUIRE(load_migrations(full).run(connection).has_value());
  auto result = load_migrations(reduced).run(connection);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == sqlite::error_code::missing_migration);
}

TEST_CASE("a failed migration rolls back schema and metadata atomically", "[sqlite][migration]") {
  temporary_directory workspace("rollback");
  auto const          source = workspace.path() / "migrations";
  std::filesystem::create_directories(source);
  write_file(source / "0001_rollback_probe.up.sql",
             "create table rollback_probe (id integer primary key);\ninsert into table_that_does_not_exist values (1);\n");
  write_file(source / "0001_rollback_probe.down.sql", "drop table rollback_probe;\n");

  auto connection = open_database(workspace.path() / "engine.db");
  REQUIRE_FALSE(load_migrations(source).run(connection).has_value());

  write_file(source / "0001_rollback_probe.up.sql", "create table rollback_probe (id integer primary key);\n");
  auto applied = load_migrations(source).run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  CHECK(*applied == 1U);
}

TEST_CASE("migration finalization rejects a real deferred foreign-key violation", "[sqlite][migration]") {
  temporary_directory workspace("foreign-key");
  auto const          source = workspace.path() / "migrations";
  std::filesystem::create_directories(source);
  write_file(source / "0001_parent_child.up.sql",
             "create table parents (id integer primary key);\n"
             "create table children (id integer primary key, parent_id integer not null references parents (id));\n"
             "insert into parents values (1);\ninsert into children values (1, 1);\n");
  write_file(source / "0001_parent_child.down.sql", "drop table children;\ndrop table parents;\n");
  write_file(source / "0002_invalid_parent_rebuild.up.sql",
             "pragma defer_foreign_keys = on;\ndrop table parents;\ncreate table parents (id integer primary key);\n");
  write_file(source / "0002_invalid_parent_rebuild.down.sql", "select 1;\n");

  auto const migrations = load_migrations(source);
  auto       connection = open_database(workspace.path() / "engine.db");
  auto       failed     = migrations.run(connection);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == sqlite::error_code::invalid_migration);
  auto status = migrations.status(connection);
  REQUIRE(status.has_value());
  CHECK((*status)[0].applied_);
  CHECK_FALSE((*status)[1].applied_);
  auto* raw = connection.native_handle();
  CHECK(query_text(raw, "select count(*) from children where id = 1 and parent_id = 1") == "1");
  CHECK(query_text(raw, "select count(*) from pragma_foreign_key_check") == "0");
  CHECK(query_text(raw, "select group_concat(version, ',') from _sqlx_migrations") == "1");
}

TEST_CASE("two migration series share one database through their own version tables", "[sqlite][migration]") {
  temporary_directory workspace("two-series");
  auto const          engine_source   = workspace.path() / "engine";
  auto const          consumer_source = workspace.path() / "consumer";
  write_fixtures(engine_source);
  std::filesystem::create_directories(consumer_source);
  // The consumer's tables may reference the engine's.
  write_file(consumer_source / "0001_consumer_notes.up.sql",
             "create table consumer_notes (id integer primary key, alpha_id integer references alpha(id));\n");
  write_file(consumer_source / "0001_consumer_notes.down.sql", "drop table consumer_notes;\n");

  auto const engine   = load_migrations(engine_source, "_engine_migrations");
  auto const consumer = load_migrations(consumer_source, "_consumer_migrations");
  CHECK(engine.table() == "_engine_migrations");

  auto connection = open_database(workspace.path() / "shared.db");
  CHECK(engine.run(connection).value() == 2U);
  CHECK(consumer.run(connection).value() == 1U);
  auto* raw = connection.native_handle();
  CHECK(query_text(raw, "select group_concat(version, ',') from _engine_migrations") == "1,2");
  CHECK(query_text(raw, "select group_concat(version, ',') from _consumer_migrations") == "1");
  // Each series sees only its own versions.
  CHECK(engine.status(connection)->size() == 2U);
  CHECK(consumer.status(connection)->size() == 1U);
}

TEST_CASE("a version table name must be a plain identifier", "[sqlite][migration]") {
  temporary_directory workspace("table-name");
  write_fixtures(workspace.path());
  for (auto const* bad : {"", "1table", "x; drop table alpha", "a-b", "quoted\"name"}) {
    INFO(bad);
    auto loaded = sqlite::migrator::load(workspace.path(), bad);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().code() == sqlite::error_code::invalid_configuration);
  }
}

TEST_CASE("a migrator builds from embedded scripts", "[sqlite][migration]") {
  std::array const files{
      sqlite::migration_file{.name_ = "0002_two.down.sql", .sql_ = "drop table two;"},
      sqlite::migration_file{.name_ = "0001_one.up.sql", .sql_ = "create table one (id integer primary key);"},
      sqlite::migration_file{.name_ = "0002_two.up.sql", .sql_ = "create table two (id integer primary key);"},
      sqlite::migration_file{.name_ = "0001_one.down.sql", .sql_ = "drop table one;"},
  };
  auto migrations = sqlite::migrator::from_files(files, "embedded:test", "_test_migrations");
  REQUIRE(migrations.has_value());
  CHECK(migrations->source() == std::filesystem::path{"embedded:test"});

  auto connection = open_database(":memory:");
  CHECK(migrations->run(connection).value() == 2U);
  CHECK(query_text(connection.native_handle(), "select count(*) from sqlite_master where name in ('one', 'two')") == "2");

  std::array const unpaired{sqlite::migration_file{.name_ = "0001_one.up.sql", .sql_ = "select 1;"}};
  CHECK(sqlite::migrator::from_files(unpaired, "x", "_t").error().code() == sqlite::error_code::invalid_migration);
}

TEST_CASE("a database refuses invalid configuration", "[sqlite][database]") {
  CHECK(sqlite::database::open(sqlite::options{.path_ = ""}).error().code() == sqlite::error_code::invalid_configuration);
  CHECK(sqlite::database::open(sqlite::options{.path_ = ":memory:", .busy_timeout_ = std::chrono::milliseconds{-1}})
            .error()
            .code() == sqlite::error_code::invalid_configuration);
  temporary_directory workspace("no-create");
  CHECK_FALSE(sqlite::database::open(sqlite::options{.path_ = workspace.path() / "absent.db", .create_ = false}).has_value());
}

TEST_CASE("a database opens with WAL and foreign keys, and closes once", "[sqlite][database]") {
  temporary_directory workspace("database");
  auto                connection = open_database(workspace.path() / "engine.db");
  CHECK(connection.is_open());
  CHECK(query_text(connection.native_handle(), "pragma journal_mode") == "wal");
  CHECK(query_text(connection.native_handle(), "pragma foreign_keys") == "1");
  CHECK(connection.close().has_value());
  CHECK_FALSE(connection.is_open());
  CHECK(connection.native_handle() == nullptr);
  CHECK(connection.close().has_value());
}

TEST_CASE("a read-only connection neither creates nor writes", "[sqlite][database][read-only]") {
  temporary_directory workspace("read-only");
  auto const          path = workspace.path() / "engine.db";
  CHECK_FALSE(sqlite::database::open(sqlite::options{.path_ = path, .read_only_ = true}).has_value());
  CHECK_FALSE(std::filesystem::exists(path));
  REQUIRE(sqlite::execute_sql(open_database(path).native_handle(), "create table t (v integer)", "create").has_value());

  auto connection = sqlite::database::open(sqlite::options{.path_ = path, .read_only_ = true});
  REQUIRE(connection.has_value());
  auto* raw = connection->native_handle();
  CHECK(query_text(raw, "select count(*) from t") == "0");

  sqlite::statement written;
  auto const        prepared = written.prepare(raw, "insert into t values (1)");
  REQUIRE_FALSE(prepared.has_value());
  CHECK(prepared.error().code() == sqlite::error_code::read_only);
  sqlite::writer_transaction transaction(raw);
  auto const                 begun = transaction.begin("begin a write");
  REQUIRE_FALSE(begun.has_value());
  CHECK(begun.error().code() == sqlite::error_code::read_only);
}

TEST_CASE("a named in-memory database is shared by its connections", "[sqlite][database][memory]") {
  // Both spellings SQLite offers for one in-memory database several connections share: the
  // memdb VFS (a name starting with '/') and a shared-cache memory URI. Neither can be in WAL
  // mode, and both must open; a second connection sees what the first wrote, and the data lives
  // until the last connection closes.
  for (auto const* uri :
       {"file:/centurion-engine-memdb-test?vfs=memdb", "file:centurion-engine-shared-test?mode=memory&cache=shared"}) {
    INFO(uri);
    auto first = sqlite::database::open(sqlite::options{.path_ = uri});
    REQUIRE(first.has_value());
    CHECK(query_text(first->native_handle(), "pragma journal_mode") != "wal");
    CHECK(query_text(first->native_handle(), "pragma foreign_keys") == "1");
    REQUIRE(
        sqlite::execute_sql(first->native_handle(), "create table shared(value integer); insert into shared values (7)", "seed")
            .has_value());
    {
      auto second = sqlite::database::open(sqlite::options{.path_ = uri, .create_ = false});
      REQUIRE(second.has_value());
      CHECK(query_text(second->native_handle(), "select value from shared") == "7");
    }
    CHECK(first->close().has_value());
    auto later = sqlite::database::open(sqlite::options{.path_ = uri});
    REQUIRE(later.has_value());
    CHECK(query_text(later->native_handle(), "select count(*) from sqlite_master where name = 'shared'") == "0");
  }
}

TEST_CASE("a writer transaction inside another becomes a savepoint", "[sqlite][transaction]") {
  auto  connection = open_database(":memory:");
  auto* raw        = connection.native_handle();
  REQUIRE(sqlite::execute_sql(raw, "create table t (v integer)", "create").has_value());

  {
    sqlite::writer_transaction outer(raw);
    REQUIRE(outer.begin("outer").has_value());
    CHECK_FALSE(outer.nested());
    REQUIRE(sqlite::execute_sql(raw, "insert into t values (1)", "insert").has_value());
    {
      sqlite::writer_transaction inner(raw);
      REQUIRE(inner.begin("inner").has_value());
      CHECK(inner.nested());
      REQUIRE(sqlite::execute_sql(raw, "insert into t values (2)", "insert").has_value());
      // Destroyed without commit: only the inner work rolls back.
    }
    {
      sqlite::writer_transaction inner(raw);
      REQUIRE(inner.begin("inner").has_value());
      REQUIRE(sqlite::execute_sql(raw, "insert into t values (3)", "insert").has_value());
      REQUIRE(inner.commit("inner").has_value());
    }
    REQUIRE(outer.commit("outer").has_value());
  }
  CHECK(query_text(raw, "select group_concat(v, ',') from t") == "1,3");

  {
    sqlite::writer_transaction outer(raw);
    REQUIRE(outer.begin("outer").has_value());
    sqlite::writer_transaction inner(raw);
    REQUIRE(inner.begin("inner").has_value());
    REQUIRE(sqlite::execute_sql(raw, "insert into t values (4)", "insert").has_value());
    REQUIRE(inner.commit("inner").has_value());
    // The outer transaction is abandoned, so the committed savepoint goes with it.
  }
  CHECK(query_text(raw, "select count(*) from t where v = 4") == "0");
}

TEST_CASE("after_commit runs an action once its outermost transaction commits, and drops it on a rollback",
          "[sqlite][transaction][telemetry]") {
  auto  connection = open_database(":memory:");
  auto* raw        = connection.native_handle();
  REQUIRE(sqlite::execute_sql(raw, "create table t (v integer)", "create").has_value());
  auto ran = std::vector<std::string>{};
  auto run = [&ran](std::string name) { return [&ran, name = std::move(name)] { ran.push_back(name); }; };

  // No transaction open: at once.
  sqlite::after_commit(raw, run("now"));
  CHECK(ran == std::vector<std::string>{"now"});

  // Inside a transaction: only after the outermost commit, not when a savepoint is released.
  {
    sqlite::writer_transaction outer(raw);
    REQUIRE(outer.begin("outer").has_value());
    sqlite::after_commit(raw, run("outer"));
    {
      sqlite::writer_transaction inner(raw);
      REQUIRE(inner.begin("inner").has_value());
      sqlite::after_commit(raw, run("kept"));
      REQUIRE(inner.commit("inner").has_value());
    }
    {
      sqlite::writer_transaction inner(raw);
      REQUIRE(inner.begin("inner").has_value());
      sqlite::after_commit(raw, run("rolled back with its savepoint"));
      // Destroyed without commit: its action goes with its work.
    }
    CHECK(ran.size() == 1U);
    REQUIRE(outer.commit("outer").has_value());
  }
  CHECK(ran == std::vector<std::string>{"now", "outer", "kept"});

  // A rolled back transaction runs nothing, explicitly or when abandoned, and a later commit doesn't revive it.
  REQUIRE(sqlite::execute_sql(raw, "BEGIN IMMEDIATE", "begin").has_value());
  sqlite::after_commit(raw, run("explicit rollback"));
  sqlite::rollback(raw);
  {
    sqlite::writer_transaction abandoned(raw);
    REQUIRE(abandoned.begin("abandoned").has_value());
    sqlite::after_commit(raw, run("abandoned"));
  }
  REQUIRE(sqlite::execute_sql(raw, "BEGIN IMMEDIATE", "begin").has_value());
  REQUIRE(sqlite::execute_sql(raw, "COMMIT", "commit").has_value());
  CHECK(ran == std::vector<std::string>{"now", "outer", "kept"});
}

TEST_CASE("constraint failures are classified", "[sqlite][helpers]") {
  auto  connection = open_database(":memory:");
  auto* raw        = connection.native_handle();
  REQUIRE(sqlite::execute_sql(raw,
                              "create table p (id integer primary key, v integer check (v > 0));"
                              "create table c (pid integer references p(id));"
                              "create trigger no_nine before insert on p when new.v = 9 begin select raise(abort, 'nine'); end;",
                              "create")
              .has_value());
  REQUIRE(sqlite::execute_sql(raw, "insert into p values (1, 1)", "seed").has_value());
  auto const classify = [raw](std::string_view sql) {
    sqlite::statement insert;
    REQUIRE(insert.prepare(raw, sql).has_value());
    REQUIRE(sqlite3_step(insert.get()) != SQLITE_DONE);
    return sqlite::constraint_error(raw, "insert").code();
  };
  CHECK(classify("insert into p values (1, 2)") == sqlite::error_code::already_exists);
  CHECK(classify("insert into p values (2, 0)") == sqlite::error_code::invalid_data);
  CHECK(classify("insert into c values (99)") == sqlite::error_code::invalid_data);
  CHECK(classify("insert into p values (3, 9)") == sqlite::error_code::conflict);
}

TEST_CASE("text, timestamp and integer helpers round-trip", "[sqlite][helpers]") {
  auto  connection = open_database(":memory:");
  auto* raw        = connection.native_handle();
  REQUIRE(sqlite::execute_sql(raw, "create table t (a text, b text, c integer)", "create").has_value());

  sqlite::timestamp const when{std::chrono::milliseconds{1'700'000'000'123}};
  {
    sqlite::statement insert;
    REQUIRE(insert.prepare(raw, "insert into t values (?1, ?2, ?3)").has_value());
    REQUIRE(sqlite::bind_text(raw, insert.get(), 1, "héllo", "bind").has_value());
    REQUIRE(sqlite::bind_optional_text(raw, insert.get(), 2, std::nullopt, "bind").has_value());
    REQUIRE(sqlite::bind_optional_timestamp(raw, insert.get(), 3, when, "bind").has_value());
    REQUIRE(sqlite3_step(insert.get()) == SQLITE_DONE);
  }
  sqlite::statement select;
  REQUIRE(select.prepare(raw, "select a, b, c from t").has_value());
  REQUIRE(sqlite3_step(select.get()) == SQLITE_ROW);
  CHECK(sqlite::required_text(select.get(), 0, "a").value() == "héllo");
  CHECK(sqlite::optional_text(select.get(), 1) == std::nullopt);
  CHECK(sqlite::required_text(select.get(), 1, "b").error().code() == sqlite::error_code::sqlite);
  CHECK(sqlite::column_timestamp(select.get(), 2) == when);
  CHECK(sqlite::from_milliseconds(sqlite::to_milliseconds(when)) == when);

  CHECK(sqlite::sqlite_integer(42U, "n").value() == 42);
  CHECK(sqlite::sqlite_integer(std::numeric_limits<std::uint64_t>::max(), "n").error().code() ==
        sqlite::error_code::invalid_data);
}

TEST_CASE("UTF-8 and UUIDv7 validation", "[sqlite][helpers]") {
  CHECK(sqlite::valid_utf8("plain"));
  CHECK(sqlite::valid_utf8("é 😀"));
  CHECK_FALSE(sqlite::valid_utf8("\xc0\x80"));         // overlong
  CHECK_FALSE(sqlite::valid_utf8("\xed\xa0\x80"));     // surrogate
  CHECK_FALSE(sqlite::valid_utf8("\xf4\x90\x80\x80")); // above U+10FFFF
  CHECK_FALSE(sqlite::valid_utf8("\xe2\x82"));         // truncated

  STATIC_CHECK(sqlite::is_canonical_uuid_v7("01a2283b-86b0-7000-8000-000000000001"));
  STATIC_CHECK_FALSE(sqlite::is_canonical_uuid_v7("01A2283B-86B0-7000-8000-000000000001"));
  STATIC_CHECK_FALSE(sqlite::is_canonical_uuid_v7("01a2283b-86b0-4000-8000-000000000001"));
  STATIC_CHECK_FALSE(sqlite::is_canonical_uuid_v7("01a2283b-86b0-7000-c000-000000000001"));
}

TEST_CASE("every store error code has a stable lower-case name", "[sqlite][errors]") {
  using centurion::engine::store::sqlite::code_name;
  using centurion::engine::store::sqlite::error_code;
  CHECK(code_name(error_code::invalid_configuration) == "invalid_configuration");
  CHECK(code_name(error_code::sqlite) == "sqlite");
  CHECK(code_name(error_code::not_found) == "not_found");
  CHECK(code_name(error_code::conflict) == "conflict");
  CHECK(code_name(error_code::invalid_data) == "invalid_data");
}
