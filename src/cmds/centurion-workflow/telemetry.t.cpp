// centurion-workflow installs the engine's OTLP exporter from its environment (ADR-0104): a refused endpoint is
// reported once on stderr, and the command still runs.
#include <catch2/catch_test_macros.hpp>

#include <cstdio>

import std;

namespace {

// Runs the built binary with `--help` under @p environment and returns its stderr and exit status.
auto run_help(std::string_view environment) -> std::pair<std::string, int> {
  auto const command = std::format("env -u OTEL_EXPORTER_OTLP_ENDPOINT -u OTEL_SDK_DISABLED -u CENTURION_OTLP_ALLOW_REMOTE "
                                   "{} '{}' --help 2>&1 1>/dev/null",
                                   environment, CENTURION_WORKFLOW_BINARY);
  auto*      pipe    = ::popen(command.c_str(), "r");
  REQUIRE(pipe != nullptr);
  std::string           output;
  std::array<char, 256> buffer{};
  while (auto const count = std::fread(buffer.data(), 1, buffer.size(), pipe)) {
    output.append(buffer.data(), count);
  }
  auto const status = ::pclose(pipe);
  return {output, status};
}

auto occurrences(std::string_view text, std::string_view word) -> std::size_t {
  std::size_t count = 0;
  for (auto at = text.find(word); at != std::string_view::npos; at = text.find(word, at + word.size())) {
    ++count;
  }
  return count;
}

} // namespace

TEST_CASE("centurion-workflow says nothing about telemetry without an endpoint", "[cli][telemetry]") {
  auto const [stderr_text, status] = run_help("");
  CHECK(status == 0);
  CHECK_FALSE(stderr_text.contains("telemetry"));
}

TEST_CASE("centurion-workflow refuses a remote endpoint once on stderr and still runs", "[cli][telemetry]") {
  auto const [stderr_text, status] = run_help("OTEL_EXPORTER_OTLP_ENDPOINT=http://collector.example:4318");
  CHECK(status == 0);
  CHECK(occurrences(stderr_text, "telemetry:") == 1);
  CHECK(stderr_text.contains("CENTURION_OTLP_ALLOW_REMOTE"));
}

TEST_CASE("centurion-workflow refuses an https endpoint once on stderr", "[cli][telemetry]") {
  auto const [stderr_text, status] = run_help("OTEL_EXPORTER_OTLP_ENDPOINT=https://localhost:4318");
  CHECK(status == 0);
  CHECK(occurrences(stderr_text, "telemetry:") == 1);
  CHECK(stderr_text.contains("https"));
}

TEST_CASE("centurion-workflow ignores the endpoint when OTEL_SDK_DISABLED=true", "[cli][telemetry]") {
  auto const [stderr_text, status] = run_help("OTEL_SDK_DISABLED=true OTEL_EXPORTER_OTLP_ENDPOINT=http://collector.example:4318");
  CHECK(status == 0);
  CHECK_FALSE(stderr_text.contains("telemetry"));
}
