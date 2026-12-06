/// @file
/// @brief Implements client mode (ADR-0014): a start goes through the daemon that serves the database, and `--wait`
/// follows the run over its socket.
module centurion.engine.commands.handlers.shared;

import std;
import centurion.engine.client;
import centurion.engine.transport;
import centurion.engine.wire;

namespace centurion::engine::commands::handlers {

namespace {

// How long a follow may sit on the socket before the wait loop checks the run again.
constexpr auto follow_slice = std::chrono::seconds{5};

auto database_of(context const& invocation) -> std::filesystem::path {
  return invocation.options_.database_.path_;
}

auto failure_exit(context& invocation, client::error const& failed) -> exit_code {
  invocation.err_ << "error: " << failed.message() << '\n';
  return failed.code() == client::error_code::invalid ? exit_code::usage : exit_code::failure;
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

} // namespace

auto daemon_pid(context const& invocation) -> std::optional<int> {
  return transport::served_by(database_of(invocation));
}

auto refuse_local(context& invocation, bool local) -> std::optional<exit_code> {
  if (!local) {
    return std::nullopt;
  }
  if (auto const pid = daemon_pid(invocation)) {
    return fail(invocation,
                std::format("conflict: database is served by pid {}; --local is refused while a daemon serves it", *pid));
  }
  return std::nullopt;
}

auto start_through_daemon(context& invocation, std::string_view op, std::string const& args_json, bool wait,
                          std::chrono::milliseconds timeout) -> exit_code {
  if (!wire::valid_scope(invocation.principal_)) {
    invocation.err_ << std::format("error: a daemon serves this database, and --principal '{}' can't name a daemon caller: "
                                   "use 1 to 64 of a-z, 0-9, '.', '_' and '-' (ADR-0027)\n",
                                   invocation.principal_);
    return exit_code::usage;
  }
  auto daemon = client::connection::open(
      transport::socket_path(database_of(invocation)),
      {.scope_ = invocation.principal_, .client_ = "centurion-workflow", .timeout_ = std::chrono::seconds{5}});
  if (!daemon) {
    return failure_exit(invocation, daemon.error());
  }
  auto started = daemon->call(op, args_json);
  if (!started) {
    return failure_exit(invocation, started.error());
  }
  auto document = json::document::parse(*started);
  auto run_id   = document ? document->at_pointer("/run/id").and_then([](json::value found) { return found.get<std::string>(); })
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
    auto ended     = daemon->follow(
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
      auto blocked = unserved(*daemon, *run_id);
      if (!blocked) {
        return failure_exit(invocation, blocked.error());
      }
      if (*blocked) {
        auto shown = show(invocation, *run_id);
        if (!shown) {
          return shown.error();
        }
        invocation.err_ << std::format("blocked: it waits on activity type {}, which the daemon doesn't serve\n", **blocked);
        return exit_code::run_waiting;
      }
    }
  }
}

} // namespace centurion::engine::commands::handlers
