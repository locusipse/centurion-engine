/// @file
/// @brief Entry point of `centurion-workflow`. Everything worth testing is in the application module.
import std;
import centurion.engine.cmd.centurion_workflow.application;
import centurion.engine.log;
import centurion.engine.runtime;
import centurion.engine.telemetry;

/// Builds the command tree and runs the command @p argv selects.
/// @param argc Argument count.
/// @param argv Arguments, including the program name.
/// @return The command's exit code (see docs/cli.md).
auto main(int argc, char** argv) -> int {
  // Telemetry is on only when OTEL_EXPORTER_OTLP_ENDPOINT selects a loopback endpoint, or a remote one with
  // CENTURION_OTLP_ALLOW_REMOTE=1; a refused endpoint is reported once on stderr and nothing is sent. Log
  // records then go to OTLP logs as well as to stderr.
  namespace telemetry  = centurion::engine::telemetry;
  namespace logging    = centurion::engine::log;
  auto const exporting = telemetry::install_from(telemetry::process_environment(), "centurion-workflow");
  if (exporting) {
    logging::set_sink(telemetry::log_sink());
  }
  // This binary registers no capability, so a bundle's own activity can compute and nothing more.
  auto options                    = centurion::engine::runtime::runtime_options{};
  options.runs_bundle_activities_ = true;
  auto const status               = centurion::engine::cmd::centurion_workflow::run(
      std::span<char const* const>(argv, static_cast<std::size_t>(argc)), std::move(options), std::cout, std::cerr);
  if (exporting) {
    logging::set_sink({});
    telemetry::install({});
    exporting->shutdown();
  }
  return status;
}
