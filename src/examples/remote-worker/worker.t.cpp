// Runs the remote-worker example as real processes: the stock `centurion-workflow serve --remote-contracts`, the
// worker, and `centurion-workflow script run --wait` as the caller, all over one database file.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import centurion.engine.example.remote_worker.worker;
import centurion.engine.example.support;
import centurion.engine.transport;
import std;

namespace {

namespace example = centurion::engine::example::remote_worker;
namespace support = centurion::engine::example::support;

constexpr auto patience = std::chrono::seconds{20};

// A short directory, removed afterwards: socket paths are limited to 103 bytes.
struct scratch {
  std::filesystem::path path_;
  scratch() {
    auto pattern = std::string{"/tmp/erw-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    path_ = pattern;
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(path_, ignored);
  }
};

// The daemon: `centurion-workflow serve`, accepting the example's contracts.
auto serve(std::string const& database) -> std::unique_ptr<support::background_process> {
  auto daemon = std::make_unique<support::background_process>(
      CENTURION_WORKFLOW,
      std::vector<std::string>{"--database", database, "serve", "--remote-contracts", EXAMPLE_DIR "/contracts.json"});
  REQUIRE(daemon->started());
  auto const socket   = centurion::engine::transport::socket_path(database);
  auto const deadline = std::chrono::steady_clock::now() + patience;
  while (!std::filesystem::exists(socket)) {
    REQUIRE(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
  }
  return daemon;
}

auto worker(std::string const& database) -> std::unique_ptr<support::background_process> {
  auto process = std::make_unique<support::background_process>(
      EXAMPLE_BINARY, std::vector<std::string>{centurion::engine::transport::socket_path(database).string()});
  REQUIRE(process->started());
  return process;
}

auto workflow(std::string const& database, std::vector<std::string> command) -> support::process_output {
  auto arguments = std::vector<std::string>{"--database", database, "--principal", "app", "--json"};
  arguments.insert(arguments.end(), command.begin(), command.end());
  return support::capture_process(CENTURION_WORKFLOW, arguments);
}

auto measure(std::string const& database, std::string const& input, std::vector<std::string> extra = {})
    -> support::process_output {
  auto command =
      std::vector<std::string>{"script", "run", EXAMPLE_DIR "/measure.lua", "--engine-version", "lua-5.5-v5", "--input", input};
  command.insert(command.end(), extra.begin(), extra.end());
  return workflow(database, command);
}

auto result_of(std::string const& database, std::string const& run_id) -> std::string {
  auto const deadline = std::chrono::steady_clock::now() + patience;
  while (std::chrono::steady_clock::now() < deadline) {
    auto const shown = workflow(database, {"run", "show", run_id}).out_;
    if (support::member<std::string>(shown, "status") == "completed") {
      return shown;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  FAIL("the run did not complete in time");
  return {};
}

} // namespace

TEST_CASE("remote-worker splits a text into the words it counts", "[example][remote_worker]") {
  CHECK(example::words_of(R"({"text":"  the quick  brown fox "})") == std::vector<std::string>{"the", "quick", "brown", "fox"});
  CHECK(example::words_of(R"({"text":""})") == std::vector<std::string>{});
  CHECK_FALSE(example::words_of(R"({"words":3})").has_value());
}

TEST_CASE("remote-worker serves an activity the daemon has no code for, to a caller waiting on the CLI",
          "[example][remote_worker]") {
  auto const space    = scratch{};
  auto const database = (space.path_ / "engine.db").string();
  auto       daemon   = serve(database);
  auto       measurer = worker(database);

  // `script run --wait` goes through the daemon (client mode); the daemon hands the activity to the worker.
  auto const ran = measure(database, R"({"text":"one small step for a worker"})", {"--wait", "--timeout", "20"});
  INFO(ran.out_);
  REQUIRE(ran.status_ == 0);
  CHECK(ran.out_.contains(R"("words":6)"));
  CHECK(ran.out_.contains(R"("attempt":1)"));
  CHECK(measurer->stop() == 0);
  CHECK(daemon->stop() == 0);
}

TEST_CASE("a remote-worker stopped mid-attempt loses it, and the next worker resumes from its checkpoints",
          "[example][remote_worker]") {
  auto const space    = scratch{};
  auto const database = (space.path_ / "engine.db").string();
  auto       daemon   = serve(database);

  // No worker yet: the run starts, and its activity waits for one.
  auto const started = measure(
      database,
      R"({"text":"w0 w1 w2 w3 w4 w5 w6 w7 w8 w9 w10 w11 w12 w13 w14 w15 w16 w17 w18 w19 w20 w21 w22 w23 w24 w25 w26 w27 w28 w29 w30 w31 w32 w33 w34 w35 w36 w37 w38 w39","pause_ms":100})");
  INFO(started.out_);
  REQUIRE(started.status_ == 0);
  auto const run_id = support::member<std::string>(started.out_, "id");
  REQUIRE(run_id.has_value());

  {
    auto first = worker(database);
    std::this_thread::sleep_for(std::chrono::milliseconds{1500}); // some words in, well short of 40
    CHECK(first->stop() == 0);                                    // gives the attempt up mid-way
  }
  auto       second = worker(database);
  auto const shown  = result_of(database, *run_id);
  INFO(shown);
  CHECK(shown.contains(R"("words":40)"));
  CHECK(shown.contains(R"("attempt":2)"));
  CHECK_FALSE(shown.contains(R"("resumed_from":0)"));
  CHECK(second->stop() == 0);
  CHECK(daemon->stop() == 0);
}
