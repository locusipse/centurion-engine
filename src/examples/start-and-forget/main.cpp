/// @file
/// @brief Entry point of the `start-and-forget` example: `start-and-forget [database]`.
import std;
import centurion.engine.async;
import centurion.engine.example.start_and_forget.gallery;
import centurion.engine.example.support;
import centurion.engine.runtime;

/// Starts the scheduler, ingests one gallery, waits on the warm-up run the ingest started, and prints both results.
/// @param argc Argument count.
/// @param argv The program name, then optionally the database file (default `start-and-forget.db`).
/// @return 0 when both runs completed, 1 otherwise.
auto main(int argc, char** argv) -> int {
  namespace example   = centurion::engine::example;
  namespace rt        = centurion::engine::runtime;
  auto const args     = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  auto const database = std::filesystem::path{args.size() > 1 ? args[1] : "start-and-forget.db"};
  auto const fail     = [](std::string_view message) {
    std::cerr << "error: " << message << '\n';
    return 1;
  };

  auto executor = centurion::engine::async::thread_executor{};
  auto registry = example::support::make_registry(example::start_and_forget::activities(database), executor);
  if (!registry) {
    return fail(registry.error().message());
  }
  auto host = rt::runtime::open({.database_ = {.path_ = database.string()}, .extensions_ = *registry});
  if (!host) {
    return fail(host.error().message());
  }
  if (auto installed = example::start_and_forget::install(*host); !installed) {
    return fail(installed.error().message());
  }
  // Start the ingest before the scheduler: while the scheduler's thread runs, no other thread may use the
  // runtime to start runs (ADR-0013). The warm-up is started from an activity through its own connection.
  auto ingest = rt::start_bundle_run(*host, {.name_        = "ingest",
                                             .input_json_  = R"({"gallery":"summer"})",
                                             .principal_   = "local",
                                             .request_key_ = host->new_identifier()});
  if (!ingest) {
    return fail(ingest.error().message());
  }
  // Keep the scheduler running across both runs: the warm-up starts while the ingest is still going, and a
  // run-to-completion wait would stop the scheduler under it as soon as the ingest settled.
  if (auto started = host->recover().and_then([&](auto const&) { return host->start(); }); !started) {
    return fail(started.error().message());
  }
  auto const ingested = example::support::settle(*host, ingest->id_);
  if (!ingested || !ingested->result_json_) {
    return fail(ingested ? ingested->error_json_.value_or("ingest failed") : ingested.error().message());
  }
  std::cout << "ingest: " << *ingested->result_json_ << '\n';

  auto const warmup_run = example::support::member<std::string>(*ingested->result_json_, "warmup_run");
  if (!warmup_run) {
    return fail("the ingest result names no warm-up run");
  }
  auto const warmed = example::support::settle(*host, *warmup_run);
  if (!warmed || !warmed->result_json_) {
    return fail(warmed ? warmed->error_json_.value_or("warm-up failed") : warmed.error().message());
  }
  std::cout << "warmup: " << *warmed->result_json_ << '\n';
  if (auto stopped = host->stop(); !stopped) {
    return fail(stopped.error().message());
  }
  return 0;
}
