/// @file
/// @brief Entry point of the `debounced-rescan` example: `debounced-rescan [quiet_ms]`.
import std;
import centurion.engine.async;
import centurion.engine.example.debounced_rescan.rescan;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.scheduler;

/// Starts a run that waits for photos, sends two bursts of `photos.added` signals, and prints the scan each burst
/// became and the run's result.
/// @param argc Argument count.
/// @param argv The program name, then optionally the quiet window in milliseconds (default 300).
/// @return 0 when the run completed, 1 otherwise.
auto main(int argc, char** argv) -> int {
  namespace example = centurion::engine::example;
  namespace rt      = centurion::engine::runtime;
  auto const args   = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  auto const quiet  = args.size() > 1 ? std::atoi(args[1]) : 300;
  auto const fail   = [](auto const& error) {
    std::cerr << "error: " << error.message() << '\n';
    return 1;
  };

  auto executor = centurion::engine::async::thread_executor{};
  auto log      = std::make_shared<example::debounced_rescan::scan_log>();
  auto registry = example::support::make_registry(example::debounced_rescan::activities(log), executor);
  if (!registry)
    return fail(registry.error());
  auto host = rt::runtime::open({.database_ = {.path_ = ":memory:"}, .extensions_ = *registry});
  if (!host)
    return fail(host.error());
  auto source = example::support::read_text(example::debounced_rescan::workflow_file());
  if (!source)
    return fail(source.error());
  auto started =
      rt::start_script_run(*host, rt::script_start{.source_         = std::move(*source),
                                                   .name_           = "rescan",
                                                   .engine_version_ = "lua-5.5-v9",
                                                   .input_json_     = std::format(R"({{"bursts":2,"quiet_ms":{}}})", quiet),
                                                   .principal_      = "local"});
  if (!started)
    return fail(started.error());
  auto const run_id = started->id_;

  // Runs the engine until the run settles, or until nothing can move it but another signal.
  auto const drive = [&](std::string_view when) -> std::expected<bool, rt::error> {
    auto waited = host->run_until_settled(run_id, std::chrono::seconds{30});
    if (!waited)
      return std::unexpected(waited.error());
    std::cout << std::format(
        "{}: {}\n", when, waited->outcome_ == centurion::engine::scheduler::wait_outcome::settled ? "settled" : waited->reason_);
    return waited->outcome_ == centurion::engine::scheduler::wait_outcome::settled;
  };

  for (auto const& [label, burst] :
       {std::pair{"burst 1", std::vector{101, 102, 103}}, std::pair{"burst 2", std::vector{104, 105}}}) {
    if (auto waited = drive(std::format("before {}", label)); !waited)
      return fail(waited.error());
    auto delivered = example::debounced_rescan::send_photos(*host, run_id, burst);
    if (!delivered)
      return fail(delivered.error());
    std::cout << std::format("sent {} photo(s), {} taken by a waiting receive at once\n", burst.size(), *delivered);
  }
  auto finished = drive("after the last burst");
  if (!finished)
    return fail(finished.error());

  for (auto const& scan : log->scans_) {
    std::cout << "scan:";
    for (auto const photo : scan)
      std::cout << ' ' << photo;
    std::cout << '\n';
  }
  auto run = host->workflows().run(run_id);
  if (*finished && run && *run && (**run).result_json_) {
    std::cout << "result: " << *(**run).result_json_ << '\n';
    return 0;
  }
  std::cout << "the run did not complete\n";
  return 1;
}
