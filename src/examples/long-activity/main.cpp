/// @file
/// @brief Entry point of the `long-activity` example: `long-activity [millis]`.
import std;
import centurion.engine.async;
import centurion.engine.example.long_activity.work;

/// Runs an activity that works for @p argv's millis (default 3000) under a 1 s lease renewed every 250 ms,
/// and prints the run's result and how many attempts it took.
/// @param argc Argument count.
/// @param argv The program name, then optionally how long the activity works, in milliseconds.
/// @return 0 when the run completed, 1 otherwise.
auto main(int argc, char** argv) -> int {
  namespace example = centurion::engine::example::long_activity;
  auto const args   = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  auto const millis = std::chrono::milliseconds{args.size() > 1 ? std::stoll(args[1]) : 3000};

  auto attempts = std::make_shared<std::atomic<int>>(0);
  auto executor = centurion::engine::async::thread_executor{};
  auto host     = example::open_runtime({}, executor, attempts);
  if (!host) {
    std::cerr << "error: " << host.error().message() << '\n';
    return 1;
  }
  auto const run = example::work(*host, millis);
  if (!run) {
    std::cerr << "error: " << run.error().message() << '\n';
    return 1;
  }
  std::cout << run->result_json_.value_or(run->error_json_.value_or("{}")) << "  attempts: " << attempts->load() << '\n';
  return run->result_json_ ? 0 : 1;
}
