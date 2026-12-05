/// @file
/// @brief Entry point of the `retry-backoff` example: `retry-backoff [source] [flaky] [slow]`.
import std;
import centurion.engine.async;
import centurion.engine.example.retry_backoff.mirror;
import centurion.engine.example.support;
import centurion.engine.runtime;

/// Syncs one source whose first fetches fail, and prints the run's result or error.
/// @param argc Argument count.
/// @param argv The program name, then optionally the source (default `photos`), how many fetches fail first
///             (default 2) and `slow` to make the mirror outlive its timeout.
/// @return 0 when the run completed, 1 otherwise.
auto main(int argc, char** argv) -> int {
  namespace example = centurion::engine::example;
  namespace rt      = centurion::engine::runtime;
  auto const args   = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  auto const source = std::string{args.size() > 1 ? args[1] : "photos"};
  auto const flaky  = args.size() > 2 ? std::atoi(args[2]) : 2;
  auto const slow   = args.size() > 3 && std::string_view{args[3]} == "slow";

  auto executor = centurion::engine::async::thread_executor{};
  auto fetches  = std::make_shared<std::atomic<int>>(0);
  auto registry = example::support::make_registry(example::retry_backoff::activities(fetches), executor);
  if (!registry) {
    std::cerr << "error: " << registry.error().message() << '\n';
    return 1;
  }
  auto host = rt::runtime::open({.database_ = {.path_ = ":memory:"}, .extensions_ = *registry});
  if (!host) {
    std::cerr << "error: " << host.error().message() << '\n';
    return 1;
  }
  auto run = example::support::run_script(
      *host, {.file_           = example::retry_backoff::workflow_file(),
              .input_json_     = std::format(R"({{"source":"{}","flaky":{},"slow":{}}})", source, flaky, slow),
              .engine_version_ = "lua-5.5-v7"});
  if (!run) {
    std::cerr << "error: " << run.error().message() << '\n';
    return 1;
  }
  std::cout << "fetch attempts: " << fetches->load() << '\n';
  if (run->result_json_) {
    std::cout << "result: " << *run->result_json_ << '\n';
    return 0;
  }
  std::cout << "error: " << run->error_json_.value_or("(none)") << '\n';
  return 1;
}
