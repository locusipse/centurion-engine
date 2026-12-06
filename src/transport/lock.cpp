/// @file
/// @brief The daemon lock and the paths derived from a database.
module;

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

module centurion.engine.transport;

import std;

namespace centurion::engine::transport {

namespace {

// How long a busy lock is retried before it counts as held: a probe holds it shared for microseconds.
constexpr auto lock_retry_window = std::chrono::milliseconds{250};
constexpr auto lock_retry_step   = std::chrono::milliseconds{5};

auto with_suffix(std::filesystem::path const& database, std::string_view suffix) -> std::filesystem::path {
  return std::filesystem::path{database.string() + std::string{suffix}};
}

auto system_error(std::string_view what, std::filesystem::path const& path) -> error {
  return error{error_code::system, std::format("{} {}: {}", what, path.string(), std::strerror(errno))};
}

// Reads the pid the holder wrote, or 0.
auto recorded_pid(int descriptor) -> int {
  auto       buffer = std::array<char, 32>{};
  auto const read   = ::pread(descriptor, buffer.data(), buffer.size() - 1, 0);
  if (read <= 0) {
    return 0;
  }
  auto pid = 0;
  std::from_chars(buffer.data(), buffer.data() + read, pid);
  return pid;
}

} // namespace

auto lock_path(std::filesystem::path const& database) -> std::filesystem::path {
  return with_suffix(database, ".serve.lock");
}

auto socket_path(std::filesystem::path const& database) -> std::filesystem::path {
  return with_suffix(database, ".sock");
}

daemon_lock::daemon_lock(int descriptor, std::filesystem::path database) noexcept
    : _descriptor(descriptor), _database(std::move(database)) {
}

auto daemon_lock::acquire(std::filesystem::path const& database) -> std::expected<daemon_lock, error> {
  auto const path       = lock_path(database);
  auto const descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (descriptor < 0) {
    return std::unexpected(system_error("cannot open the daemon lock", path));
  }
  auto const deadline = std::chrono::steady_clock::now() + lock_retry_window;
  while (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
    if (errno != EWOULDBLOCK || std::chrono::steady_clock::now() >= deadline) {
      auto const busy    = errno == EWOULDBLOCK;
      auto const pid     = busy ? recorded_pid(descriptor) : 0;
      auto       failure = busy ? error{error_code::conflict, pid > 0 ? std::format("database is served by pid {}", pid)
                                                                      : std::string{"database is served by another process"}}
                                : system_error("cannot lock", path);
      ::close(descriptor);
      return std::unexpected(std::move(failure));
    }
    std::this_thread::sleep_for(lock_retry_step);
  }
  auto const pid = std::to_string(::getpid());
  if (::ftruncate(descriptor, 0) != 0 || ::pwrite(descriptor, pid.data(), pid.size(), 0) != static_cast<::ssize_t>(pid.size())) {
    auto failure = system_error("cannot record the pid in", path);
    ::close(descriptor);
    return std::unexpected(std::move(failure));
  }
  return daemon_lock{descriptor, database};
}

daemon_lock::~daemon_lock() {
  if (_descriptor >= 0) {
    // Empty the pid first, so a probe that wins the race to the file never names a process that has let go.
    static_cast<void>(::ftruncate(_descriptor, 0));
    ::close(_descriptor);
  }
}

daemon_lock::daemon_lock(daemon_lock&& other) noexcept
    : _descriptor(std::exchange(other._descriptor, -1)), _database(std::move(other._database)) {
}

auto daemon_lock::operator=(daemon_lock&& other) noexcept -> daemon_lock& {
  if (this != &other) {
    if (_descriptor >= 0) {
      ::close(_descriptor);
    }
    _descriptor = std::exchange(other._descriptor, -1);
    _database   = std::move(other._database);
  }
  return *this;
}

auto daemon_lock::database() const noexcept -> std::filesystem::path const& {
  return _database;
}

auto served_by(std::filesystem::path const& database) -> std::optional<int> {
  auto const descriptor = ::open(lock_path(database).c_str(), O_RDONLY | O_CLOEXEC);
  if (descriptor < 0) {
    return std::nullopt;
  }
  auto held = std::optional<int>{};
  if (::flock(descriptor, LOCK_SH | LOCK_NB) != 0) {
    if (errno == EWOULDBLOCK) {
      held = recorded_pid(descriptor);
    }
  } else {
    ::flock(descriptor, LOCK_UN);
  }
  ::close(descriptor);
  return held;
}

} // namespace centurion::engine::transport
