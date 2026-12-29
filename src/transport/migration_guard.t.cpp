// Verifies that opening a database migrates nothing while another process's daemon serves it, with real second
// processes and a database of an earlier schema.
#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <sqlite3.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import std;

namespace {

namespace rt        = centurion::engine::runtime;
namespace st        = centurion::engine::store;
namespace transport = centurion::engine::transport;

class scratch {
public:
  std::filesystem::path path_;
  scratch() {
    auto pattern = (std::filesystem::temp_directory_path() / "centurion-guard-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    path_ = pattern;
  }
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(path_, ignored);
  }
  scratch(scratch const&)                                  = delete;
  auto               operator=(scratch const&) -> scratch& = delete;
  [[nodiscard]] auto database() const -> std::filesystem::path {
    return path_ / "engine.db";
  }
};

// How many of the engine's migrations @p database has not applied.
auto pending(std::filesystem::path const& database) -> std::size_t {
  auto opened = st::database::open({.path_ = database});
  REQUIRE(opened.has_value());
  auto status = st::engine_migrations().value().status(*opened);
  REQUIRE(status.has_value());
  return static_cast<std::size_t>(std::ranges::count_if(*status, [](auto const& each) { return !each.applied_; }));
}

// A database as the release before migration 14 left it: at migration 13.
auto at_version_13(std::filesystem::path const& database) -> void {
  auto opened = st::database::open({.path_ = database});
  REQUIRE(opened.has_value());
  REQUIRE(st::migrate(*opened).has_value());
  auto const migrations = st::engine_migrations().value();
  auto       version    = std::optional<std::int64_t>{};
  do {
    auto reverted = migrations.revert(*opened);
    REQUIRE((reverted.has_value() && reverted->has_value()));
    version = **reverted;
  } while (*version > 14);
}

auto open(std::filesystem::path const& database) -> std::expected<rt::runtime, rt::error> {
  return rt::runtime::open({.database_ = {.path_ = database}});
}

// Another process that holds the daemon lock of a database, as a daemon does, until it is released.
class other_daemon {
  int   _release{-1};
  pid_t _child{-1};

public:
  // With @p migrates_after, the process migrates the database that long after taking the lock, as a daemon does at
  // its own start.
  explicit other_daemon(std::filesystem::path const&             database,
                        std::optional<std::chrono::milliseconds> migrates_after = std::nullopt) {
    auto ready = std::array<int, 2>{};
    auto done  = std::array<int, 2>{};
    REQUIRE(::pipe(ready.data()) == 0);
    REQUIRE(::pipe(done.data()) == 0);
    _child = ::fork();
    REQUIRE(_child >= 0);
    if (_child == 0) {
      ::close(ready[0]);
      ::close(done[1]);
      auto lock = transport::daemon_lock::acquire(database);
      auto byte = char{lock ? 'y' : 'n'};
      static_cast<void>(::write(ready[1], &byte, 1));
      if (migrates_after) {
        std::this_thread::sleep_for(*migrates_after);
        if (!open(database)) {
          ::_exit(1);
        }
      }
      static_cast<void>(::read(done[0], &byte, 1)); // Until the test lets go.
      ::_exit(0);
    }
    ::close(ready[1]);
    ::close(done[0]);
    _release  = done[1];
    auto byte = char{};
    REQUIRE(::read(ready[0], &byte, 1) == 1);
    ::close(ready[0]);
    REQUIRE(byte == 'y');
  }
  ~other_daemon() {
    stop();
  }
  other_daemon(other_daemon const&)                    = delete;
  auto operator=(other_daemon const&) -> other_daemon& = delete;

  [[nodiscard]] auto pid() const -> pid_t {
    return _child;
  }
  auto stop() -> void {
    if (_child > 0) {
      ::close(_release);
      ::waitpid(_child, nullptr, 0);
      _child = -1;
    }
  }
  // Ends the process without letting it release anything itself.
  auto kill() -> void {
    REQUIRE(_child > 0);
    REQUIRE(::kill(_child, SIGKILL) == 0);
    stop();
  }
};

auto refusal(std::filesystem::path const& database) -> std::string {
  return std::format("a daemon is serving {0}; stop it (serve stop --database {0}), then run this again", database.string());
}

} // namespace

TEST_CASE("opening migrates nothing while another process serves the database", "[transport][migration]") {
  scratch space;
  at_version_13(space.database());
  auto const left = pending(space.database());
  REQUIRE(left >= 1U);
  auto daemon = other_daemon{space.database()};

  auto refused = open(space.database());
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == rt::error_code::conflict);
  CHECK(refused.error().message() == refusal(space.database()));
  CHECK(pending(space.database()) == left);

  // A program that only migrates is refused the same way.
  auto connection = st::database::open({.path_ = space.database()});
  REQUIRE(connection.has_value());
  auto migrated = st::migrate(*connection);
  REQUIRE_FALSE(migrated.has_value());
  CHECK(migrated.error().code() == st::error_code::conflict);
  CHECK(pending(space.database()) == left);

  // So is a new database a daemon has just taken, and a link to a served one.
  std::filesystem::create_symlink(space.database(), space.path_ / "link.db");
  CHECK_FALSE(open(space.path_ / "link.db").has_value());
  CHECK(pending(space.database()) == left);

  // A database in memory has no daemon.
  CHECK(open(":memory:").has_value());

  daemon.stop();
  CHECK(open(space.database()).has_value());
  CHECK(pending(space.database()) == 0U);
}

TEST_CASE("the daemon that holds the lock migrates at its own start", "[transport][migration]") {
  scratch space;
  at_version_13(space.database());
  auto lock = transport::daemon_lock::acquire(space.database());
  REQUIRE(lock.has_value());
  auto host = open(space.database());
  INFO((host ? std::string_view{} : host.error().message()));
  REQUIRE(host.has_value());
  CHECK(pending(space.database()) == 0U);
}

TEST_CASE("a served database with nothing pending opens as before", "[transport][migration]") {
  scratch space;
  REQUIRE(open(space.database()).has_value());
  auto daemon = other_daemon{space.database()};
  CHECK(open(space.database()).has_value());
}

TEST_CASE("the lock a killed daemon left refuses nothing", "[transport][migration]") {
  scratch space;
  at_version_13(space.database());
  auto       daemon = other_daemon{space.database()};
  auto const pid    = daemon.pid();
  daemon.kill();
  auto recorded = 0;
  std::ifstream(space.database().string() + ".serve.lock") >> recorded;
  REQUIRE(recorded == pid); // The file still names the dead process.
  CHECK(open(space.database()).has_value());
  CHECK(pending(space.database()) == 0U);
}

TEST_CASE("programs that open an old database at once all succeed", "[transport][migration]") {
  for (auto round = 0; round < 20; ++round) {
    scratch space;
    if (round % 2 == 0) {
      at_version_13(space.database()); // Else: no database yet.
    }
    auto gate = std::array<int, 2>{};
    REQUIRE(::pipe(gate.data()) == 0);
    auto children = std::vector<pid_t>{};
    for (auto index = 0; index < 4; ++index) {
      auto const child = ::fork();
      REQUIRE(child >= 0);
      if (child == 0) {
        ::close(gate[1]);
        auto byte = char{};
        static_cast<void>(::read(gate[0], &byte, 1)); // All start when the gate closes.
        auto host = open(space.database());
        if (!host) {
          std::println(std::cerr, "open: {}", host.error().message());
        }
        ::_exit(host ? 0 : 1);
      }
      children.push_back(child);
    }
    ::close(gate[0]);
    ::close(gate[1]);
    for (auto const child : children) {
      auto status = 0;
      REQUIRE(::waitpid(child, &status, 0) == child);
      INFO("round " << round);
      CHECK((WIFEXITED(status) && WEXITSTATUS(status) == 0));
    }
    CHECK(pending(space.database()) == 0U);
  }
}

TEST_CASE("no daemon can start while a migration runs", "[transport][migration]") {
  scratch space;
  at_version_13(space.database());
  // The migrating process is forked before this one opens a connection, which a child must not inherit, and waits.
  auto gate = std::array<int, 2>{};
  REQUIRE(::pipe(gate.data()) == 0);
  auto const migrating = ::fork();
  REQUIRE(migrating >= 0);
  if (migrating == 0) {
    ::close(gate[1]);
    auto byte = char{};
    static_cast<void>(::read(gate[0], &byte, 1));
    auto host = open(space.database());
    ::_exit(host ? 0 : 1);
  }
  ::close(gate[0]);
  // Another connection's write lock keeps the migration waiting in the middle of its work.
  sqlite3* blocker = nullptr;
  REQUIRE(sqlite3_open(space.database().c_str(), &blocker) == SQLITE_OK);
  REQUIRE(sqlite3_exec(blocker, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
  ::close(gate[1]);
  std::this_thread::sleep_for(std::chrono::milliseconds{700});
  auto daemon = transport::daemon_lock::acquire(space.database());
  CHECK_FALSE(daemon.has_value());
  REQUIRE(sqlite3_exec(blocker, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(blocker);
  auto status = 0;
  REQUIRE(::waitpid(migrating, &status, 0) == migrating);
  CHECK((WIFEXITED(status) && WEXITSTATUS(status) == 0));
  CHECK(pending(space.database()) == 0U);
  // And it is let go of when the migration is done.
  CHECK(transport::daemon_lock::acquire(space.database()).has_value());
}

TEST_CASE("a program that meets a new daemon at its own first start waits for it", "[transport][migration]") {
  scratch space;
  at_version_13(space.database());
  auto daemon = other_daemon{space.database(), std::chrono::milliseconds{300}};
  auto host   = open(space.database());
  INFO((host ? std::string_view{} : host.error().message()));
  CHECK(host.has_value());
  CHECK(pending(space.database()) == 0U);
}

TEST_CASE("a lock file that cannot be read refuses the migration", "[transport][migration]") {
  if (::geteuid() == 0) {
    SKIP("the superuser reads every file");
  }
  scratch space;
  at_version_13(space.database());
  auto const left = pending(space.database());
  auto const lock = space.database().string() + ".serve.lock";
  std::ofstream{lock} << "1";
  REQUIRE(::chmod(lock.c_str(), 0) == 0);
  auto refused = open(space.database());
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().message().contains(lock));
  CHECK(pending(space.database()) == left);
}
