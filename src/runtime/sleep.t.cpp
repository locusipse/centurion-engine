// Verifies durable timers end to end (ADR-0021): a `lua-5.5-v8` run sleeps with no worker, wakes when a scheduler
// pass fires its timer, gets the recorded fire time back, and replays to the same result.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace rt = centurion::engine::runtime;
namespace st = centurion::engine::store;
namespace wf = centurion::engine::workflow;

struct slept {
  rt::runtime      host_;
  st::workflow_run run_;
};

auto run(std::string source) -> slept {
  auto host = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = ":memory:"}});
  REQUIRE(host.has_value());
  auto const started = rt::start_script_run(*host, rt::script_start{.source_         = std::move(source),
                                                                    .name_           = "sleeper",
                                                                    .engine_version_ = "lua-5.5-v8",
                                                                    .input_json_     = "{}",
                                                                    .principal_      = "local"});
  REQUIRE(started.has_value());
  auto const settled = host->run_until_settled(started->id_, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  return {std::move(*host), *settled->run_};
}

auto event_count(rt::runtime& host, std::string_view run_id, std::string_view type) -> std::size_t {
  auto const history = host.workflows().events(run_id);
  REQUIRE(history.has_value());
  return static_cast<std::size_t>(std::ranges::count(*history, type, &st::workflow_event::event_type_));
}

} // namespace

TEST_CASE("a run sleeps, wakes with the fire time, and sleeps until a time already past (ADR-0021)", "[runtime][timer]") {
  auto result = run(R"lua(
local first = workflow.sleep("settle", 50)
local second = workflow.sleep_until("again", first)
workflow.complete(json.encode({ ordered = second >= first, positive = first > 0 }))
)lua");
  INFO(result.run_.error_json_.value_or(""));
  REQUIRE(result.run_.status_ == st::run_status::completed);
  CHECK(result.run_.result_json_ == std::optional<std::string>{R"({"ordered":true,"positive":true})"});
  CHECK(event_count(result.host_, result.run_.id_, "timer.scheduled") == 2U);
  CHECK(event_count(result.host_, result.run_.id_, "timer.fired") == 2U);

  // The first sleep lasted at least its duration.
  auto const history = result.host_.workflows().events(result.run_.id_);
  REQUIRE(history.has_value());
  auto const scheduled = std::ranges::find(*history, "timer.scheduled", &st::workflow_event::event_type_);
  auto const fired     = std::ranges::find(*history, "timer.fired", &st::workflow_event::event_type_);
  REQUIRE(scheduled != history->end());
  REQUIRE(fired != history->end());
  CHECK(fired->created_at_ - scheduled->created_at_ >= std::chrono::milliseconds{50});

  // Replaying the finished run reaches the same result from its recorded fire times.
  auto const replayed = result.host_.replay(result.run_.id_);
  REQUIRE(replayed.has_value());
  CHECK(replayed->verdict_ == wf::replay_verdict::consistent);
}

TEST_CASE("a sleep outside its bounds fails the run with invalid_argument, which pcall cannot catch (ADR-0021)",
          "[runtime][timer]") {
  auto result = run(R"lua(
local ok = pcall(workflow.sleep, "too-long", 2592000001)
workflow.complete(json.encode({ caught = not ok }))
)lua");
  CHECK(result.run_.status_ == st::run_status::failed);
  CHECK(result.run_.error_json_.value_or("").contains(R"("code":"invalid_argument")"));
}

TEST_CASE("a source that sleeps for a different time than it recorded diverges on replay (ADR-0021)", "[runtime][timer]") {
  auto result = run(R"lua(
workflow.sleep("settle", 10)
workflow.complete("{}")
)lua");
  REQUIRE(result.run_.status_ == st::run_status::completed);
  auto const same = result.host_.replay(result.run_.id_);
  REQUIRE(same.has_value());
  CHECK(same->verdict_ == wf::replay_verdict::consistent);
  auto const changed = result.host_.replay(result.run_.id_, R"lua(
workflow.sleep("settle", 20)
workflow.complete("{}")
)lua");
  REQUIRE(changed.has_value());
  CHECK(changed->verdict_ == wf::replay_verdict::diverged);
  auto const until = result.host_.replay(result.run_.id_, R"lua(
workflow.sleep_until("settle", 10)
workflow.complete("{}")
)lua");
  REQUIRE(until.has_value());
  CHECK(until->verdict_ == wf::replay_verdict::diverged);
}

TEST_CASE("a runtime is idle only when a pass finds nothing to do, and an armed timer keeps it busy (ADR-0026)",
          "[runtime][timer][idle]") {
  auto host = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = ":memory:"}});
  REQUIRE(host.has_value());
  CHECK(host->idle().reason_ == rt::busy_reason::active_work); // no scheduler, no pass
  REQUIRE(host->start().has_value());
  auto const until = [&](rt::busy_reason reason) {
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (std::chrono::steady_clock::now() < deadline) {
      if (host->idle().reason_ == reason) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return false;
  };
  REQUIRE(until(rt::busy_reason::none));
  auto const first = host->idle().since_;
  REQUIRE(first.has_value());
  std::this_thread::sleep_for(std::chrono::milliseconds{50});
  CHECK(host->idle().since_ == first); // idle passes keep when it became idle

  // Posted work makes it busy at once; the sleep it starts keeps it busy, however far off.
  auto started = std::promise<std::string>{};
  host->post([&] {
    auto run = rt::start_script_run(*host, rt::script_start{.source_         = R"lua(
workflow.sleep("week", 604800000)
return workflow.complete("{}")
)lua",
                                                            .name_           = "sleeper",
                                                            .engine_version_ = "lua-5.5-v8",
                                                            .input_json_     = "{}",
                                                            .principal_      = "local"});
    started.set_value(run ? run->id_ : std::string{});
  });
  CHECK(host->idle().reason_ != rt::busy_reason::none);
  auto const run_id = started.get_future().get();
  REQUIRE_FALSE(run_id.empty());
  REQUIRE(until(rt::busy_reason::armed_timer));
  CHECK_FALSE(host->idle().since_.has_value());

  REQUIRE(host->stop().has_value());
  CHECK(host->idle().reason_ == rt::busy_reason::active_work);
}
