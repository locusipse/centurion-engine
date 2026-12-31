/// @file
/// @brief Builds the engine's migrator from the embedded scripts, and keeps it from migrating under a daemon.
module;

#include <cerrno>
#include <fcntl.h>
#include <sqlite3.h>
#include <sys/file.h>
#include <unistd.h>

module centurion.engine.store;

import centurion.engine.crypto;
import std;
import :detail;

namespace centurion::engine::store {

namespace {

// Daemons of other processes held off one database: a shared lock on its daemon lock file, kept while it migrates.
class held_off {
  std::vector<int> _descriptors;

public:
  held_off() = default;
  ~held_off() {
    release();
  }
  held_off(held_off&& other) noexcept : _descriptors(std::exchange(other._descriptors, {})) {
  }
  auto operator=(held_off&&) -> held_off&      = delete;
  held_off(held_off const&)                    = delete;
  auto operator=(held_off const&) -> held_off& = delete;

  auto release() noexcept -> void {
    for (auto const descriptor : _descriptors) {
      ::close(descriptor);
    }
    _descriptors.clear();
  }

  // Takes the daemon lock of @p database (`<database>.serve.lock`) shared, so that no daemon can start on it. `false`
  // when another process's daemon holds it. A daemon writes its pid in the file and knows its own lock by it; the
  // kernel drops the lock of a process that ended, whatever the file still says.
  auto take(std::string const& database) -> std::expected<bool, error> {
    auto const path       = database + ".serve.lock";
    auto const descriptor = ::open(path.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
    auto const failed     = [&path] {
      return std::unexpected(
          error(error_code::io, std::format("cannot read the daemon lock {}: {}", path, std::system_category().message(errno))));
    };
    if (descriptor < 0) {
      return failed();
    }
    if (::flock(descriptor, LOCK_SH | LOCK_NB) == 0) {
      _descriptors.push_back(descriptor);
      return true;
    }
    if (errno != EWOULDBLOCK) {
      auto failure = failed();
      ::close(descriptor);
      return failure;
    }
    auto       text = std::array<char, 32>{};
    auto const read = ::pread(descriptor, text.data(), text.size() - 1, 0);
    auto       pid  = 0;
    if (read > 0) {
      std::from_chars(text.data(), text.data() + read, pid);
    }
    ::close(descriptor);
    return pid == ::getpid();
  }
};

// How long another process's daemon may be at its own first migration before it counts as one that will not do it.
constexpr auto daemon_patience = std::chrono::seconds{1};
constexpr auto daemon_poll     = std::chrono::milliseconds{20};

// With a migration pending, keeps other processes' daemons off the database until the answer is destroyed, since one of
// an older program would go on against a schema it does not know. Refuses when such a daemon serves it already, after
// giving one that is just starting the time to migrate its database itself.
auto hold_off_daemons(database& target, migrator const& migrations) -> std::expected<held_off, error> {
  auto const* file = target.is_open() ? sqlite3_db_filename(target.native_handle(), "main") : nullptr;
  if (file == nullptr || *file == '\0') {
    return held_off{}; // Closed, which the migrator reports, or in memory, which no daemon serves.
  }
  // A daemon's lock lies beside the path it was given, which may be a link to the file SQLite names.
  auto paths = std::vector<std::string>{std::string{file}};
  if (auto given = target.path().string(); !given.starts_with("file:") && given != paths.front()) {
    paths.insert(paths.begin(), std::move(given));
  }
  auto const deadline = std::chrono::steady_clock::now() + daemon_patience;
  while (true) {
    auto status = migrations.status(target);
    if (!status) {
      return std::unexpected(std::move(status.error()));
    }
    if (std::ranges::all_of(*status, [](auto const& migration) { return migration.applied_; })) {
      return held_off{};
    }
    auto held   = held_off{};
    auto served = std::optional<std::string>{};
    for (auto const& path : paths) {
      auto taken = held.take(path);
      if (!taken) {
        return std::unexpected(std::move(taken.error()));
      }
      if (!*taken) {
        served = path;
        break;
      }
    }
    if (!served) {
      return held;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return std::unexpected(
          error(error_code::conflict,
                std::format("a daemon is serving {0}; stop it (serve stop --database {0}), then run this again", *served)));
    }
    held.release();
    std::this_thread::sleep_for(daemon_poll);
  }
}

} // namespace

auto engine_migrations() -> std::expected<migrator, error> {
  auto const files = embedded_migration_files();
  return migrator::from_files(files, "centurion-engine:migrations", std::string{migrations_table});
}

auto default_admission_snapshots() -> std::pair<std::string_view, std::string_view> {
  return detail::bounded_default_admission_snapshots();
}

auto admission_snapshots(admission_budget const& budget) -> std::pair<std::string, std::string> {
  auto const source = [](admission_value const& value) -> std::string_view {
    switch (value.source_) {
    case admission_source::profile:
      return "profile";
    case admission_source::invocation:
      return "invocation";
    case admission_source::defaults:
      break;
    }
    return "defaults";
  };
  // The fingerprint binds the policy's times and the budget, in the validator's order (detail.cppm).
  auto const fingerprint = crypto::sha256_hex(std::format(
      "startup_timeout=30000;idle_grace=60000;graceful_shutdown=30000;force_stop_grace=5000;input_bytes={};"
      "result_bytes={};evidence_bytes={};activity_concurrency={};attempt_ceiling={};run_deadline={};token_limit=none;",
      budget.input_bytes_.amount_, budget.result_bytes_.amount_, budget.evidence_bytes_.amount_,
      budget.activity_concurrency_.amount_, budget.attempt_ceiling_.amount_, budget.run_deadline_ms_.amount_));
  auto       policy      = std::format(
      R"json({{"fingerprint":"{}","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,)json"
      R"json("provenance":{{"activity_concurrency":"{}","attempt_ceiling":"{}","evidence_bytes":"{}","force_stop_grace":"defaults",)json"
      R"json("graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"{}","result_bytes":"{}","run_deadline":"{}",)json"
      R"json("startup_timeout":"defaults","token_limit":"defaults"}},"startup_timeout_ms":30000,"version":1}})json",
      fingerprint, source(budget.activity_concurrency_), source(budget.attempt_ceiling_), source(budget.evidence_bytes_),
      source(budget.input_bytes_), source(budget.result_bytes_), source(budget.run_deadline_ms_));
  auto snapshot = std::format(
      R"json({{"activity_concurrency":{},"attempt_ceiling":{},"evidence_bytes":{},"input_bytes":{},"result_bytes":{},"run_deadline_ms":{}}})json",
      budget.activity_concurrency_.amount_, budget.attempt_ceiling_.amount_, budget.evidence_bytes_.amount_,
      budget.input_bytes_.amount_, budget.result_bytes_.amount_, budget.run_deadline_ms_.amount_);
  return {std::move(policy), std::move(snapshot)};
}

auto schema_version() -> std::uint64_t {
  // The scripts are embedded in the program, each named `NNNN_name.up.sql` or `.down.sql`.
  auto newest = std::uint64_t{0};
  for (auto const& file : embedded_migration_files()) {
    auto version = std::uint64_t{0};
    std::from_chars(file.name_.data(), file.name_.data() + file.name_.size(), version);
    newest = std::max(newest, version);
  }
  return newest;
}

auto migrate(database& target) -> std::expected<std::size_t, error> {
  // Before the daemon lock, which holding daemons off makes and takes.
  if (target.read_only()) {
    return std::unexpected(error(error_code::read_only, "migrate: the database is open for reading only"));
  }
  return engine_migrations().and_then([&target](migrator const& migrations) {
    auto const held = hold_off_daemons(target, migrations);
    return held ? migrations.run(target) : std::unexpected(held.error());
  });
}

auto check_schema(database& target) -> std::expected<void, error> {
  return engine_migrations()
      .and_then([&target](migrator const& migrations) { return migrations.status(target); })
      .and_then([&target](std::vector<sqlite::migration_status> const& status) -> std::expected<void, error> {
        if (std::ranges::all_of(status, &sqlite::migration_status::applied_)) {
          return {};
        }
        return std::unexpected(error(error_code::schema_older,
                                     std::format("{} has an older schema than this program's; open it for writing to migrate it",
                                                 target.path().string())));
      });
}

} // namespace centurion::engine::store
