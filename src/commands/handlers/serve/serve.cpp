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
import centurion.engine.transport;

namespace centurion::engine::commands::handlers {

namespace {

std::atomic_bool stop_requested{false};

extern "C" auto request_stop(int) -> void {
  stop_requested.store(true);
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
  invocation.err_ << std::format("serving {} on {}; interrupt to stop\n", database.string(), listening->socket().string());
  while (!stop_requested.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  listening->stop();
  if (auto stopped = host->stop(); !stopped) {
    return fail(invocation, stopped.error());
  }
  return exit_code::ok;
}

} // namespace

auto add_serve_commands(cli::application& application, runtime::runtime_options const& base) -> std::expected<void, std::string> {
  return application.add(cli::command{
      .path_    = {"serve"},
      .help_    = "take the daemon lock, recover, then run workflows and serve the socket until interrupted",
      .options_ = {{.name_ = "socket", .help_ = "socket path (default: <database>.sock)"},
                   {.name_ = "max-frame-bytes", .help_ = "largest protocol frame, at most 64 MiB", .default_ = "8388608"},
                   {.name_ = "remote-contracts",
                    .help_ = "JSON file of activity contracts remote workers may serve (docs/protocol.md)"}},
      .handler_ = bind(base, serve)});
}

} // namespace centurion::engine::commands::handlers
