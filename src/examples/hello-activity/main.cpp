/// @file
/// @brief Entry point of the `hello-activity` example: `hello-activity <bundles-dir> <name> [database]`.
import std;
import centurion.engine.example.hello_activity.greeter;
import centurion.engine.store;

/// Greets @p argv's name through a workflow run and prints the run's result.
/// @param argc Argument count.
/// @param argv The program name, the bundles directory, the name, and optionally the database file
///             (default `hello-activity.db` in the current directory).
/// @return 0 when the run completed, 1 when it failed or could not run, 2 for a usage error.
auto main(int argc, char** argv) -> int {
  namespace hello = centurion::engine::example::hello_activity;
  auto const args = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  if (args.size() < 3 || args.size() > 4) {
    std::cerr << "usage: hello-activity <bundles-dir> <name> [database]\n";
    return 2;
  }
  auto const run = hello::greet(hello::greeting_request{
      .database_ = args.size() == 4 ? args[3] : "hello-activity.db", .bundles_ = args[1], .name_ = args[2]});
  if (!run) {
    std::cerr << "error: " << run.error().message() << '\n';
    return 1;
  }
  if (run->status_ != centurion::engine::store::run_status::completed) {
    std::cerr << "run " << run->id_ << " failed: " << run->error_json_.value_or("{}") << '\n';
    return 1;
  }
  std::cout << run->result_json_.value_or("null") << '\n';
  return 0;
}
