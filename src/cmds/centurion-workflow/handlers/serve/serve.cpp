/// @file
/// @brief Implements the `serve` command family.
module;

#include <csignal>

module centurion.engine.cmd.centurion_workflow.handlers.serve;

import std;
import centurion.engine.cmd.centurion_workflow.context;
import centurion.engine.cmd.centurion_workflow.handlers.shared;

namespace centurion::engine::cmd::centurion_workflow::handlers {

namespace {

std::atomic_bool stop_requested{false};

extern "C" auto request_stop(int) -> void {
  stop_requested.store(true);
}

// ---------------------------------------------------------------------------
// handlers

auto serve(cli::arguments const&, context& invocation) -> exit_code {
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
  invocation.err_ << "serving; interrupt to stop\n";
  while (!stop_requested.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  if (auto stopped = host->stop(); !stopped) {
    return fail(invocation, stopped.error());
  }
  return exit_code::ok;
}

} // namespace

auto add_serve_commands(cli::application& application, runtime::runtime_options const& base) -> std::expected<void, std::string> {
  return application.add(
      cli::command{.path_ = {"serve"}, .help_ = "recover, then run workflows until interrupted", .handler_ = bind(base, serve)});
}

} // namespace centurion::engine::cmd::centurion_workflow::handlers
