/// @file
/// @brief Entry point of the `remote-worker` example: `remote-worker <socket>`.

#include <csignal>

import std;
import centurion.engine.example.remote_worker.worker;

namespace {

std::atomic_bool stop_requested{false};

extern "C" auto request_stop(int) -> void {
  stop_requested.store(true);
}

} // namespace

/// Serves `example.measure@1` to the daemon on @p argv's socket until SIGINT or SIGTERM.
/// @param argc Argument count.
/// @param argv The program name and the daemon's socket.
/// @return 0 after a stop, 1 when the daemon can't be reached or refuses the worker, 2 for a usage error.
auto main(int argc, char** argv) -> int {
  auto const args = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  if (args.size() != 2) {
    std::cerr << "usage: remote-worker <socket>\n";
    return 2;
  }
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  return centurion::engine::example::remote_worker::serve(args[1], stop_requested, std::cerr);
}
