/// @file
/// @brief Entry point of the `shared-daemon` example: `shared-daemon <database> [render-millis]`.

#include <signal.h>

import std;
import centurion.engine.async;
import centurion.engine.example.shared_daemon.daemon;
import centurion.engine.transport;

/// Serves `example.render@1` over @p argv's database until SIGINT or SIGTERM, then stops cleanly.
/// @param argc Argument count.
/// @param argv The program name, the database, and optionally how long a render takes (default 300 ms).
/// @return 0 after a clean stop, 1 on an error, 2 for a usage error.
auto main(int argc, char** argv) -> int {
  namespace example = centurion::engine::example::shared_daemon;
  auto const args   = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  if (args.size() < 2 || args.size() > 3) {
    std::cerr << "usage: shared-daemon <database> [render-millis]\n";
    return 2;
  }
  auto const database = std::filesystem::path{args[1]};
  auto const render   = std::chrono::milliseconds{args.size() == 3 ? std::stoll(args[2]) : 300};

  // Block the stop signals before any thread starts, so every thread inherits the mask and only `sigwait`
  // below receives them.
  sigset_t stop_signals;
  sigemptyset(&stop_signals);
  sigaddset(&stop_signals, SIGINT);
  sigaddset(&stop_signals, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &stop_signals, nullptr);

  // One daemon per database: take the lock before opening anything.
  auto lock = centurion::engine::transport::daemon_lock::acquire(database);
  if (!lock) {
    std::cerr << "error: " << lock.error().message() << '\n';
    return 1;
  }
  auto executor = centurion::engine::async::thread_executor{};
  auto daemon   = example::open_daemon(database, render, executor);
  if (!daemon) {
    std::cerr << "error: " << daemon.error().message() << '\n';
    return 1;
  }
  auto server = example::serve(*daemon, *lock);
  if (!server) {
    std::cerr << "error: " << server.error() << '\n';
    return 1;
  }
  std::cout << "serving " << database.string() << " on " << server->socket().string() << "; stop with Ctrl-C or SIGTERM"
            << std::endl;

  auto received = 0;
  sigwait(&stop_signals, &received);
  std::filesystem::remove(example::ready_file(database));
  server->stop();
  if (auto stopped = daemon->stop(); !stopped) {
    std::cerr << "error: " << stopped.error().message() << '\n';
    return 1;
  }
  std::cout << "stopped\n";
  return 0;
}
