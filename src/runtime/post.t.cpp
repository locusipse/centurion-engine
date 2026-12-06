// Verifies `runtime::post` (ADR-0014, "Threads"): posted work runs on the scheduler's thread between passes while it
// runs, in order and exactly once, and on the caller's thread otherwise.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.runtime;
import centurion.engine.store;
import std;

namespace {

namespace rt = centurion::engine::runtime;
namespace st = centurion::engine::store;

using namespace std::chrono_literals;

auto open() -> rt::runtime {
  auto host = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = ":memory:"}});
  REQUIRE(host.has_value());
  return std::move(*host);
}

// Posts @p job and waits for it to have run, returning the thread it ran on.
auto run_posted(rt::runtime& host, std::function<void()> job) -> std::thread::id {
  auto ran  = std::promise<std::thread::id>{};
  auto done = ran.get_future();
  host.post([&ran, job = std::move(job)] {
    job();
    ran.set_value(std::this_thread::get_id());
  });
  REQUIRE(done.wait_for(10s) == std::future_status::ready);
  return done.get();
}

} // namespace

TEST_CASE("posted work runs on the caller's thread while the scheduler isn't running", "[runtime][post]") {
  auto host = open();
  CHECK(run_posted(host, [] {}) == std::this_thread::get_id());
}

TEST_CASE("posted work runs on the scheduler's thread, in order, and what it starts runs", "[runtime][post]") {
  auto host = open();
  REQUIRE(host.start().has_value());
  auto order   = std::vector<int>{};
  auto started = std::optional<st::workflow_run>{};
  auto mutex   = std::mutex{};
  for (auto index = 0; index < 5; ++index) {
    host.post([&, index] {
      auto const lock = std::scoped_lock{mutex};
      order.push_back(index);
    });
  }
  auto const thread = run_posted(host, [&] {
    auto run = rt::start_script_run(host, rt::script_start{.source_ = R"lua(return workflow.complete('{"posted":true}'))lua",
                                                           .name_   = "posted",
                                                           .engine_version_ = "lua-5.5-v2",
                                                           .input_json_     = "{}",
                                                           .principal_      = "local",
                                                           .auto_resume_    = true,
                                                           .budget_         = {}});
    REQUIRE(run.has_value());
    started = std::move(*run);
  });
  CHECK(thread != std::this_thread::get_id());
  {
    auto const lock = std::scoped_lock{mutex};
    CHECK(order == std::vector<int>{0, 1, 2, 3, 4});
  }
  REQUIRE(started.has_value());
  auto const settled = host.run_until_settled(started->id_, 20s);
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  CHECK(settled->run_->status_ == st::run_status::completed);
  REQUIRE(host.stop().has_value());

  // After a stop, work runs on the caller's thread again.
  CHECK(run_posted(host, [] {}) == std::this_thread::get_id());
}

TEST_CASE("work posted from many threads while the scheduler stops runs exactly once", "[runtime][post]") {
  auto host = open();
  REQUIRE(host.start().has_value());
  auto ran     = std::atomic<int>{0};
  auto posters = std::vector<std::jthread>{};
  for (auto thread = 0; thread < 4; ++thread) {
    posters.emplace_back([&] {
      for (auto job = 0; job < 50; ++job) {
        host.post([&ran] { ran.fetch_add(1); });
      }
    });
  }
  std::this_thread::sleep_for(5ms);
  REQUIRE(host.stop().has_value());
  posters.clear();
  CHECK(ran.load() == 200);
}
