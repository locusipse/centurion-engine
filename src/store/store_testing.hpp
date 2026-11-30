// Database fixtures for the store's colocated tests, also used by other modules' tests. Include after
// `import centurion.engine.store;` and `import std;`.
//
// `memory_database` is the default: a uniquely named in-memory database on SQLite's memdb VFS,
// shared by every connection that opens its path, and kept alive for the fixture's lifetime by a
// keeper connection, so a test can open, close and open it again. Raw `sqlite3_open_v2` calls work
// on its path too, because the build interprets URIs (SQLITE_USE_URI).
//
// `file_database` is a SQLite file in its own temporary directory. Use it where the claim is about
// the file: committed state surviving a reopen as a new process would see it, WAL mode, or
// contention between connections under the busy timeout.
#pragma once

#include <sqlite3.h>

namespace centurion::engine::store::testing {

/// A named in-memory database, alive while the fixture is.
class memory_database {
  std::filesystem::path _path;
  sqlite3*              _keeper{};

  static auto next_suffix() -> std::uint64_t {
    static std::atomic<std::uint64_t> counter{0};
    return counter.fetch_add(1, std::memory_order_relaxed);
  }

public:
  /// Creates the database; @p name only makes failures easier to read.
  explicit memory_database(std::string_view name = "store")
      : _path(std::format("file:/centurion-engine-{}-{}?vfs=memdb", name, next_suffix())) {
    auto const opened =
        sqlite3_open_v2(_path.c_str(), &_keeper, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI, nullptr);
    if (opened != SQLITE_OK) {
      auto const message = std::format("cannot create in-memory database {}: {}", _path.string(), sqlite3_errstr(opened));
      sqlite3_close(_keeper);
      throw std::runtime_error(message);
    }
  }
  ~memory_database() {
    sqlite3_close(_keeper);
  }
  memory_database(memory_database const&)                    = delete;
  auto operator=(memory_database const&) -> memory_database& = delete;

  /// The path to pass as `store::options::path_` or to `sqlite3_open_v2`.
  [[nodiscard]] auto database_path() const -> std::filesystem::path const& {
    return _path;
  }
};

/// Serves @p activity_type under every effect class, for a claim in a test about leases, fences or
/// evidence rather than about which process serves what (ADR-0010).
inline auto every_effect(std::string activity_type) -> std::vector<served_activity> {
  std::vector<served_activity> pairs;
  for (auto const effect : {activity_effect::pure, activity_effect::idempotent, activity_effect::reconcilable,
                            activity_effect::at_most_once, activity_effect::unsafe}) {
    pairs.push_back(served_activity{.activity_type_ = activity_type, .effect_ = effect});
  }
  return pairs;
}

/// A database file in its own temporary directory, removed with the fixture.
class file_database {
  std::filesystem::path _directory;

public:
  /// Creates the directory; the file appears when the database is first opened.
  explicit file_database(std::string_view name = "store")
      : _directory(std::filesystem::temp_directory_path() /
                   std::format("centurion-engine-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_directory);
  }
  ~file_database() {
    std::error_code ignored;
    std::filesystem::remove_all(_directory, ignored);
  }
  file_database(file_database const&)                    = delete;
  auto operator=(file_database const&) -> file_database& = delete;

  /// The database file's path.
  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _directory / "engine.db";
  }
};

} // namespace centurion::engine::store::testing
