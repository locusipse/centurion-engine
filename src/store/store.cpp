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

// Whether a process other than this one holds the daemon lock of @p database (`<database>.serve.lock`), probed as
// `transport::served_by` does: a shared lock taken and dropped at once. The holder writes its pid in the file, so a
// daemon knows its own lock; the kernel drops the lock of a process that ended, whatever the file still says.
auto served_by_another(std::string const& database) -> bool {
  auto const descriptor = ::open((database + ".serve.lock").c_str(), O_RDONLY | O_CLOEXEC);
  if (descriptor < 0) {
    return false;
  }
  auto other = false;
  if (::flock(descriptor, LOCK_SH | LOCK_NB) == 0) {
    ::flock(descriptor, LOCK_UN);
  } else if (errno == EWOULDBLOCK) {
    auto       text = std::array<char, 32>{};
    auto const read = ::pread(descriptor, text.data(), text.size() - 1, 0);
    auto       pid  = 0;
    if (read > 0) {
      std::from_chars(text.data(), text.data() + read, pid);
    }
    other = pid != ::getpid();
  }
  ::close(descriptor);
  return other;
}

// Refuses when a migration is pending and another process serves the database, since its daemon would go on against a
// schema it does not know.
auto refuse_under_a_daemon(database& target, migrator const& migrations) -> std::expected<void, error> {
  auto const* file = target.is_open() ? sqlite3_db_filename(target.native_handle(), "main") : nullptr;
  if (file == nullptr || *file == '\0') {
    return {}; // Closed, which the migrator reports, or in memory, which no daemon serves.
  }
  auto status = migrations.status(target);
  if (!status) {
    return std::unexpected(std::move(status.error()));
  }
  if (std::ranges::all_of(*status, [](auto const& migration) { return migration.applied_; })) {
    return {};
  }
  // A daemon's lock lies beside the path it was given, which may be a link to the file SQLite names.
  for (auto const& path : {target.path().string(), std::string{file}}) {
    if (served_by_another(path)) {
      return std::unexpected(
          error(error_code::conflict,
                std::format("a daemon is serving {0}; stop it (serve stop --database {0}), then run this again", path)));
    }
  }
  return {};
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

auto migrate(database& target) -> std::expected<std::size_t, error> {
  return engine_migrations().and_then([&target](migrator const& migrations) {
    return refuse_under_a_daemon(target, migrations).and_then([&] { return migrations.run(target); });
  });
}

} // namespace centurion::engine::store
