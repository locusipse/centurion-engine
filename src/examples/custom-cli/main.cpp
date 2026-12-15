/// @file
/// @brief Entry point of the `custom-cli` example: the command line is in the `cli` module.
import std;
import centurion.engine.example.custom_cli.cli;

/// Runs the command @p argv selects.
/// @param argc Argument count.
/// @param argv Arguments, including the program name.
/// @return The command's exit code (docs/cli.md, "Exit codes").
auto main(int argc, char** argv) -> int {
  return centurion::engine::example::custom_cli::run(std::span<char const* const>(argv, static_cast<std::size_t>(argc)),
                                                     std::cout, std::cerr);
}
