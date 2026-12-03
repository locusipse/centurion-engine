/// @file
/// @brief Entry point of the `run-control` example: `run-control <database>`.
import std;
import centurion.engine.async;
import centurion.engine.example.run_control.control;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.store;

/// Starts a run of six slow steps, then, from a second runtime on the same database, pauses it after two
/// steps, resumes it a second later, and cancels it during the fifth, printing each step as it happens.
/// @param argc Argument count.
/// @param argv The program name and the database.
/// @return 0 when the run ended cancelled as planned, 1 otherwise, 2 for a usage error.
auto main(int argc, char** argv) -> int {
  namespace example = centurion::engine::example::run_control;
  namespace support = centurion::engine::example::support;
  namespace st      = centurion::engine::store;
  auto const args   = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  if (args.size() != 2) {
    std::cerr << "usage: run-control <database>\n";
    return 2;
  }
  auto const database = std::filesystem::path{args[1]};
  auto       steps    = std::make_shared<example::journal>();
  auto       executor = centurion::engine::async::thread_executor{};
  auto       host     = example::open_host(database, std::chrono::milliseconds{400}, steps, executor);
  if (!host) {
    std::cerr << "error: " << host.error().message() << '\n';
    return 1;
  }
  auto run = example::start_steps(*host, 6);
  if (!run || !host->start()) {
    std::cerr << "error: could not start the run\n";
    return 1;
  }
  auto caller = centurion::engine::runtime::runtime::open({.database_ = {.path_ = database}});
  if (!caller) {
    std::cerr << "error: " << caller.error().message() << '\n';
    return 1;
  }
  auto const until_done = [&](std::size_t count) {
    while (steps->done() < count) {
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
  };
  auto const say = [&](std::string_view what) { std::cout << what << "  (steps done: " << steps->done() << ")\n"; };

  until_done(2);
  (void)support::control_run(*caller, "local", run->id_, st::run_control_operation::pause);
  (void)example::wait_for(*caller, run->id_, st::run_status::paused, std::chrono::seconds{10});
  say("paused");
  std::this_thread::sleep_for(std::chrono::seconds{1});
  say("still paused a second later");
  (void)support::control_run(*caller, "local", run->id_, st::run_control_operation::resume);
  say("resumed");
  until_done(4);
  std::this_thread::sleep_for(std::chrono::milliseconds{100});
  (void)support::control_run(*caller, "local", run->id_, st::run_control_operation::cancel);
  auto const cancelled = example::wait_for(*caller, run->id_, st::run_status::cancelled, std::chrono::seconds{10});
  (void)host->stop();
  for (auto const& line : steps->lines()) {
    std::cout << "  " << line << '\n';
  }
  say(cancelled ? "cancelled" : "not cancelled");
  return cancelled ? 0 : 1;
}
