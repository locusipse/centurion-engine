/// @file
/// @brief Entry point of the `at-most-once` example: `at-most-once <database> <outbox> [wait-millis]`.
import std;
import centurion.engine.async;
import centurion.engine.example.at_most_once.notify;

/// Sends the notification, or resumes a run a crashed process left, and prints how it ended. Set
/// `EXAMPLE_CRASH_AT` to `before-intent`, `after-send` or `after-evidence` to crash at that point.
/// @param argc Argument count.
/// @param argv The program name, the database, the outbox file, and optionally how long to wait (default 10000).
/// @return 0 when the run completed, 1 on an error, 2 for a usage error, 3 when the send was parked, 75 when
/// it crashed on purpose.
auto main(int argc, char** argv) -> int {
  namespace example = centurion::engine::example::at_most_once;
  auto const args   = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  if (args.size() < 3 || args.size() > 4) {
    std::cerr << "usage: at-most-once <database> <outbox> [wait-millis]\n";
    return 2;
  }
  auto const with     = example::settings{.database_ = args[1],
                                          .outbox_   = args[2],
                                          .wait_     = std::chrono::milliseconds{args.size() == 4 ? std::stoll(args[3]) : 10000}};
  auto       executor = centurion::engine::async::thread_executor{};
  auto       host     = example::open_runtime(with, executor);
  if (!host) {
    std::cerr << "error: " << host.error().message() << '\n';
    return 1;
  }
  auto const found = example::notify(*host, with);
  if (!found) {
    std::cerr << "error: " << found.error().message() << '\n';
    return 1;
  }
  if (found->outcome_ == example::outcome::parked) {
    std::cout << "parked: activity " << found->detail_ << " awaits reconciliation; not sending again\n";
    return 3;
  }
  std::cout << found->detail_ << '\n';
  return 0;
}
