/// @file
/// @brief Implements the `serve` command family.
module;

#include <csignal>

module centurion.engine.commands.handlers.serve;

import std;
import centurion.engine.commands.context;
import centurion.engine.async;
import centurion.engine.commands.handlers.shared;
import centurion.engine.extension;
import centurion.engine.client;
import centurion.engine.json;
import centurion.engine.transport;
import centurion.engine.wire;

namespace centurion::engine::commands::handlers {

namespace {

std::atomic_bool stop_requested{false};

extern "C" auto request_stop(int) -> void {
  stop_requested.store(true);
}

// How often `serve stop` checks whether the daemon has exited.
constexpr auto stop_poll = std::chrono::milliseconds{20};

auto socket_options(context const& invocation) -> client::connect_options {
  return client::connect_options{.scope_   = wire::valid_scope(invocation.principal_) ? invocation.principal_ : "default",
                                 .client_  = "centurion-engine-commands",
                                 .timeout_ = std::chrono::seconds{5}};
}

// Connects to the daemon that holds the database's lock, waiting up to `--daemon-wait` for one that is starting.
// None when no daemon holds the lock.
auto connect_served(context& invocation) -> std::expected<std::optional<client::connection>, exit_code> {
  auto const database = std::filesystem::path{invocation.options_.database_.path_};
  auto const deadline = std::chrono::steady_clock::now() + invocation.daemon_.wait_;
  while (true) {
    if (!transport::served_by(database)) {
      return std::optional<client::connection>{};
    }
    auto joined = client::connection::open(client::daemon_socket(database), socket_options(invocation));
    if (joined) {
      return std::optional{std::move(*joined)};
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      invocation.err_ << std::format("error: unavailable: the daemon serving {} doesn't answer: {}\n", database.string(),
                                     joined.error().message());
      return std::unexpected(exit_code::failure);
    }
    std::this_thread::sleep_for(stop_poll);
  }
}

auto not_served(context& invocation, std::string_view json_text) -> exit_code {
  if (invocation.json_) {
    invocation.out_ << json_text << '\n';
  } else {
    invocation.out_ << std::format("no daemon serves {}\n", invocation.options_.database_.path_.string());
  }
  return exit_code::ok;
}

// ---------------------------------------------------------------------------
// handlers

auto serve(cli::arguments const& args, context& invocation) -> exit_code {
  auto options = transport::serve_options{};
  if (auto socket = args.value("socket")) {
    options.socket_ = *socket;
  }
  if (auto limit = args.value("max-frame-bytes")) {
    auto bytes               = std::size_t{};
    auto const [end, status] = std::from_chars(limit->data(), limit->data() + limit->size(), bytes);
    if (status != std::errc{} || end != limit->data() + limit->size()) {
      invocation.err_ << std::format("error: --max-frame-bytes is not a number: {}\n", *limit);
      return exit_code::usage;
    }
    options.max_frame_bytes_ = bytes;
  }
  options.server_ = daemon_server(invocation);
  if (auto cooldown = args.value("idle-exit")) {
    auto parsed = parse_duration(*cooldown);
    if (!parsed) {
      invocation.err_ << std::format("error: --idle-exit is not a duration such as 0, 500ms, 60s or 5m: {}\n", *cooldown);
      return exit_code::usage;
    }
    options.idle_exit_ = *parsed;
  }
  // One daemon per database (ADR-0014): take the lock before opening anything.
  auto const database = invocation.options_.database_.path_;
  auto       lock     = transport::daemon_lock::acquire(database);
  if (!lock) {
    auto const conflict = lock.error().code() == transport::error_code::conflict;
    invocation.err_ << std::format("error: {}{}\n", conflict ? "conflict: " : "", lock.error().message());
    return exit_code::failure;
  }
  // Remote contracts (ADR-0014, ADR-0028) are proxy extensions, registered before the runtime opens. The proxies wait
  // on their own executor, which outlives the runtime.
  auto proxies = std::optional<async::thread_executor>{};
  if (auto file = args.value("remote-contracts")) {
    auto contracts = transport::read_remote_contracts(*file);
    if (!contracts) {
      invocation.err_ << std::format("error: {}\n", contracts.error().message());
      return exit_code::usage;
    }
    if (!invocation.options_.extensions_) {
      invocation.options_.extensions_ = std::make_shared<extension::registry>();
    }
    proxies.emplace();
    auto hub = transport::worker_hub::create(std::move(*contracts), *invocation.options_.extensions_, *proxies,
                                             invocation.options_.lease_duration_);
    if (!hub) {
      invocation.err_ << std::format("error: {}\n", hub.error().message());
      return exit_code::usage;
    }
    options.workers_ = std::move(*hub);
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto recovered = host->recover();
  if (!recovered) {
    return fail(invocation, recovered.error());
  }
  invocation.err_ << std::format("recovered {} run(s): {} interrupted, {} resumed, {} admitted\n", recovered->scanned_,
                                 recovered->interrupted_, recovered->resumed_, recovered->admitted_);
  stop_requested.store(false);
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  if (auto started = host->start(); !started) {
    return fail(invocation, started.error());
  }
  auto listening = transport::server::start(*host, *lock, std::move(options));
  if (!listening) {
    static_cast<void>(host->stop());
    return fail(invocation, listening.error().message());
  }
  auto const idle_exit = options.idle_exit_;
  invocation.err_ << std::format("serving {} on {}; {}\n", database.string(), listening->socket().string(),
                                 idle_exit ? std::format("retiring after {} idle, or when interrupted", *idle_exit)
                                           : std::string{"interrupt to stop"});
  while (!stop_requested.load() && !listening->wait_retiring(std::chrono::milliseconds{100})) {
  }
  // ADR-0026, "Retiring and stopping": an interrupt goes through the same sequence as an idle retirement. Stop
  // accepting and refuse new requests as retiring; drain the scheduler, bounded; then exit, which releases the lock.
  invocation.err_ << (stop_requested.load()         ? "stopping\n"
                      : listening->stop_requested() ? "stopping: daemon.stop\n"
                                                    : "retiring: idle\n");
  invocation.err_.flush();
  listening->retire();
  // The I/O thread takes steps 1 and 2 at once; the drain waits for them, so no request reaches a stopping runtime.
  static_cast<void>(listening->wait_retiring(std::chrono::seconds{1}));
  auto drained = std::async(std::launch::async, [&host] { return host->stop(); });
  if (drained.wait_for(transport::retire_drain_deadline) != std::future_status::ready) {
    // Work still running is abandoned: its leases expire, and the next daemon's recovery takes it over.
    invocation.err_ << std::format("error: the scheduler did not drain within {}; exiting with work abandoned\n",
                                   transport::retire_drain_deadline);
    invocation.err_.flush();
    std::_Exit(static_cast<int>(exit_code::failure));
  }
  listening->stop();
  if (auto stopped = drained.get(); !stopped) {
    return fail(invocation, stopped.error());
  }
  return exit_code::ok;
}

// `serve status`: why the daemon is still up (ADR-0026, `daemon.status`).
auto serve_status(cli::arguments const&, context& invocation) -> exit_code {
  auto daemon = connect_served(invocation);
  if (!daemon) {
    return daemon.error();
  }
  if (!*daemon) {
    return not_served(invocation, R"({"served":false})");
  }
  auto status = (*daemon)->call("daemon.status");
  if (!status) {
    return fail(invocation, std::format("{}", status.error().message()));
  }
  auto document = json::document::parse(*status);
  if (!document) {
    return fail(invocation, "the daemon's daemon.status result is not JSON");
  }
  if (invocation.json_) {
    auto out = json::writer{};
    out.begin_object().key("served").value(true).key("daemon").value(document->root()).end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  auto const& root = document->root();
  auto const  text = [&](std::string_view key) {
    return root.at_key(key).and_then([](json::value found) { return found.get<std::string>(); }).value_or("?");
  };
  auto const number = [&](std::string_view key) {
    return root.at_key(key).and_then([](json::value found) { return found.get<std::int64_t>(); });
  };
  auto const idle = number("idle_exit_ms");
  invocation.out_ << std::format("pid {}  {}  {}{}  up {}ms\n", number("pid").value_or(0), text("server"), text("mode"),
                                 idle ? std::format(" (idle exit {}ms)", *idle) : std::string{}, number("uptime_ms").value_or(0));
  auto const retires = number("retires_in_ms");
  invocation.out_ << std::format("  staying up: {}{}\n", text("reason"),
                                 retires ? std::format(", retires in {}ms", *retires) : std::string{});
  if (auto holds = root.at_key("holds").and_then([](json::value found) { return found.get_array(); })) {
    for (auto const held : *holds) {
      auto const field = [&](std::string_view key) {
        return held.at_key(key).and_then([](json::value found) { return found.get<std::string>(); }).value_or("?");
      };
      invocation.out_ << std::format("  hold {}  {}  since {}  {}\n", field("id"), field("principal"), field("since"),
                                     field("reason"));
    }
  }
  return exit_code::ok;
}

// `serve stop`: `daemon.stop`, then wait for the daemon to exit, which releases its lock (ADR-0026).
auto serve_stop(cli::arguments const& args, context& invocation) -> exit_code {
  auto const database = std::filesystem::path{invocation.options_.database_.path_};
  auto const pid      = transport::served_by(database);
  auto       daemon   = connect_served(invocation);
  if (!daemon) {
    return daemon.error();
  }
  if (!*daemon) {
    return not_served(invocation, R"({"stopped":false})");
  }
  // A daemon already retiring answers `unavailable`; either way it is on its way out.
  if (auto stopped = (*daemon)->call("daemon.stop"); !stopped && stopped.error().code() != client::error_code::unavailable &&
                                                     stopped.error().code() != client::error_code::closed) {
    return fail(invocation, std::format("{}", stopped.error().message()));
  }
  daemon->reset();
  auto const deadline = std::chrono::steady_clock::now() + wait_timeout(args);
  while (transport::served_by(database)) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return fail(invocation, std::format("the daemon serving {} is still stopping", database.string()));
    }
    std::this_thread::sleep_for(stop_poll);
  }
  if (invocation.json_) {
    invocation.out_ << std::format(R"({{"stopped":true,"pid":{}}})", pid.value_or(0)) << '\n';
  } else {
    invocation.out_ << std::format("stopped pid {}\n", pid.value_or(0));
  }
  return exit_code::ok;
}

} // namespace

auto add_serve_commands(cli::application& application, runtime::runtime_options const& base, global_defaults const& defaults)
    -> std::expected<void, std::string> {
  std::vector<cli::command> commands{
      {.path_    = {"serve"},
       .help_    = "take the daemon lock, recover, then run workflows and serve the socket until interrupted or, with "
                   "--idle-exit, idle",
       .options_ = {{.name_ = "socket", .help_ = "socket path (default: <database>.sock)"},
                    {.name_ = "max-frame-bytes", .help_ = "largest protocol frame, at most 64 MiB", .default_ = "8388608"},
                    {.name_ = "remote-contracts",
                     .help_ = "JSON file of activity contracts remote workers may serve (docs/protocol.md)"},
                    {.name_ = "idle-exit",
                     .help_ = "retire once idle for this long, such as 0, 500ms, 60s or 5m (default: never, a long-running "
                              "daemon)"}},
       .handler_ = bind(base, defaults, serve)},
      {.path_    = {"serve", "status"},
       .help_    = "show the daemon serving the database: its mode, why it is still up, and its holds",
       .handler_ = bind(base, defaults, serve_status)},
      {.path_    = {"serve", "stop"},
       .help_    = "stop the daemon serving the database, held or busy, and wait for it to exit",
       .options_ = {{.name_ = "timeout", .help_ = "seconds to wait for it to exit", .default_ = "30"}},
       .handler_ = bind(base, defaults, serve_stop)},
  };
  for (auto& added : commands) {
    if (auto registered = application.add(std::move(added)); !registered) {
      return registered;
    }
  }
  return {};
}

} // namespace centurion::engine::commands::handlers
