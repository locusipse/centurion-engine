// Runs the chunked-checkpoint example, crashing its process after a chunk: the next process recovers the run,
// and the activity's new attempt resumes after the last checkpoint instead of starting over.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.chunked_checkpoint.chunks;
import centurion.engine.example.support;
import centurion.engine.store;
import std;

namespace {

namespace example = centurion::engine::example;

auto lines(std::filesystem::path const& file) -> std::vector<std::string> {
  auto in    = std::ifstream(file);
  auto found = std::vector<std::string>{};
  for (auto line = std::string{}; std::getline(in, line);) {
    found.push_back(line);
  }
  return found;
}

} // namespace

TEST_CASE("chunked-checkpoint processes every chunk once in one attempt", "[example][chunked_checkpoint]") {
  auto const space = example::support::scratch_directory{"chunked-checkpoint"};
  auto const with  = example::chunked_checkpoint::settings{
      .database_ = space.path() / "engine.db", .work_log_ = space.path() / "work.log", .chunks_ = 3};
  auto executor = centurion::engine::async::thread_executor{};
  auto host     = example::chunked_checkpoint::open_runtime(with, executor);
  REQUIRE(host.has_value());
  auto const run = example::chunked_checkpoint::process(*host, with);
  REQUIRE(run.has_value());
  CHECK(run->status_ == centurion::engine::store::run_status::completed);
  CHECK(run->result_json_ == R"({"chunks":3,"resumed_after":0})");
  CHECK(lines(with.work_log_) == std::vector<std::string>{"chunk 1 attempt 1", "chunk 2 attempt 1", "chunk 3 attempt 1"});
}

TEST_CASE("chunked-checkpoint resumes after the last checkpoint when its process crashes", "[example][chunked_checkpoint]") {
  auto const space    = example::support::scratch_directory{"chunked-checkpoint"};
  auto const database = (space.path() / "engine.db").string();
  auto const log      = space.path() / "work.log";

  // The first process dies right after checkpointing chunk 2.
  CHECK(example::support::run_process(EXAMPLE_BINARY, {database, log.string()}, "after-chunk-2") ==
        example::support::crash_status);
  CHECK(lines(log) == std::vector<std::string>{"chunk 1 attempt 1", "chunk 2 attempt 1"});

  // The next process recovers the run; once the dead attempt's lease expires, a new attempt picks up at chunk 3.
  CHECK(example::support::run_process(EXAMPLE_BINARY, {database, log.string()}) == 0);
  CHECK(lines(log) == std::vector<std::string>{"chunk 1 attempt 1", "chunk 2 attempt 1", "chunk 3 attempt 2", "chunk 4 attempt 2",
                                               "chunk 5 attempt 2"});
}
