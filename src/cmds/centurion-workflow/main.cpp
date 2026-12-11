/// @file
/// @brief Entry point of `centurion-workflow`. Everything worth testing is in the application module.
import std;
import centurion.engine.cmd.centurion_workflow.application;
import centurion.engine.runtime;
import centurion.engine.telemetry;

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
  // Telemetry is on only when OTEL_EXPORTER_OTLP_ENDPOINT selects a loopback endpoint, or a remote one with
  // CENTURION_OTLP_ALLOW_REMOTE=1 (ADR-0104); a refused endpoint is reported once on stderr and nothing is sent.
  namespace telemetry  = centurion::engine::telemetry;
  auto const exporting = telemetry::install_from(telemetry::process_environment(), "centurion-workflow");
  auto const status = application->run(std::span<char const* const>(argv, static_cast<std::size_t>(argc)), std::cout, std::cerr);
  if (exporting) {
    telemetry::install({});
    exporting->shutdown();
  }
  return status;
}
