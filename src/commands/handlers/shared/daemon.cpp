/// @file
/// @brief Implements client mode and the three ways to run: a start or a mutation goes through
/// the daemon `--daemon` chooses, starting one on demand under `auto`, and `--wait` follows the run over its socket.
module;

#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

module centurion.engine.commands.handlers.shared;

import std;
import centurion.engine.client;
import centurion.engine.extension;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.engine.version;
import centurion.engine.wire;

namespace centurion::engine::commands::handlers {

namespace {

// How long a follow may sit on the socket before the wait loop checks the run again.
constexpr auto follow_slice = std::chrono::seconds{5};
// How often a join waits for a daemon that holds its lock but doesn't answer yet (starting or retiring).
constexpr auto join_retry = std::chrono::milliseconds{20};
// The client name the daemon logs.
constexpr auto client_name = std::string_view{"centurion-engine-commands"};

auto database_of(context const& invocation) -> std::filesystem::path {
  return invocation.options_.database_.path_;
}

auto code_name(client::error_code code) -> std::string_view {
  switch (code) {
  case client::error_code::invalid:
    return "invalid";
  case client::error_code::not_found:
    return "not_found";
  case client::error_code::conflict:
    return "conflict";
  case client::error_code::fenced:
    return "fenced";
  case client::error_code::resource_exhausted:
    return "resource_exhausted";
  case client::error_code::unavailable:
    return "unavailable";
  case client::error_code::unsupported:
    return "unsupported";
  case client::error_code::internal:
    return "internal";
  case client::error_code::connect:
  case client::error_code::closed:
  case client::error_code::timeout:
  case client::error_code::protocol:
    break;
  }
  return {};
}

// A refusal prints as `<code>: <message>`, as the in-process commands print a durable refusal; a broken connection
// prints its message alone.
auto failure_exit(context& invocation, client::error const& failed) -> exit_code {
  auto const code = code_name(failed.code());
  return refuse(invocation, failed.code() == client::error_code::invalid ? exit_code::usage : exit_code::failure,
                std::format("error: {}{}{}", code, code.empty() ? "" : ": ", failed.message()));
}

// A daemon that is going away: it closed the connection, or answered `unavailable` while retiring.
auto went_away(client::error const& failed) -> bool {
  return failed.code() == client::error_code::connect || failed.code() == client::error_code::closed ||
         failed.code() == client::error_code::unavailable;
}

// Reads @p run_id from the file, as every read-only command does, and prints it.
auto show(context& invocation, std::string_view run_id) -> std::expected<store::workflow_run, exit_code> {
  auto host = open_runtime(invocation);
  if (!host) {
    return std::unexpected(fail(invocation, host.error()));
  }
  auto run = host->workflows().run(run_id);
  if (!run || !*run) {
    return std::unexpected(fail(invocation, std::format("workflow run {} cannot be read back", run_id)));
  }
  print_run(invocation, **run);
  return std::move(**run);
}

// The first activity group of @p run_id that nothing serves, as "type (effect)".
auto unserved(client::connection& daemon, std::string_view run_id) -> std::expected<std::optional<std::string>, client::error> {
  auto pending = daemon.call("activity.pending", std::format(R"({{"run_id":"{}"}})", run_id));
  if (!pending) {
    return std::unexpected(pending.error());
  }
  auto document = json::document::parse(*pending);
  if (!document) {
    return std::optional<std::string>{};
  }
  auto groups = document->at_key("groups").and_then([](json::value found) { return found.get_array(); });
  if (!groups) {
    return std::optional<std::string>{};
  }
  for (auto const group : *groups) {
    auto served = group.at_key("served").and_then([](json::value found) { return found.get<bool>(); });
    if (served && !*served) {
      auto type   = group.at_key("type").and_then([](json::value found) { return found.get<std::string>(); });
      auto effect = group.at_key("effect").and_then([](json::value found) { return found.get<std::string>(); });
      return std::optional{std::format("{} ({})", type.value_or("?"), effect.value_or("?"))};
    }
  }
  return std::optional<std::string>{};
}

// The running executable, for the default daemon command and to resolve a bare program name next to it.
auto own_executable() -> std::optional<std::filesystem::path> {
#if defined(__APPLE__)
  auto size = std::uint32_t{0};
  static_cast<void>(::_NSGetExecutablePath(nullptr, &size));
  auto buffer = std::string(size, '\0');
  if (::_NSGetExecutablePath(buffer.data(), &size) != 0) {
    return std::nullopt;
  }
  buffer.resize(std::strlen(buffer.c_str()));
  auto ignored  = std::error_code{};
  auto resolved = std::filesystem::canonical(buffer, ignored);
  return ignored ? std::filesystem::path{buffer} : resolved;
#else
  auto ignored  = std::error_code{};
  auto resolved = std::filesystem::read_symlink("/proc/self/exe", ignored);
  if (ignored) {
    return std::nullopt;
  }
  return resolved;
#endif
}

// The contracts this binary serves, digested as its daemon's `welcome.contracts` is.
auto own_contracts(context const& invocation) -> std::string {
  auto names = std::vector<std::string>{};
  if (invocation.options_.extensions_) {
    for (auto const& contract : invocation.options_.extensions_->authorized_contracts()) {
      names.push_back(contract.qualified_name_);
    }
  }
  return transport::contracts_digest(names);
}

// The connection a request goes over under @p mode, or none to act in-process.
auto connect_for(context& invocation) -> std::expected<std::optional<client::connection>, exit_code> {
  auto const mode = invocation.daemon_.mode_;
  if (mode == daemon_mode::never) {
    return std::optional<client::connection>{};
  }
  if (!wire::valid_scope(invocation.principal_)) {
    return std::unexpected(
        refuse(invocation, exit_code::usage,
               std::format("error: a daemon serves this database, and --principal '{}' can't name a daemon caller: "
                           "use 1 to 64 of a-z, 0-9, '.', '_' and '-'",
                           invocation.principal_)));
  }
  auto const database = database_of(invocation);
  auto const connect  = client::connect_options{
      .scope_ = invocation.principal_, .client_ = std::string{client_name}, .timeout_ = std::chrono::seconds{5}};
  if (mode == daemon_mode::automatic) {
    auto command = daemon_command(invocation);
    if (command.empty()) {
      return std::unexpected(refuse(invocation, exit_code::failure,
                                    "error: unavailable: cannot find this binary's own executable to start a daemon"));
    }
    auto joined = client::start_or_join(client::start_options{.database_  = database,
                                                              .command_   = std::move(command),
                                                              .idle_exit_ = invocation.daemon_.idle_exit_,
                                                              .wait_      = invocation.daemon_.wait_,
                                                              .server_    = daemon_server(invocation),
                                                              .contracts_ = own_contracts(invocation),
                                                              .schema_    = store::schema_version(),
                                                              .connect_   = connect});
    if (!joined) {
      return std::unexpected(failure_exit(invocation, joined.error()));
    }
    return std::optional{std::move(*joined)};
  }
  // join: the daemon that holds the lock, if it serves this program's schema: it is told apart before anything is
  // sent, since only what follows the request, reading the database, meets the schema. Its name, version and contracts
  // may differ: another program's daemon of one schema serves this one. One that holds it but doesn't answer yet is starting or
  // retiring: wait for it to answer, or for its lock to go, and then act in-process.
  auto const deadline = std::chrono::steady_clock::now() + invocation.daemon_.wait_;
  while (true) {
    if (!transport::served_by(database)) {
      return std::optional<client::connection>{};
    }
    auto joined = client::connection::open(client::daemon_socket(database), connect);
    if (joined) {
      auto const compatible = client::check_compatible(
          *joined, client::start_options{.database_ = database, .command_ = {}, .schema_ = store::schema_version()});
      if (!compatible) {
        return std::unexpected(failure_exit(invocation, compatible.error()));
      }
      return std::optional{std::move(*joined)};
    }
    if (!went_away(joined.error()) && joined.error().code() != client::error_code::timeout) {
      return std::unexpected(failure_exit(invocation, joined.error()));
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return std::unexpected(
          refuse(invocation, exit_code::failure,
                 std::format("error: unavailable: the daemon serving {} didn't answer within {}; see {}", database.string(),
                             invocation.daemon_.wait_, client::daemon_log(database).string())));
    }
    std::this_thread::sleep_for(join_retry);
  }
}

struct answered {
  client::connection daemon_;
  std::string        result_;
};

// Says, after an error that follows a request which was sent and not answered, that the request may have been carried
// out, and which command shows it, for the same database and principal.
auto say_may_have_run(context& invocation, std::string_view op, std::string const& args_json) -> void {
  auto shows = std::string{"interaction list"};
  if (op.starts_with("run.start")) {
    shows = "run list --all";
  } else if (op.starts_with("run.")) {
    auto const document = json::document::parse(args_json);
    auto const run = document ? document->at_key("run_id").and_then([](json::value found) { return found.get<std::string>(); })
                              : std::unexpected(document.error());
    shows          = run ? std::format("run history {}", *run) : std::string{"run list --all"};
  }
  auto const as = invocation.principal_ == "local" ? std::string{} : std::format(" --principal {}", invocation.principal_);
  invocation.err_ << std::format("the request may have been carried out: `{} --database {}{}` shows it\n", shows,
                                 database_of(invocation).string(), as);
}

// Sends one request. A daemon that goes away before it answers is asked once more, through `connect_for` again: under
// `auto` that starts the next daemon, under `join` it waits for the lock to go and answers none. The request carries
// its key, so asking again is safe.
auto send(context& invocation, std::string_view op, std::string const& args_json)
    -> std::expected<std::optional<answered>, exit_code> {
  for (auto attempt = 0;; ++attempt) {
    auto daemon = connect_for(invocation);
    if (!daemon) {
      if (attempt > 0) {
        say_may_have_run(invocation, op, args_json);
      }
      return std::unexpected(daemon.error());
    }
    if (!*daemon) {
      return std::optional<answered>{};
    }
    auto result = (*daemon)->call(op, args_json);
    if (result) {
      return std::optional{answered{.daemon_ = std::move(**daemon), .result_ = std::move(*result)}};
    }
    if (attempt == 0 && went_away(result.error())) {
      continue;
    }
    auto const code = failure_exit(invocation, result.error());
    // No answer in time: the daemon has the request and may yet act on it.
    if (result.error().code() == client::error_code::timeout || (attempt > 0 && went_away(result.error()))) {
      say_may_have_run(invocation, op, args_json);
    }
    return std::unexpected(code);
  }
}

} // namespace

auto daemon_pid(context const& invocation) -> std::optional<int> {
  return transport::served_by(database_of(invocation));
}

auto through_daemon(context const& invocation, bool local) -> bool {
  switch (local ? daemon_mode::never : invocation.daemon_.mode_) {
  case daemon_mode::never:
    return false;
  case daemon_mode::join:
    return daemon_pid(invocation).has_value();
  case daemon_mode::automatic:
    return true;
  }
  return false;
}

auto refuse_local(context& invocation, bool local) -> std::optional<exit_code> {
  if (!local && invocation.daemon_.mode_ != daemon_mode::never) {
    return std::nullopt;
  }
  if (auto const pid = daemon_pid(invocation)) {
    return fail(invocation, std::format("conflict: database is served by pid {}; {} is refused while a daemon serves it", *pid,
                                        local ? "--local" : "--daemon never"));
  }
  return std::nullopt;
}

auto refuse_lineage(context& invocation, std::optional<std::string> const& lineage) -> std::optional<exit_code> {
  if (!lineage || !through_daemon(invocation)) {
    return std::nullopt;
  }
  return refuse(invocation, exit_code::usage,
                "error: --lineage isn't served through a daemon; act in-process with --daemon never");
}

auto daemon_command(context const& invocation) -> std::vector<std::string> {
  auto command = invocation.daemon_.command_;
  auto self    = own_executable();
  if (command.empty()) {
    if (!self) {
      return {};
    }
    return {self->string(), "serve"};
  }
  // A binary that ships its daemon resolves it next to its own executable first, then on PATH.
  if (self && !command.front().empty() && !command.front().contains('/')) {
    auto const beside = self->parent_path() / command.front();
    if (::access(beside.c_str(), X_OK) == 0) {
      command.front() = beside.string();
    }
  }
  return command;
}

auto daemon_server(context const& invocation) -> std::string {
  return invocation.daemon_.server_.empty() ? std::format("centurion-engine {}", version::to_string(version::current))
                                            : invocation.daemon_.server_;
}

auto mutate_through_daemon(context& invocation, std::string_view op, std::string const& args_json)
    -> std::expected<std::optional<std::string>, exit_code> {
  auto sent = send(invocation, op, args_json);
  if (!sent) {
    return std::unexpected(sent.error());
  }
  if (!*sent) {
    return std::optional<std::string>{};
  }
  return std::optional{std::move((*sent)->result_)};
}

auto start_through_daemon(context& invocation, std::string_view op, std::string const& args_json, bool wait,
                          std::chrono::milliseconds timeout) -> std::optional<exit_code> {
  auto sent = send(invocation, op, args_json);
  if (!sent) {
    return sent.error();
  }
  if (!*sent) {
    return std::nullopt;
  }
  auto& daemon   = (*sent)->daemon_;
  auto  document = json::document::parse((*sent)->result_);
  auto  run_id   = document ? document->at_pointer("/run/id").and_then([](json::value found) { return found.get<std::string>(); })
                            : std::unexpected(document.error());
  if (!run_id) {
    return fail(invocation, "the daemon's answer names no run");
  }
  if (!wait) {
    auto shown = show(invocation, *run_id);
    return shown ? exit_code::ok : shown.error();
  }

  // Follow in slices: a slice that sees an activity scheduled ends early, so a run waiting on an activity nothing
  // serves is reported at once, as in-process `--wait` does.
  auto const deadline = std::chrono::steady_clock::now() + timeout;
  auto       cursor   = std::uint64_t{0};
  while (true) {
    auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (left <= std::chrono::milliseconds::zero()) {
      return fail(invocation, std::format("workflow run {} did not settle in time", *run_id));
    }
    auto scheduled = false;
    auto ended     = daemon.follow(
        *run_id, cursor, true,
        [&](std::string_view event) {
          scheduled = event.contains(R"("type":"activity.scheduled")");
          return !scheduled;
        },
        std::min<std::chrono::milliseconds>(left, follow_slice));
    if (!ended) {
      if (ended.error().code() == client::error_code::timeout) {
        continue; // the slice ran out: check the run's activities, then follow on
      }
      return failure_exit(invocation, ended.error());
    }
    cursor = ended->cursor_;
    if (ended->reason_ == wire::end_reason::terminal) {
      auto shown = show(invocation, *run_id);
      return shown ? run_exit(shown->status_) : shown.error();
    }
    if (ended->reason_ != wire::end_reason::cancelled && ended->reason_ != wire::end_reason::lagging) {
      return fail(invocation, "the daemon stopped while the run was followed");
    }
    if (scheduled) {
      auto blocked = unserved(daemon, *run_id);
      if (!blocked) {
        return failure_exit(invocation, blocked.error());
      }
      if (*blocked) {
        auto shown = show(invocation, *run_id);
        if (!shown) {
          return shown.error();
        }
        return refuse(invocation, exit_code::run_waiting,
                      std::format("blocked: it waits on activity type {}, which the daemon doesn't serve", **blocked));
      }
    }
  }
}

} // namespace centurion::engine::commands::handlers
