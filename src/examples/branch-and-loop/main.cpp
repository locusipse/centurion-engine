/// @file
/// @brief Entry point of the `branch-and-loop` example: `branch-and-loop [approve_at] [max_rounds]`.
import std;
import centurion.engine.async;
import centurion.engine.example.branch_and_loop.review;
import centurion.engine.example.support;
import centurion.engine.runtime;

/// Runs `review.lua` once over an in-memory database and prints the run's result.
/// @param argc Argument count.
/// @param argv The program name, then optionally the round the reviewer approves (default 2) and the cap (default 3).
/// @return 0 when the run completed, 1 otherwise.
auto main(int argc, char** argv) -> int {
  namespace example     = centurion::engine::example;
  auto const args       = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  auto const approve_at = args.size() > 1 ? std::string{args[1]} : std::string{"2"};
  auto const max_rounds = args.size() > 2 ? std::string{args[2]} : std::string{"3"};

  auto executor = centurion::engine::async::thread_executor{};
  auto registry = example::support::make_registry(example::branch_and_loop::activities(), executor);
  if (!registry) {
    std::cerr << "error: " << registry.error().message() << '\n';
    return 1;
  }
  auto host = centurion::engine::runtime::runtime::open({.database_ = {.path_ = ":memory:"}, .extensions_ = *registry});
  if (!host) {
    std::cerr << "error: " << host.error().message() << '\n';
    return 1;
  }
  auto const run = example::support::run_script(
      *host,
      {.file_       = example::branch_and_loop::workflow_file(),
       .input_json_ = std::format(R"({{"topic":"release notes","approve_at":{},"max_rounds":{}}})", approve_at, max_rounds)});
  if (!run) {
    std::cerr << "error: " << run.error().message() << '\n';
    return 1;
  }
  std::cout << run->result_json_.value_or(run->error_json_.value_or("{}")) << '\n';
  return 0;
}
