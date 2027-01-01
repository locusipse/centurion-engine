/// @file
/// @brief Reads the runs of a database file, without a runtime and without writing beside it.
///
/// SQLite itself makes files beside a database in WAL mode that it reads, so the file is not opened as it lies: one
/// with no log or journal is opened as a file that does not change, and one with either from a private copy.
module;

#include <sqlite3.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>

module centurion.engine.store;

import std;
import :detail;

namespace centurion::engine::store {

namespace {

namespace fs = std::filesystem;

using detail::is_terminal;
using detail::parse_status;

/// The database, and what SQLite may leave beside it that holds a part of it.
constexpr auto parts = std::array<std::string_view, 3>{"", "-wal", "-journal"};

auto part(fs::path const& database, std::string_view suffix) -> fs::path {
  auto out = database;
  out += suffix;
  return out;
}

auto refuse(error_code code, fs::path const& database, std::string_view why) -> std::unexpected<error> {
  return std::unexpected(error(code, std::format("cannot list the runs of {}: {}", database.string(), why)));
}

auto changed(fs::path const& database) -> std::unexpected<error> {
  return refuse(error_code::conflict, database, "it changed while it was read; stop its writers, or try again");
}

// What a file was at one moment. A write changes its size or times, and another file in its place has another identity;
// the change time is the one a tool cannot put back.
struct mark {
  bool         there_{};
  std::int64_t device_{};
  std::int64_t inode_{};
  std::int64_t size_{};
  std::int64_t written_{};
  std::int64_t changed_{};

  auto operator==(mark const&) const -> bool = default;
};

auto nanoseconds(struct ::timespec const& time) -> std::int64_t {
  return (static_cast<std::int64_t>(time.tv_sec) * 1'000'000'000) + time.tv_nsec;
}

using all_marks = std::array<mark, parts.size()>;

// The marks of the database and of what lies beside it. A part is absent only when there is no entry of its name:
// a link to nowhere or anything but a file is something SQLite might have meant to read, and is refused.
auto marks(fs::path const& database) -> std::expected<all_marks, std::string> {
  auto out = all_marks{};
  for (auto at = std::size_t{0}; at < parts.size(); ++at) {
    auto const path  = part(database, parts[at]);
    auto const cause = [&path](std::string_view why) {
      return std::unexpected(std::format("{} cannot be read: {}", path.string(), why));
    };
    struct ::stat found{};
    if (::lstat(path.c_str(), &found) != 0) {
      if (errno == ENOENT) {
        continue;
      }
      return cause(std::system_category().message(errno));
    }
    if (S_ISLNK(found.st_mode) && ::stat(path.c_str(), &found) != 0) {
      return cause(std::system_category().message(errno));
    }
    if (!S_ISREG(found.st_mode)) {
      return cause("it is not a file");
    }
#ifdef __APPLE__
    auto const written = nanoseconds(found.st_mtimespec);
    auto const altered = nanoseconds(found.st_ctimespec);
#else
    auto const written = nanoseconds(found.st_mtim);
    auto const altered = nanoseconds(found.st_ctim);
#endif
    out[at] = mark{.there_   = true,
                   .device_  = static_cast<std::int64_t>(found.st_dev),
                   .inode_   = static_cast<std::int64_t>(found.st_ino),
                   .size_    = static_cast<std::int64_t>(found.st_size),
                   .written_ = written,
                   .changed_ = altered};
  }
  return out;
}

// Whether the files are still what they were; one that can no longer be looked at has changed too.
auto unchanged(fs::path const& database, all_marks const& before) -> bool {
  auto const now = marks(database);
  return now && *now == before;
}

// A folder only its owner may open, removed with this object or before.
class private_folder {
  fs::path _path;

public:
  private_folder() = default;
  ~private_folder() {
    remove();
  }
  private_folder(private_folder const&)                    = delete;
  auto operator=(private_folder const&) -> private_folder& = delete;

  auto make() -> std::expected<fs::path, std::string> {
    auto       error     = std::error_code{};
    auto const temporary = fs::temp_directory_path(error);
    auto const failed    = [](std::string_view why) {
      return std::unexpected(
          std::format("its log is read from a copy, and no temporary folder could be made for it ({}); check TMPDIR", why));
    };
    if (error) {
      return failed(error.message());
    }
    auto pattern = (temporary / std::format("{}XXXXXX", file_copy_prefix)).string();
    if (::mkdtemp(pattern.data()) == nullptr) {
      return failed(std::system_category().message(errno));
    }
    _path = pattern;
    return _path;
  }

  auto remove() noexcept -> void {
    if (!_path.empty()) {
      auto ignored = std::error_code{};
      fs::remove_all(_path, ignored);
      _path.clear();
    }
  }
};

struct close_connection {
  auto operator()(sqlite3* open) const noexcept -> void {
    sqlite3_close_v2(open);
  }
};

using connection = std::unique_ptr<sqlite3, close_connection>;

auto open_as(std::string const& name, int flags) -> std::expected<connection, std::string> {
  auto*      raw    = static_cast<sqlite3*>(nullptr);
  auto const result = sqlite3_open_v2(name.c_str(), &raw, flags, nullptr);
  auto       out    = connection{raw};
  if (result != SQLITE_OK) {
    return std::unexpected(std::string{raw != nullptr ? sqlite3_errmsg(raw) : sqlite3_errstr(result)});
  }
  return out;
}

// The URI that opens @p path as a file no one writes: no lock, no log, nothing made beside it.
auto unchanging(fs::path const& path) -> std::string {
  auto out = std::string{"file:"};
  for (auto const byte : path.string()) {
    if (byte == '%' || byte == '?' || byte == '#') {
      out += std::format("%{:02X}", static_cast<unsigned>(byte));
    } else {
      out += byte;
    }
  }
  return out + "?immutable=1";
}

auto text_of(sqlite3_stmt* row, int column) -> std::string {
  auto const* text = sqlite3_column_text(row, column);
  return text == nullptr
             ? std::string{}
             : std::string{reinterpret_cast<char const*>(text), static_cast<std::size_t>(sqlite3_column_bytes(row, column))};
}

// Calls @p each for every row of @p sql.
auto rows(sqlite3* open, std::string_view sql, std::invocable<sqlite3_stmt*> auto&& each) -> std::expected<void, std::string> {
  auto query = sqlite::statement{};
  if (!query.prepare(open, sql)) {
    return std::unexpected(std::string{sqlite3_errmsg(open)});
  }
  auto result = sqlite3_step(query.get());
  for (; result == SQLITE_ROW; result = sqlite3_step(query.get())) {
    each(query.get());
  }
  if (result != SQLITE_DONE) {
    return std::unexpected(std::string{sqlite3_errmsg(open)});
  }
  return {};
}

// The runs of an open database. It reads only columns every released schema has. A run whose definition is gone is still
// a run: it is listed with no workflow.
auto read_runs(sqlite3* open, fs::path const& database, run_filter const& filter) -> std::expected<std::vector<file_run>, error> {
  auto       tables = std::int64_t{0};
  auto const found  = rows(open, "SELECT count(*) FROM sqlite_schema WHERE type = 'table' AND name = '_engine_migrations'",
                           [&tables](sqlite3_stmt* row) { tables = sqlite3_column_int64(row, 0); });
  if (!found) {
    return refuse(error_code::io, database, found.error());
  }
  auto applied = std::int64_t{0};
  auto newest  = std::int64_t{0};
  if (tables != 0) {
    auto const versions = rows(open, "SELECT count(*), max(version) FROM _engine_migrations", [&](sqlite3_stmt* row) {
      applied = sqlite3_column_int64(row, 0);
      newest  = sqlite3_column_int64(row, 1);
    });
    if (!versions) {
      return refuse(error_code::io, database, versions.error());
    }
  }
  if (applied == 0) {
    return refuse(error_code::not_engine_database, database, "it has no engine schema");
  }
  if (std::cmp_greater(newest, schema_version())) {
    return refuse(error_code::missing_migration, database,
                  std::format("its schema {} is newer than this program's {}", newest, schema_version()));
  }

  auto       out  = std::vector<file_run>{};
  auto       last = std::string{};
  auto       kept = false;
  auto const read =
      rows(open,
           "SELECT r.id, r.root_run_id, d.name, d.version, r.status, o.principal FROM workflow_runs AS r "
           "LEFT JOIN workflow_definitions AS d ON d.id = r.definition_id LEFT JOIN run_owners AS o ON o.run_id = r.id "
           "ORDER BY r.created_at, r.id, o.id",
           [&](sqlite3_stmt* row) {
             auto id = text_of(row, 0);
             if (id != last) {
               last              = id;
               auto       name   = text_of(row, 4);
               auto const parsed = parse_status(name);
               auto const status = parsed ? std::optional{*parsed} : std::nullopt;
               auto const ended  = status && is_terminal(*status);
               kept              = !(filter.live_only_ && ended) && (!filter.status_ || status == filter.status_);
               if (kept) {
                 out.push_back(file_run{.id_          = std::move(id),
                                        .root_run_id_ = text_of(row, 1),
                                        .workflow_    = text_of(row, 2),
                                        .version_     = static_cast<std::uint64_t>(sqlite3_column_int64(row, 3)),
                                        .status_      = status,
                                        .status_name_ = std::move(name),
                                        .principals_  = {}});
               }
             }
             // A run with several owner rows for one principal names it once.
             if (kept && sqlite3_column_type(row, 5) != SQLITE_NULL) {
               auto principal = text_of(row, 5);
               if (!std::ranges::contains(out.back().principals_, principal)) {
                 out.back().principals_.push_back(std::move(principal));
               }
             }
           });
  if (!read) {
    return refuse(error_code::io, database, read.error());
  }
  return out;
}

// Reads a database that has a log or journal, from a copy of both. The copy is removed once SQLite holds it open, so
// that it has no name while rows are read, and a process stopped then leaves nothing.
auto read_from_copy(fs::path const& database, all_marks const& before, run_filter const& filter)
    -> std::expected<std::vector<file_run>, error> {
  auto       folder = private_folder{};
  auto const made   = folder.make();
  if (!made) {
    return refuse(error_code::io, database, made.error());
  }
  auto const copy = *made / "database";
  for (auto at = std::size_t{0}; at < parts.size(); ++at) {
    if (!before[at].there_) {
      continue;
    }
    auto error = std::error_code{};
    fs::copy_file(part(database, parts[at]), part(copy, parts[at]), error);
    if (!error) {
      // A copy takes the mode of what it copies, and SQLite writes into this one to read its log.
      fs::permissions(part(copy, parts[at]), fs::perms::owner_read | fs::perms::owner_write, error);
    }
    if (error) {
      if (!unchanged(database, before)) {
        return changed(database);
      }
      return refuse(error_code::io, database, std::format("it cannot be copied to be read: {}", error.message()));
    }
  }
  if (!unchanged(database, before)) {
    return changed(database);
  }

  auto open = open_as(copy.string(), SQLITE_OPEN_READWRITE);
  if (!open) {
    return refuse(error_code::io, database, open.error());
  }
  // With the file locked for this connection alone SQLite keeps the log's index in memory. The first read takes the log
  // in; from then on the open files are enough.
  auto const ignore = [](sqlite3_stmt*) {};
  for (auto const* sql : {"PRAGMA locking_mode = EXCLUSIVE", "BEGIN", "SELECT count(*) FROM sqlite_schema"}) {
    if (auto const done = rows(open->get(), sql, ignore); !done) {
      return refuse(error_code::io, database, done.error());
    }
  }
  folder.remove();
  return read_runs(open->get(), database, filter);
}

} // namespace

auto runs_in_file(std::filesystem::path const& database, run_filter const& filter)
    -> std::expected<std::vector<file_run>, error> {
  auto       failure = std::error_code{};
  auto const real    = fs::canonical(database, failure);
  if (failure) {
    return refuse(failure == std::errc::no_such_file_or_directory ? error_code::not_found : error_code::io, database,
                  failure.message());
  }
  if (!fs::is_regular_file(real, failure)) {
    return refuse(error_code::io, database, "it is not a file");
  }
  auto const found = marks(real);
  if (!found) {
    return refuse(error_code::io, database, found.error());
  }
  auto const& before = *found;
  {
    constexpr auto magic = std::string_view{"SQLite format 3\0", 16};
    auto           in    = std::ifstream{real, std::ios::binary};
    if (!in) {
      return refuse(error_code::io, database, "it cannot be opened for reading");
    }
    auto start = std::array<char, magic.size()>{};
    in.read(start.data(), start.size());
    auto const read = static_cast<std::size_t>(in.gcount());
    if (in.bad()) {
      return refuse(error_code::io, database, "it cannot be read");
    }
    if (read == 0) {
      return refuse(error_code::not_engine_database, database, "it is empty");
    }
    if (std::string_view{start.data(), read} != magic) {
      return refuse(error_code::not_database, database, "it is not a SQLite database");
    }
  }

  if (before[1].there_ || before[2].there_) {
    return read_from_copy(real, before, filter);
  }
  auto open = open_as(unchanging(real), SQLITE_OPEN_READONLY | SQLITE_OPEN_URI);
  if (!open) {
    return refuse(error_code::io, database, open.error());
  }
  auto out = read_runs(open->get(), database, filter);
  // Read without locks: a writer that came in the meantime makes what was read, or the failure to read it, worth nothing.
  if (!unchanged(real, before)) {
    return changed(database);
  }
  return out;
}

} // namespace centurion::engine::store
