/// @file
/// @brief Entry point of the `paced-steps` example: `paced-steps [gap_ms] [publish_after_ms]`.
import std;
import centurion.engine.async;
import centurion.engine.example.paced_steps.steps;
import centurion.engine.example.support;
import centurion.engine.runtime;

/// Runs three startup steps a gap apart, then publishes, and prints when each step ran and the run's result.
/// @param argc Argument count.
/// @param argv The program name, then optionally the gap between steps in milliseconds (default 1000) and how long
///             after the start to publish (default 3000).
/// @return 0 when the run completed, 1 otherwise.
auto main(int argc, char** argv) -> int {
  namespace example  = centurion::engine::example;
  namespace rt       = centurion::engine::runtime;
  auto const args    = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  auto const gap     = args.size() > 1 ? std::atoi(args[1]) : 1000;
  auto const publish = args.size() > 2 ? std::atoi(args[2]) : 3000;

  auto executor = centurion::engine::async::thread_executor{};
  auto log      = std::make_shared<example::paced_steps::step_log>();
  auto registry = example::support::make_registry(example::paced_steps::activities(log), executor);
  if (!registry) {
    std::cerr << "error: " << registry.error().message() << '\n';
    return 1;
  }
  auto host = rt::runtime::open({.database_ = {.path_ = ":memory:"}, .extensions_ = *registry});
  if (!host) {
    std::cerr << "error: " << host.error().message() << '\n';
    return 1;
  }
  auto const began = std::chrono::steady_clock::now();
  auto       run   = example::support::run_script(
      *host, {.file_ = example::paced_steps::workflow_file(),
              .input_json_ =
                  std::format(R"({{"steps":["index","thumbnails","faces"],"gap_ms":{},"publish_after_ms":{}}})", gap, publish),
              .engine_version_ = "lua-5.5-v8"});
  if (!run) {
    std::cerr << "error: " << run.error().message() << '\n';
    return 1;
  }
  for (auto const& [name, at] : log->entries_) {
    std::cout << std::format("{:>10} at {} ms\n", name,
                             std::chrono::duration_cast<std::chrono::milliseconds>(at - began).count());
  }
  std::cout << std::format(
      "finished at {} ms\n",
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
  if (run->result_json_) {
    std::cout << "result: " << *run->result_json_ << '\n';
    return 0;
  }
  std::cout << "error: " << run->error_json_.value_or("(none)") << '\n';
  return 1;
}
