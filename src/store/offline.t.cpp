// Tests runs_in_file: the runs of a database file of every schema and every principal, read with nothing written or made
// beside it, from a file with a log too, and the refusals that tell one kind of file from another.
#include <catch2/catch_test_macros.hpp>
#include <fcntl.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

import std;
import centurion.engine.store;

#include "store_testing.hpp"

namespace {

namespace fs     = std::filesystem;
namespace store  = centurion::engine::store;
namespace sqlite = centurion::engine::store::sqlite;

constexpr auto definition = "01a2283b-86b0-7000-8000-00000000000d";

auto id(int number) -> std::string {
  return std::format("01a2283b-86b0-7000-8000-{:012}", number);
}

class connection {
  sqlite3* _open{};

public:
  explicit connection(fs::path const& path) {
    REQUIRE(sqlite3_open_v2(path.c_str(), &_open, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
    sqlite3_busy_timeout(_open, 5000);
  }
  ~connection() {
    sqlite3_close(_open);
  }
  connection(connection const&)                    = delete;
  auto operator=(connection const&) -> connection& = delete;

  auto execute(std::string const& sql) -> void {
    auto const result = sqlite3_exec(_open, sql.c_str(), nullptr, nullptr, nullptr);
    INFO(sqlite3_errmsg(_open));
    REQUIRE(result == SQLITE_OK);
  }

  // For another thread, which may not assert.
  auto attempt(std::string const& sql) -> bool {
    return sqlite3_exec(_open, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
  }
};

// A database of the engine as the release whose newest migration is @p version left it.
auto make_schema(fs::path const& path, std::uint64_t version) -> void {
  auto files = store::embedded_migration_files();
  std::erase_if(files, [version](sqlite::migration_file const& file) {
    auto found = std::uint64_t{0};
    std::from_chars(file.name_.data(), file.name_.data() + file.name_.size(), found);
    return found > version;
  });
  auto migrations = sqlite::migrator::from_files(files, "released", std::string{store::migrations_table});
  REQUIRE(migrations.has_value());
  auto database = store::database::open(store::options{.path_ = path});
  REQUIRE(database.has_value());
  REQUIRE(migrations->run(*database).has_value());
}

auto run_row(int number, int root, std::string_view status) -> std::string {
  auto const parent = number == root ? std::string{"null"} : std::format("'{}'", id(root));
  // A cancelled run records the cancel that ended it.
  auto const control =
      status == "cancelled" ? std::format("'cancel', '{}', {}", id(number), number) : std::string{"null, null, null"};
  return std::format("insert into workflow_runs (id, definition_id, parent_run_id, root_run_id, status, input_json, "
                     "policy_snapshot_json, budget_snapshot_json, auto_resume, created_at, updated_at, control_intent, "
                     "control_origin_run_id, control_requested_at) "
                     "values ('{}', '{}', {}, '{}', '{}', '{{}}', '{{}}', '{{}}', 0, {}, {}, {});",
                     id(number), definition, parent, id(root), status, number, number, control);
}

auto owner_row(int number, std::string_view principal, std::string_view ref) -> std::string {
  return std::format("insert into run_owners (run_id, principal, lineage_kind, lineage_ref, created_at) "
                     "values ('{}', '{}', 'test', '{}', 1);",
                     id(number), principal, ref);
}

auto definition_row() -> std::string {
  return std::format("insert into workflow_definitions (id, name, version, source, source_sha256, lua_version, "
                     "engine_version, origin, created_at) values ('{}', 'build', 2, 'return 1', '{}', '5.5', "
                     "'lua-5.5-v4', 'file', 1);",
                     definition, std::string(64, 'a'));
}

// Runs 1 to 5, one of each way to have ended but one and two that have not: 1 has two principals, 2 is its child, 5 has
// none.
auto seed(connection& database) -> void {
  database.execute(definition_row());
  database.execute(run_row(1, 1, "waiting_user") + run_row(2, 1, "completed") + run_row(3, 3, "failed") +
                   run_row(4, 4, "cancelled") + run_row(5, 5, "pending"));
  database.execute(owner_row(1, "ada", "a") + owner_row(1, "ada", "b") + owner_row(1, "bo", "c") + owner_row(2, "ada", "a") +
                   owner_row(3, "cy", "a") + owner_row(4, "bo", "a"));
}

auto contents(fs::path const& folder) -> std::map<std::string, std::string> {
  auto out = std::map<std::string, std::string>{};
  for (auto const& entry : fs::directory_iterator(folder)) {
    auto in = std::ifstream{entry.path(), std::ios::binary};
    out.emplace(entry.path().filename().string(), std::string{std::istreambuf_iterator<char>{in}, {}});
  }
  return out;
}

auto ids(std::vector<store::file_run> const& runs) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& run : runs) {
    out.push_back(run.id_);
  }
  return out;
}

auto listed(fs::path const& path, store::run_filter const& filter = {}) -> std::vector<store::file_run> {
  auto found = store::runs_in_file(path, filter);
  INFO((found ? std::string_view{} : found.error().message()));
  REQUIRE(found.has_value());
  return std::move(*found);
}

auto refusal(fs::path const& path) -> store::error_code {
  auto const found = store::runs_in_file(path);
  REQUIRE_FALSE(found.has_value());
  INFO(found.error().message());
  return found.error().code();
}

// A folder of one test, removed with it.
class folder {
  fs::path _path;

public:
  folder() {
    // The temporary folder as the test found it: `temporary_folder` points the code under test at another.
    static auto const base    = fs::temp_directory_path();
    auto              pattern = (base / "engine-offline-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _path = pattern;
  }
  ~folder() {
    auto ignored = std::error_code{};
    fs::permissions(_path, fs::perms::owner_all, fs::perm_options::add, ignored);
    fs::remove_all(_path, ignored);
  }
  folder(folder const&)                    = delete;
  auto operator=(folder const&) -> folder& = delete;

  [[nodiscard]] auto path() const -> fs::path const& {
    return _path;
  }
};

// The system's temporary folder for one test, so that what is left in it can be seen. Each test case is its own process.
class temporary_folder {
  folder      _folder;
  std::string _was;

public:
  temporary_folder() {
    auto const* was = ::getenv("TMPDIR");
    _was            = was == nullptr ? "" : was;
    REQUIRE(::setenv("TMPDIR", _folder.path().c_str(), 1) == 0);
  }
  ~temporary_folder() {
    if (_was.empty()) {
      ::unsetenv("TMPDIR");
    } else {
      ::setenv("TMPDIR", _was.c_str(), 1);
    }
  }
  temporary_folder(temporary_folder const&)                    = delete;
  auto operator=(temporary_folder const&) -> temporary_folder& = delete;

  [[nodiscard]] auto path() const -> fs::path const& {
    return _folder.path();
  }
  [[nodiscard]] auto empty() const -> bool {
    return fs::is_empty(_folder.path());
  }
};

// What the temporary folder holds when a statement reads the runs, on any connection opened after `watch`, and what
// happens to the files at that moment.
struct watched {
  fs::path                              folder_;
  std::vector<std::vector<std::string>> seen_;
  std::function<void()>                 during_;
};

auto& watch_state() {
  static auto state = watched{};
  return state;
}

auto on_statement(unsigned /*kind*/, void* /*context*/, void* statement, void* /*text*/) -> int {
  auto const* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
  if (sql != nullptr && std::string_view{sql}.contains("workflow_runs")) {
    if (!watch_state().folder_.empty()) {
      auto names = std::vector<std::string>{};
      for (auto const& entry : fs::recursive_directory_iterator(watch_state().folder_)) {
        names.push_back(entry.path().filename().string());
      }
      watch_state().seen_.push_back(std::move(names));
    }
    if (watch_state().during_) {
      std::exchange(watch_state().during_, {})();
    }
  }
  return 0;
}

extern "C" auto watch_connection(sqlite3* opened, char** /*message*/, sqlite3_api_routines const* /*api*/) -> int {
  return sqlite3_trace_v2(opened, SQLITE_TRACE_STMT, on_statement, nullptr);
}

auto watch(watched state) -> void {
  watch_state() = std::move(state);
  REQUIRE(sqlite3_auto_extension(reinterpret_cast<void (*)()>(watch_connection)) == SQLITE_OK);
}

auto unwatch() -> void {
  sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(watch_connection));
  watch_state() = {};
}

// Puts back the time a file was last written, as a tool that keeps times does.
auto put_back_time(fs::path const& path, auto&& change) -> void {
  struct ::stat was{};
  REQUIRE(::stat(path.c_str(), &was) == 0);
  change();
#ifdef __APPLE__
  auto const times = std::array{was.st_atimespec, was.st_mtimespec};
#else
  auto const times = std::array{was.st_atim, was.st_mtim};
#endif
  REQUIRE(::utimensat(AT_FDCWD, path.c_str(), times.data(), 0) == 0);
}

} // namespace

TEST_CASE("the runs of a database file of every schema are listed and nothing is made beside it", "[store][offline]") {
  for (auto version = std::uint64_t{1}; version <= store::schema_version(); ++version) {
    INFO("schema " << version);
    auto const space = folder{};
    auto const path  = space.path() / "engine.db";
    make_schema(path, version);
    {
      auto database = connection{path};
      seed(database);
    }
    auto const was = contents(space.path());
    REQUIRE(was.size() == 1U);

    auto const all = listed(path);
    CHECK(ids(all) == std::vector{id(1), id(2), id(3), id(4), id(5)});
    REQUIRE(all.size() == 5U);
    CHECK(all[0].root_run_id_ == id(1));
    CHECK(all[0].workflow_ == "build");
    CHECK(all[0].version_ == 2U);
    CHECK(all[0].status_ == store::run_status::waiting_user);
    CHECK(all[0].status_name_ == "waiting_user");
    CHECK(all[0].principals_ == std::vector<std::string>{"ada", "bo"});
    CHECK(all[1].root_run_id_ == id(1));
    CHECK(all[4].principals_.empty());

    CHECK(ids(listed(path, {.live_only_ = true})) == std::vector{id(1), id(5)});
    CHECK(ids(listed(path, {.status_ = store::run_status::failed})) == std::vector{id(3)});
    CHECK(contents(space.path()) == was);
  }
}

TEST_CASE("a status this engine does not know is listed as not ended", "[store][offline]") {
  auto const space = folder{};
  auto const path  = space.path() / "engine.db";
  make_schema(path, store::schema_version());
  {
    auto database = connection{path};
    seed(database);
    database.execute("pragma ignore_check_constraints = 1;" + run_row(6, 6, "waiting_for_rain"));
  }
  auto const live = listed(path, {.live_only_ = true});
  REQUIRE(ids(live) == std::vector{id(1), id(5), id(6)});
  CHECK_FALSE(live[2].status_.has_value());
  CHECK(live[2].status_name_ == "waiting_for_rain");
  CHECK(listed(path).size() == 6U);
  CHECK(listed(path, {.status_ = store::run_status::pending}).size() == 1U);
}

TEST_CASE("a database file with its log is read from a copy that is removed before a row is read", "[store][offline]") {
  auto const temporary = temporary_folder{};
  auto const space     = folder{};
  auto const path      = space.path() / "engine.db";
  make_schema(path, store::schema_version());
  auto writer = connection{path};
  writer.execute("pragma wal_autocheckpoint = 0");
  seed(writer);
  REQUIRE(fs::file_size(space.path() / "engine.db-wal") > 0U);

  SECTION("a writer has it open and is idle, and holds the daemon lock") {
    auto const lock = ::open((path.string() + ".serve.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    REQUIRE(lock >= 0);
    REQUIRE(::flock(lock, LOCK_EX | LOCK_NB) == 0);
    auto const was = contents(space.path());
    CHECK(listed(path).size() == 5U);
    CHECK(contents(space.path()) == was);
    ::close(lock);
  }
  SECTION("what a killed writer leaves, with no shared memory") {
    auto const left = folder{};
    fs::copy_file(path, left.path() / "engine.db");
    fs::copy_file(path.string() + "-wal", left.path() / "engine.db-wal");
    auto const was = contents(left.path());
    CHECK(listed(left.path() / "engine.db").size() == 5U);
    CHECK(contents(left.path()) == was);
  }
  SECTION("a link, whose log lies beside the file it leads to") {
    auto const link = folder{};
    fs::create_symlink(path, link.path() / "engine.db");
    auto const was = contents(space.path());
    CHECK(listed(link.path() / "engine.db").size() == 5U);
    CHECK(contents(space.path()) == was);
    CHECK(std::ranges::distance(fs::directory_iterator{link.path()}, fs::directory_iterator{}) == 1);
  }
  SECTION("a file and log that may only be read") {
    auto const left = folder{};
    fs::copy_file(path, left.path() / "engine.db");
    fs::copy_file(path.string() + "-wal", left.path() / "engine.db-wal");
    for (auto const* name : {"engine.db", "engine.db-wal"}) {
      fs::permissions(left.path() / name, fs::perms::owner_read, fs::perm_options::replace);
    }
    fs::permissions(left.path(), fs::perms::owner_write, fs::perm_options::remove);
    CHECK(listed(left.path() / "engine.db").size() == 5U);
  }
  SECTION("no row is read while the copy has a name") {
    watch({.folder_ = temporary.path(), .seen_ = {}, .during_ = {}});
    CHECK(listed(path).size() == 5U);
    auto const seen = watch_state().seen_;
    unwatch();
    REQUIRE_FALSE(seen.empty());
    for (auto const& names : seen) {
      CHECK(names.empty());
    }
  }
  CHECK(temporary.empty());
}

TEST_CASE("a log that is empty leaves the file as it is, and one of another database is taken as the file's",
          "[store][offline]") {
  auto const temporary = temporary_folder{};
  auto const space     = folder{};
  auto const path      = space.path() / "engine.db";
  make_schema(path, store::schema_version());
  {
    auto database = connection{path};
    seed(database);
  }

  SECTION("empty") {
    std::ofstream{path.string() + "-wal"};
    auto const was = contents(space.path());
    CHECK(listed(path).size() == 5U);
    CHECK(contents(space.path()) == was);
  }
  SECTION("of another database, and holding all of it: the answer is the pair's, as SQLite opens it") {
    auto const other = folder{};
    make_schema(other.path() / "engine.db", store::schema_version());
    auto writer = connection{other.path() / "engine.db"};
    writer.execute("pragma wal_autocheckpoint = 0");
    writer.execute("vacuum");
    writer.execute(definition_row() + run_row(9, 9, "pending"));
    fs::copy_file(other.path() / "engine.db-wal", space.path() / "engine.db-wal");
    auto const was = contents(space.path());
    CHECK(ids(listed(path)) == std::vector{id(9)});
    CHECK(contents(space.path()) == was);
  }
  SECTION("not a log at all") {
    std::ofstream{path.string() + "-wal"} << std::string(5000, 'x');
    auto const was = contents(space.path());
    CHECK(listed(path).size() == 5U);
    CHECK(contents(space.path()) == was);
  }
  CHECK(temporary.empty());
}

TEST_CASE("a run without its definition is listed, with no workflow", "[store][offline]") {
  auto const space = folder{};
  auto const path  = space.path() / "engine.db";
  make_schema(path, store::schema_version());
  {
    auto database = connection{path};
    seed(database);
    // Another program can leave such a row: the engine's own writes keep foreign keys on, and this connection does not.
    auto       row   = run_row(6, 6, "running");
    auto const where = row.find(definition);
    row.replace(where, std::string_view{definition}.size(), id(99));
    database.execute("pragma foreign_keys = off;" + row);
  }
  auto const live = listed(path, {.live_only_ = true});
  REQUIRE(ids(live) == std::vector{id(1), id(5), id(6)});
  CHECK(live[0].workflow_ == "build");
  CHECK(live[2].workflow_.empty());
  CHECK(live[2].version_ == 0U);
  CHECK(live[2].status_ == store::run_status::running);
  CHECK(listed(path).size() == 6U);
}

TEST_CASE("a log or journal that is there and cannot be read is not taken for none", "[store][offline]") {
  auto const temporary = temporary_folder{};
  auto const space     = folder{};
  auto const path      = space.path() / "engine.db";
  make_schema(path, store::schema_version());
  {
    auto database = connection{path};
    seed(database);
  }
  for (auto const* suffix : {"-wal", "-journal"}) {
    INFO(suffix);
    auto const beside = fs::path{path.string() + suffix};

    fs::create_symlink(space.path() / "not-copied", beside);
    CHECK(refusal(path) == store::error_code::io);
    fs::remove(beside);

    fs::create_symlink(beside, beside);
    CHECK(refusal(path) == store::error_code::io);
    fs::remove(beside);

    fs::create_directory(beside);
    CHECK(refusal(path) == store::error_code::io);
    fs::remove(beside);

    REQUIRE(::mkfifo(beside.c_str(), 0600) == 0);
    CHECK(refusal(path) == store::error_code::io);
    fs::remove(beside);

    std::ofstream{beside};
    fs::permissions(beside, fs::perms::none, fs::perm_options::replace);
    if (::access(beside.c_str(), R_OK) != 0) {
      CHECK(refusal(path) == store::error_code::io);
    }
    fs::remove(beside);
  }
  // A link to a log that is there is read as the log.
  std::ofstream{space.path() / "empty"};
  fs::create_symlink(space.path() / "empty", path.string() + "-wal");
  CHECK(listed(path).size() == 5U);
  CHECK(temporary.empty());
}

TEST_CASE("a file changed during the read is seen although its size and time are the same", "[store][offline]") {
  auto const space = folder{};
  auto const path  = space.path() / "engine.db";
  make_schema(path, store::schema_version());
  {
    auto database = connection{path};
    seed(database);
  }
  auto during = std::function<void()>{};

  SECTION("written in place") {
    during = [&path] {
      put_back_time(path, [&path] {
        // The last byte, written again as it was.
        auto file = std::fstream{path, std::ios::binary | std::ios::in | std::ios::out};
        file.seekg(-1, std::ios::end);
        auto const byte = static_cast<char>(file.get());
        file.seekp(-1, std::ios::end);
        file.put(byte);
      });
    };
  }
  SECTION("replaced by another file") {
    during = [&path] {
      put_back_time(path, [&path] {
        auto const other = fs::path{path.string() + ".other"};
        fs::copy_file(path, other);
        fs::rename(other, path);
      });
    };
  }

  watch({.folder_ = {}, .seen_ = {}, .during_ = std::move(during)});
  auto const code = refusal(path);
  unwatch();
  CHECK(code == store::error_code::conflict);
}

TEST_CASE("a database with a log needs a temporary folder, and says so", "[store][offline]") {
  auto const temporary = temporary_folder{};
  auto const space     = folder{};
  auto const path      = space.path() / "engine.db";
  make_schema(path, store::schema_version());
  std::ofstream{path.string() + "-wal"};
  REQUIRE(::setenv("TMPDIR", (temporary.path() / "gone").c_str(), 1) == 0);
  auto const found = store::runs_in_file(path);
  REQUIRE_FALSE(found.has_value());
  CHECK(found.error().code() == store::error_code::io);
  CHECK(found.error().message().contains("temporary folder"));
  CHECK(found.error().message().contains("TMPDIR"));
}

TEST_CASE("a database file in a folder that may not be written is listed", "[store][offline]") {
  auto const space = folder{};
  auto const path  = space.path() / "engine ?#%.db";
  make_schema(path, store::schema_version());
  {
    auto database = connection{path};
    seed(database);
  }
  fs::permissions(space.path(), fs::perms::owner_write, fs::perm_options::remove);
  CHECK(listed(path).size() == 5U);
}

TEST_CASE("a file that holds no runs of this engine is refused by its kind", "[store][offline]") {
  auto const temporary = temporary_folder{};
  auto const space     = folder{};
  auto const path      = space.path() / "file";
  auto const write     = [&path](std::string_view text) {
    auto out = std::ofstream{path, std::ios::binary};
    out << text;
  };

  SECTION("no file") {
    CHECK(refusal(path) == store::error_code::not_found);
    CHECK(fs::is_empty(space.path()));
    return;
  }
  SECTION("not SQLite") {
    write("this is a text file, longer than a database's first words\n");
    CHECK(refusal(path) == store::error_code::not_database);
  }
  SECTION("an empty file") {
    write("");
    CHECK(refusal(path) == store::error_code::not_engine_database);
  }
  SECTION("a database of something else") {
    {
      auto database = connection{path};
      database.execute("create table workflow_runs (id)");
    }
    CHECK(refusal(path) == store::error_code::not_engine_database);
  }
  SECTION("a newer schema") {
    make_schema(path, store::schema_version());
    {
      auto database = connection{path};
      database.execute("insert into _engine_migrations (version, description, success, checksum, execution_time) "
                       "values (9999, 'later', 1, x'00', 0)");
    }
    CHECK(refusal(path) == store::error_code::missing_migration);
  }
  SECTION("a damaged database") {
    write(std::string{"SQLite format 3\0", 16} + std::string(4080, 'x'));
    CHECK(refusal(path) == store::error_code::io);
  }
  SECTION("a folder") {
    fs::create_directory(path);
    CHECK(refusal(path) == store::error_code::io);
    return;
  }
  SECTION("a file that may not be read") {
    make_schema(path, store::schema_version());
    fs::permissions(path, fs::perms::none, fs::perm_options::replace);
    if (::access(path.c_str(), R_OK) == 0) {
      SKIP("this process may read any file");
    }
    CHECK(refusal(path) == store::error_code::io);
    fs::permissions(path, fs::perms::owner_all, fs::perm_options::replace);
  }
  CHECK(std::ranges::distance(fs::directory_iterator{space.path()}, fs::directory_iterator{}) == 1);
  CHECK(temporary.empty());
}

TEST_CASE("a database a writer keeps changing is answered whole or not at all", "[store][offline]") {
  auto const space = folder{};
  auto const path  = space.path() / "engine.db";
  make_schema(path, store::schema_version());
  auto writer = connection{path};
  seed(writer);
  auto writes = std::jthread{[&writer](std::stop_token const& stop) {
    // Two runs in each transaction: an answer with an odd number of the added runs is torn.
    for (auto number = 100; !stop.stop_requested() && number < 100'000; number += 2) {
      if (!writer.attempt("begin;" + run_row(number, number, "pending") + run_row(number + 1, number + 1, "pending") +
                          "commit;")) {
        return;
      }
    }
  }};
  for (auto attempt = 0; attempt < 100; ++attempt) {
    auto const found = store::runs_in_file(path);
    if (!found) {
      INFO(found.error().message());
      REQUIRE(found.error().code() == store::error_code::conflict);
    } else {
      REQUIRE((found->size() - 5U) % 2U == 0U);
    }
  }
}
