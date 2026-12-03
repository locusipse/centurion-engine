// Runs the run-control example: a second runtime on the same database pauses, resumes and cancels a run
// while the host's scheduler works through it.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.run_control.control;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.store;
import std;

namespace {

namespace example = centurion::engine::example::run_control;
namespace support = centurion::engine::example::support;
namespace rt      = centurion::engine::runtime;
namespace st      = centurion::engine::store;

constexpr auto step_time = std::chrono::milliseconds{200};
constexpr auto patience  = std::chrono::seconds{10};

auto wait_for_done(example::journal const& steps, std::size_t count) -> bool {
  auto const deadline = std::chrono::steady_clock::now() + patience;
  while (steps.done() < count) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  return true;
}

} // namespace

TEST_CASE("run-control pauses a run between steps and resumes it where it stopped", "[example][run_control]") {
  auto const space    = support::scratch_directory{"run-control"};
  auto const database = space.path() / "engine.db";
  auto       steps    = std::make_shared<example::journal>();
  auto       executor = centurion::engine::async::thread_executor{};
  auto       host     = example::open_host(database, step_time, steps, executor);
  REQUIRE(host.has_value());
  auto run = example::start_steps(*host, 5);
  REQUIRE(run.has_value());
  REQUIRE(host->start().has_value());

  auto caller = rt::runtime::open({.database_ = {.path_ = database}});
  REQUIRE(caller.has_value());
  REQUIRE(wait_for_done(*steps, 2));
  REQUIRE(support::control_run(*caller, "local", run->id_, st::run_control_operation::pause).has_value());
  // A pause lets the step in flight finish and admits no new one.
  auto const paused = example::wait_for(*caller, run->id_, st::run_status::paused, patience);
  INFO((paused ? std::string{} : std::string(paused.error().message())));
  REQUIRE(paused.has_value());
  auto const at_pause = steps->done();
  std::this_thread::sleep_for(step_time * 3);
  CHECK(steps->done() == at_pause);
  CHECK(at_pause < 5);

  REQUIRE(support::control_run(*caller, "local", run->id_, st::run_control_operation::resume).has_value());
  auto const settled = support::settle(*host, run->id_, patience);
  REQUIRE(host->stop().has_value());
  REQUIRE(settled.has_value());
  CHECK(settled->status_ == st::run_status::completed);
  CHECK(steps->lines() == std::vector<std::string>{"step 1 done", "step 2 done", "step 3 done", "step 4 done", "step 5 done"});
}

TEST_CASE("run-control cancels a run, interrupting the step in flight", "[example][run_control]") {
  auto const space    = support::scratch_directory{"run-control"};
  auto const database = space.path() / "engine.db";
  auto       steps    = std::make_shared<example::journal>();
  auto       executor = centurion::engine::async::thread_executor{};
  auto       host     = example::open_host(database, std::chrono::seconds{5}, steps, executor); // a long step
  REQUIRE(host.has_value());
  auto run = example::start_steps(*host, 3);
  REQUIRE(run.has_value());
  REQUIRE(host->start().has_value());

  auto caller = rt::runtime::open({.database_ = {.path_ = database}});
  REQUIRE(caller.has_value());
  // Wait until the step is working, not just scheduled: a cancel before the claim would cancel the step
  // without its handler ever running.
  auto const deadline = std::chrono::steady_clock::now() + patience;
  while (steps->started() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  REQUIRE(steps->started() == 1);
  auto const started = std::chrono::steady_clock::now();
  REQUIRE(support::control_run(*caller, "local", run->id_, st::run_control_operation::cancel).has_value());
  auto const cancelled = example::wait_for(*caller, run->id_, st::run_status::cancelled, patience);
  REQUIRE(host->stop().has_value());
  REQUIRE(cancelled.has_value());
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{5}); // it didn't wait out the step
  CHECK(steps->lines() == std::vector<std::string>{"step 1 cancelled"});
}

TEST_CASE("run-control refuses control from a principal that doesn't own the run", "[example][run_control]") {
  auto const space    = support::scratch_directory{"run-control"};
  auto const database = space.path() / "engine.db";
  auto       steps    = std::make_shared<example::journal>();
  auto       executor = centurion::engine::async::thread_executor{};
  auto       host     = example::open_host(database, step_time, steps, executor);
  REQUIRE(host.has_value());
  auto run = example::start_steps(*host, 1);
  REQUIRE(run.has_value());

  auto caller = rt::runtime::open({.database_ = {.path_ = database}});
  REQUIRE(caller.has_value());
  CHECK_FALSE(support::control_run(*caller, "mallory", run->id_, st::run_control_operation::cancel).has_value());
  auto const settled = support::settle(*host, run->id_, patience);
  REQUIRE(settled.has_value());
  CHECK(settled->status_ == st::run_status::completed);
}
