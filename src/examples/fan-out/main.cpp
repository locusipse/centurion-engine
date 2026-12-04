/// @file
/// @brief Entry point of the `fan-out` example: `fan-out [database]`.
import std;
import centurion.engine.example.fan_out.scan;
import centurion.engine.example.support;
import centurion.engine.runtime;

/// Scans four galleries (one of them broken) two at a time, waits on the scan, then on the warm-up it started,
/// and prints both results.
/// @param argc Argument count.
/// @param argv The program name, then optionally the database file (default `fan-out.db`).
/// @return 0 when both runs completed, 1 otherwise.
auto main(int argc, char** argv) -> int {
  namespace example   = centurion::engine::example;
  namespace rt        = centurion::engine::runtime;
  auto const args     = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  auto const database = std::filesystem::path{args.size() > 1 ? args[1] : "fan-out.db"};
  auto const fail     = [](std::string_view message) {
    std::cerr << "error: " << message << '\n';
    return 1;
  };

  auto host = rt::runtime::open({.database_ = {.path_ = database.string()}});
  if (!host) {
    return fail(host.error().message());
  }
  if (auto installed = example::fan_out::install(*host); !installed) {
    return fail(installed.error().message());
  }
  // Start before the scheduler: while its thread runs, no other thread may start runs (ADR-0013).
  auto scan = example::fan_out::start_scan(*host, {"summer", "broken-roll", "autumn", "winter"}, 2, "collect_all");
  if (!scan) {
    return fail(scan.error().message());
  }
  if (auto started = host->recover().and_then([&](auto const&) { return host->start(); }); !started) {
    return fail(started.error().message());
  }
  auto const scanned = example::support::settle(*host, scan->id_);
  if (!scanned || !scanned->result_json_) {
    return fail(scanned ? scanned->error_json_.value_or("the scan failed") : scanned.error().message());
  }
  std::cout << "scan: " << *scanned->result_json_ << '\n';

  auto const warmup_run = example::support::member<std::string>(*scanned->result_json_, "warmup_run");
  if (!warmup_run) {
    return fail("the scan result names no warm-up run");
  }
  auto const warmed = example::support::settle(*host, *warmup_run);
  if (!warmed || !warmed->result_json_) {
    return fail(warmed ? warmed->error_json_.value_or("the warm-up failed") : warmed.error().message());
  }
  std::cout << "warmup: " << *warmed->result_json_ << '\n';
  if (auto stopped = host->stop(); !stopped) {
    return fail(stopped.error().message());
  }
  return 0;
}
