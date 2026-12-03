/// @file
/// @brief Entry point of the `human-approval` example: `human-approval <database> [approve|reject]`.
import std;
import centurion.engine.async;
import centurion.engine.example.human_approval.approval;
import centurion.engine.example.support;

/// Starts a deploy run, lets its host serve it, and answers its question from a second runtime, then prints
/// the run's result.
/// @param argc Argument count.
/// @param argv The program name, the database, and optionally the answer (default `approve`).
/// @return 0 when the run completed, 1 otherwise, 2 for a usage error.
auto main(int argc, char** argv) -> int {
  namespace example = centurion::engine::example::human_approval;
  namespace support = centurion::engine::example::support;
  auto const args   = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  if (args.size() < 2 || args.size() > 3) {
    std::cerr << "usage: human-approval <database> [approve|reject]\n";
    return 2;
  }
  auto const database = std::filesystem::path{args[1]};
  auto const answer   = std::string{args.size() == 3 ? args[2] : "approve"};

  auto executor = centurion::engine::async::thread_executor{};
  auto host     = example::open_host(database, executor);
  if (!host) {
    std::cerr << "error: " << host.error().message() << '\n';
    return 1;
  }
  auto run = example::start_deploy(*host, "1.4.0");
  if (!run || !host->start()) {
    std::cerr << "error: could not start the run\n";
    return 1;
  }
  auto const asked = example::answer_question(database, run->id_, answer, std::chrono::seconds{10});
  if (!asked) {
    std::cerr << "error: " << asked.error().message() << '\n';
    (void)host->stop();
    return 1;
  }
  std::cout << "asked: " << *asked << "  answered: " << answer << '\n';
  auto const settled = support::settle(*host, run->id_);
  (void)host->stop();
  if (!settled) {
    std::cerr << "error: " << settled.error().message() << '\n';
    return 1;
  }
  std::cout << settled->result_json_.value_or(settled->error_json_.value_or("{}")) << '\n';
  return settled->result_json_ ? 0 : 1;
}
