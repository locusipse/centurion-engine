/// @file
/// @brief Entry point of the `compensation` example: `compensation [ok|declined|broken]`.
import std;
import centurion.engine.async;
import centurion.engine.example.compensation.booking;
import centurion.engine.example.support;
import centurion.engine.runtime;

/// Books one item with the given card and prints the run's outcome and the holds left.
/// @param argc Argument count.
/// @param argv The program name, then optionally the card (default `declined`).
/// @return 0 when the run completed, 1 otherwise.
auto main(int argc, char** argv) -> int {
  namespace example = centurion::engine::example;
  auto const args   = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  auto const card   = args.size() > 1 ? std::string{args[1]} : std::string{"declined"};

  auto stock    = std::make_shared<example::compensation::inventory>();
  auto executor = centurion::engine::async::thread_executor{};
  auto registry = example::support::make_registry(example::compensation::activities(stock), executor);
  if (!registry) {
    std::cerr << "error: " << registry.error().message() << '\n';
    return 1;
  }
  auto host = centurion::engine::runtime::runtime::open({.database_ = {.path_ = ":memory:"}, .extensions_ = *registry});
  if (!host) {
    std::cerr << "error: " << host.error().message() << '\n';
    return 1;
  }
  auto const run =
      example::support::run_script(*host, {.file_       = example::compensation::workflow_file(),
                                           .input_json_ = std::format(R"({{"item":"room-12","amount":120,"card":"{}"}})", card)});
  if (!run) {
    std::cerr << "error: " << run.error().message() << '\n';
    return 1;
  }
  std::cout << "run: " << run->result_json_.value_or(run->error_json_.value_or("{}")) << '\n';
  std::cout << "holds left:";
  for (auto const& hold : stock->holds()) {
    std::cout << ' ' << hold;
  }
  std::cout << '\n';
  return run->result_json_ ? 0 : 1;
}
