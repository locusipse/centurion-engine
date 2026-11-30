/// @file
/// @brief Entry point of `centurion-workflow`. Everything worth testing is in the application module.
import std;
import centurion.engine.cmd.centurion_workflow.application;
import centurion.engine.runtime;

/// Builds the command tree and runs the command @p argv selects.
/// @param argc Argument count.
/// @param argv Arguments, including the program name.
/// @return The command's exit code (see docs/cli.md).
auto main(int argc, char** argv) -> int {
  auto application = centurion::engine::cmd::centurion_workflow::make_application(centurion::engine::runtime::runtime_options{});
  if (!application) {
    std::cerr << "error: " << application.error() << '\n';
    return 1;
  }
  return application->run(std::span<char const* const>(argv, static_cast<std::size_t>(argc)), std::cout, std::cerr);
}
