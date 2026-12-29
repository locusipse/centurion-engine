/// @file
/// @brief Starting a daemon on demand and holding it: the client's half of the on-demand lifecycle.
module;

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

module centurion.engine.client;

import std;
import centurion.engine.json;
import centurion.engine.wire;

namespace centurion::engine::client {

namespace {

// How often a waiting client tries the socket again.
constexpr auto connect_retry = std::chrono::milliseconds{20};
// How long a client lets a daemon it started take the lock before it starts another. An extra one is harmless: it
// finds the lock taken and exits at once.
constexpr auto restart_after = std::chrono::milliseconds{500};
// How long a hold's release may take before the connection is closed anyway, which releases it too.
constexpr auto release_timeout = std::chrono::seconds{1};
// Descriptors above this are not closed in a started daemon; first-party descriptors are close-on-exec anyway.
constexpr auto max_inherited_descriptor = 4096L;
// How long a client waits to hear whether the daemon command could run.
constexpr auto exec_report_timeout = std::chrono::milliseconds{2000};

auto with_suffix(std::filesystem::path const& database, std::string_view suffix) -> std::filesystem::path {
  return std::filesystem::path{database.string() + std::string{suffix}};
}

// Whether a process holds the daemon lock (`<database>.serve.lock`), probed as `transport::served_by` does: a shared
// lock taken and dropped at once. The client never holds it longer.
auto lock_held(std::filesystem::path const& database) -> bool {
  auto const descriptor = ::open(with_suffix(database, ".serve.lock").c_str(), O_RDONLY | O_CLOEXEC);
  if (descriptor < 0) {
    return false;
  }
  auto held = false;
  if (::flock(descriptor, LOCK_SH | LOCK_NB) != 0) {
    held = errno == EWOULDBLOCK;
  } else {
    ::flock(descriptor, LOCK_UN);
  }
  ::close(descriptor);
  return held;
}

// Runs the daemon command detached: a child starts a session and forks the daemon, then exits, so the daemon is
// nobody's child and outlives the caller. The daemon's standard input is /dev/null and its output goes to the log. A
// close-on-exec pipe reports whether the daemon's exec failed.
auto launch(start_options const& options) -> std::expected<void, error> {
  auto words = std::vector<std::string>{options.command_.front(), "--database", options.database_.string()};
  words.insert(words.end(), std::next(options.command_.begin()), options.command_.end());
  words.emplace_back("--idle-exit");
  words.push_back(std::format("{}ms", options.idle_exit_.count()));
  auto argv = std::vector<char*>{};
  for (auto& word : words) {
    argv.push_back(word.data());
  }
  argv.push_back(nullptr);
  auto const log = daemon_log(options.database_).string();

  auto report = std::array<int, 2>{};
  if (::pipe(report.data()) != 0) {
    return std::unexpected(error{error_code::unavailable, std::format("cannot start the daemon: {}", std::strerror(errno))});
  }
  ::fcntl(report[0], F_SETFD, FD_CLOEXEC);
  ::fcntl(report[1], F_SETFD, FD_CLOEXEC);
  auto const child = ::fork();
  if (child < 0) {
    auto failure = error{error_code::unavailable, std::format("cannot start the daemon: {}", std::strerror(errno))};
    ::close(report[0]);
    ::close(report[1]);
    return std::unexpected(std::move(failure));
  }
  if (child == 0) {
    // Only async-signal-safe calls from here to exec.
    ::close(report[0]);
    ::setsid();
    auto const daemon = ::fork();
    if (daemon != 0) {
      ::_exit(daemon < 0 ? 1 : 0);
    }
    ::signal(SIGPIPE, SIG_DFL);
    auto const input  = ::open("/dev/null", O_RDONLY);
    auto const output = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (input < 0 || output < 0 || ::dup2(input, STDIN_FILENO) < 0 || ::dup2(output, STDOUT_FILENO) < 0 ||
        ::dup2(output, STDERR_FILENO) < 0) {
      auto const failed = errno;
      static_cast<void>(::write(report[1], &failed, sizeof failed));
      ::_exit(127);
    }
    auto const limit = std::min(::sysconf(_SC_OPEN_MAX), max_inherited_descriptor);
    for (auto descriptor = 3L; descriptor < limit; ++descriptor) {
      if (descriptor != report[1]) {
        ::close(static_cast<int>(descriptor));
      }
    }
    ::execvp(argv.front(), argv.data());
    auto const failed = errno;
    static_cast<void>(::write(report[1], &failed, sizeof failed));
    ::_exit(127);
  }
  ::close(report[1]);
  auto status = 0;
  while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
  }
  // The pipe reads end of file once the daemon has exec'd: every copy of its write end was close-on-exec. Another
  // thread's child could inherit a copy between pipe() and fcntl(), so the wait is bounded.
  auto failed = 0;
  auto read   = ::ssize_t{};
  auto ready  = ::pollfd{.fd = report[0], .events = POLLIN, .revents = 0};
  if (::poll(&ready, 1, static_cast<int>(exec_report_timeout.count())) > 0) {
    do {
      read = ::read(report[0], &failed, sizeof failed);
    } while (read < 0 && errno == EINTR);
  }
  ::close(report[0]);
  if (read == static_cast<::ssize_t>(sizeof failed)) {
    return std::unexpected(error{error_code::unavailable,
                                 std::format("cannot run the daemon command {}: {}", words.front(), std::strerror(failed))});
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return std::unexpected(error{error_code::unavailable, "cannot start the daemon: its session could not fork"});
  }
  return {};
}

} // namespace

auto check_compatible(connection const& joined, start_options const& options) -> std::expected<void, error> {
  auto const& welcome = joined.welcome();
  auto        what    = std::string{};
  if (options.server_ && welcome.server_ != *options.server_) {
    what = std::format("is \"{}\", not \"{}\"", welcome.server_, *options.server_);
  } else if (options.schema_ && welcome.schema_ != *options.schema_) {
    what = welcome.schema_ == 0 ? std::format("names no schema, so it is older than this program (schema {})", *options.schema_)
                                : std::format("serves schema {}, not {}", welcome.schema_, *options.schema_);
  } else if (options.contracts_ && welcome.contracts_ != *options.contracts_) {
    what = std::format("serves contracts {}, not {}", welcome.contracts_.empty() ? "unknown" : welcome.contracts_,
                       *options.contracts_);
  } else {
    return {};
  }
  return std::unexpected(
      error{error_code::conflict, std::format("the daemon serving {} {}; stop it (daemon.stop, `serve stop --database {}`) "
                                              "once its work allows, and try again",
                                              options.database_.string(), what, options.database_.string())});
}

auto daemon_socket(std::filesystem::path const& database) -> std::filesystem::path {
  return with_suffix(database, ".sock");
}

auto daemon_log(std::filesystem::path const& database) -> std::filesystem::path {
  return with_suffix(database, ".serve.log");
}

auto start_or_join(start_options const& options) -> std::expected<connection, error> {
  if (options.command_.empty() || options.command_.front().empty()) {
    return std::unexpected(error{error_code::invalid, "no daemon command to start"});
  }
  if (options.database_.empty()) {
    return std::unexpected(error{error_code::invalid, "no database to serve"});
  }
  auto const socket   = daemon_socket(options.database_);
  auto const deadline = std::chrono::steady_clock::now() + options.wait_;
  auto       started  = std::optional<std::chrono::steady_clock::time_point>{};
  while (true) {
    auto connect = options.connect_;
    connect.timeout_ =
        std::max(std::chrono::milliseconds{1}, std::min(connect.timeout_, std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                              deadline - std::chrono::steady_clock::now())));
    auto joined = connection::open(socket, connect);
    if (joined) {
      if (auto compatible = check_compatible(*joined, options); !compatible) {
        return std::unexpected(compatible.error());
      }
      return joined;
    }
    // Nothing listens: no daemon, one still starting, or one retiring (its socket is gone). A daemon that closes a
    // connection it just accepted is retiring too. Anything else is an answer.
    auto const code = joined.error().code();
    if (code != error_code::connect && code != error_code::closed && code != error_code::unavailable &&
        code != error_code::timeout) {
      return std::unexpected(joined.error());
    }
    auto const now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return std::unexpected(
          error{error_code::unavailable, std::format("no daemon answered on {} within {}; see {}", socket.string(), options.wait_,
                                                     daemon_log(options.database_).string())});
    }
    // The lock decides: a free lock means no daemon serves or is starting, so start one. Losers of a race exit at once.
    if (!lock_held(options.database_) && (!started || now - *started >= restart_after)) {
      if (auto launched = launch(options); !launched) {
        return std::unexpected(launched.error());
      }
      started = now;
    }
    std::this_thread::sleep_for(connect_retry);
  }
}

hold::hold(connection held_on, std::string id) noexcept : _connection(std::move(held_on)), _id(std::move(id)) {
}

auto hold::take(connection held_on, std::string_view reason) -> std::expected<hold, error> {
  auto args = json::writer{};
  args.begin_object().key("reason").value(reason).end_object();
  auto args_json = args.finish();
  if (!args_json) {
    return std::unexpected(error{error_code::invalid, std::string{args_json.error().message()}});
  }
  auto answer = held_on.call("daemon.hold", *args_json);
  if (!answer) {
    return std::unexpected(answer.error());
  }
  auto document = json::document::parse(*answer);
  if (!document) {
    return std::unexpected(error{error_code::protocol, "the daemon's daemon.hold result is not JSON"});
  }
  auto id = document->at_key("hold_id").and_then([](json::value const& found) { return found.get<std::string_view>(); });
  if (!id || id->empty()) {
    return std::unexpected(error{error_code::protocol, "the daemon's daemon.hold result names no hold_id"});
  }
  return hold{std::move(held_on), std::string{*id}};
}

hold::~hold() {
  static_cast<void>(release());
}

hold::hold(hold&& other) noexcept : _connection(std::move(other._connection)), _id(std::exchange(other._id, {})) {
}

auto hold::operator=(hold&& other) noexcept -> hold& {
  if (this != &other) {
    static_cast<void>(release());
    _connection = std::move(other._connection);
    _id         = std::exchange(other._id, {});
  }
  return *this;
}

auto hold::id() const noexcept -> std::string const& {
  return _id;
}

auto hold::release() -> std::expected<void, error> {
  if (_id.empty()) {
    return {};
  }
  auto args = json::writer{};
  args.begin_object().key("hold_id").value(_id).end_object();
  _id            = {};
  auto args_json = args.finish();
  if (!args_json) {
    return std::unexpected(error{error_code::invalid, std::string{args_json.error().message()}});
  }
  auto answer = _connection.call("daemon.release", *args_json, release_timeout);
  if (!answer) {
    return std::unexpected(answer.error());
  }
  return {};
}

namespace {

// The string member @p key of a result, or empty.
auto result_text(std::string_view result_json, std::string_view key) -> std::string {
  auto const document = json::document::parse(result_json);
  if (!document) {
    return {};
  }
  auto const found = document->at_key(key).and_then([](json::value const& value) { return value.get<std::string_view>(); });
  return found ? std::string{*found} : std::string{};
}

auto request_args(std::string_view request_id) -> std::expected<std::string, error> {
  auto args = json::writer{};
  args.begin_object().key("request_id").value(request_id).end_object();
  auto text = args.finish();
  if (!text) {
    return std::unexpected(error{error_code::invalid, std::string{text.error().message()}});
  }
  return std::move(*text);
}

} // namespace

pool_slot::pool_slot(connection held_on, std::string id) noexcept : _connection(std::move(held_on)), _id(std::move(id)) {
}

auto pool_slot::take(connection held_on, std::vector<pool_use> const& uses, std::string_view label, std::stop_token stop,
                     std::chrono::milliseconds poll) -> std::expected<pool_slot, error> {
  auto args = json::writer{};
  args.begin_object().key("label").value(label).key("uses").begin_object();
  for (auto const& use : uses) {
    args.key(use.pool_).value(std::uint64_t{use.slots_});
  }
  args.end_object().end_object();
  auto args_json = args.finish();
  if (!args_json) {
    return std::unexpected(error{error_code::invalid, std::string{args_json.error().message()}});
  }
  auto answer = held_on.call("pool.acquire", *args_json);
  if (!answer) {
    return std::unexpected(answer.error());
  }
  auto id = result_text(*answer, "request_id");
  if (id.empty()) {
    return std::unexpected(error{error_code::protocol, "the daemon's pool.acquire result names no request_id"});
  }
  auto state = result_text(*answer, "state");
  // From here the object gives the request back on every way out.
  auto out    = pool_slot{std::move(held_on), std::move(id)};
  auto asking = request_args(out._id);
  if (!asking) {
    return std::unexpected(asking.error());
  }
  std::mutex                  mutex;
  std::condition_variable_any stopped;
  while (state != "held") {
    {
      auto lock = std::unique_lock{mutex};
      stopped.wait_for(lock, stop, poll, [] { return false; });
    }
    if (stop.stop_requested()) {
      return std::unexpected(error{error_code::timeout, "stopped waiting for a slot"});
    }
    auto seen = out._connection.call("pool.status", *asking);
    if (!seen) {
      return std::unexpected(seen.error());
    }
    state = result_text(*seen, "state");
  }
  return out;
}

pool_slot::~pool_slot() {
  static_cast<void>(release());
}

pool_slot::pool_slot(pool_slot&& other) noexcept : _connection(std::move(other._connection)), _id(std::exchange(other._id, {})) {
}

auto pool_slot::operator=(pool_slot&& other) noexcept -> pool_slot& {
  if (this != &other) {
    static_cast<void>(release());
    _connection = std::move(other._connection);
    _id         = std::exchange(other._id, {});
  }
  return *this;
}

auto pool_slot::id() const noexcept -> std::string const& {
  return _id;
}

auto pool_slot::check() -> std::expected<void, error> {
  auto args = request_args(_id);
  if (!args) {
    return std::unexpected(args.error());
  }
  auto answer = _connection.call("pool.status", *args);
  if (!answer) {
    return std::unexpected(answer.error());
  }
  if (result_text(*answer, "state") != "held") {
    return std::unexpected(error{error_code::not_found, "the slots are not held"});
  }
  return {};
}

auto pool_slot::release() -> std::expected<void, error> {
  if (_id.empty()) {
    return {};
  }
  auto args = request_args(_id);
  _id       = {};
  if (!args) {
    return std::unexpected(args.error());
  }
  auto answer = _connection.call("pool.release", *args, release_timeout);
  if (!answer) {
    return std::unexpected(answer.error());
  }
  return {};
}

} // namespace centurion::engine::client
