/// @file
/// @brief Entry point of the `chunked-checkpoint` example: `chunked-checkpoint <database> <work-log> [chunks]`.
import std;
import centurion.engine.async;
import centurion.engine.example.chunked_checkpoint.chunks;

/// Processes the chunks, or resumes a run a crashed process left, and prints the run's result. Set
/// `EXAMPLE_CRASH_AT=after-chunk-<n>` to crash after chunk n's checkpoint.
/// @param argc Argument count.
/// @param argv The program name, the database, the work log, and optionally the number of chunks (default 5).
/// @return 0 when the run completed, 1 on an error, 2 for a usage error, 75 when it crashed on purpose.
auto main(int argc, char** argv) -> int {
  namespace example = centurion::engine::example::chunked_checkpoint;
  auto const args   = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  if (args.size() < 3 || args.size() > 4) {
    std::cerr << "usage: chunked-checkpoint <database> <work-log> [chunks]\n";
    return 2;
  }
  auto const with = example::settings{
      .database_ = args[1], .work_log_ = args[2], .chunks_ = args.size() == 4 ? std::stoull(args[3]) : std::uint64_t{5}};
  auto executor = centurion::engine::async::thread_executor{};
  auto host     = example::open_runtime(with, executor);
  if (!host) {
    std::cerr << "error: " << host.error().message() << '\n';
    return 1;
  }
  auto const run = example::process(*host, with);
  if (!run) {
    std::cerr << "error: " << run.error().message() << '\n';
    return 1;
  }
  std::cout << run->result_json_.value_or(run->error_json_.value_or("{}")) << '\n';
  return run->result_json_ ? 0 : 1;
}
