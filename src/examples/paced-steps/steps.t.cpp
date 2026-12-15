// Runs the paced-steps example: startup steps run a durable sleep apart, and publication waits until a time computed
// from the recorded start (ADR-0021).
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.paced_steps.steps;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace example = centurion::engine::example;
namespace rt      = centurion::engine::runtime;
namespace st      = centurion::engine::store;
namespace wf      = centurion::engine::workflow;

struct fixture {
  std::shared_ptr<example::paced_steps::step_log> log_ = std::make_shared<example::paced_steps::step_log>();
  centurion::engine::async::thread_executor       executor_;
  rt::runtime                                     host_;

  fixture() : host_(open(log_, executor_)) {
  }

  static auto open(std::shared_ptr<example::paced_steps::step_log> const& log, centurion::engine::async::executor& on)
      -> rt::runtime {
    auto registry = example::support::make_registry(example::paced_steps::activities(log), on);
    REQUIRE(registry.has_value());
    auto opened = rt::runtime::open({.database_ = {.path_ = ":memory:"}, .extensions_ = *registry});
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }

  auto start(int gap, int publish_after) -> st::workflow_run {
    auto run = example::support::run_script(
        host_, {.file_       = example::paced_steps::workflow_file(),
                .input_json_ = std::format(R"({{"steps":["index","thumbnails","faces"],"gap_ms":{},"publish_after_ms":{}}})", gap,
                                           publish_after),
                .engine_version_ = "lua-5.5-v8"});
    REQUIRE(run.has_value());
    return std::move(*run);
  }
};

} // namespace

TEST_CASE("paced-steps runs each step at least a gap after the last", "[example][paced_steps]") {
  auto       test = fixture{};
  auto const run  = test.start(60, 0);
  REQUIRE(run.status_ == st::run_status::completed);
  CHECK(run.result_json_ == R"({"published_on_time":true,"steps":["index","thumbnails","faces"]})");
  REQUIRE(test.log_->entries_.size() == 3U);
  for (std::size_t index = 1; index < test.log_->entries_.size(); ++index) {
    CHECK(test.log_->entries_[index].second - test.log_->entries_[index - 1].second >= std::chrono::milliseconds{60});
  }
}

TEST_CASE("paced-steps publishes no earlier than its time, and replays from the recorded times", "[example][paced_steps]") {
  auto       test  = fixture{};
  auto const began = std::chrono::steady_clock::now();
  auto const run   = test.start(10, 300);
  REQUIRE(run.status_ == st::run_status::completed);
  CHECK(std::chrono::steady_clock::now() - began >= std::chrono::milliseconds{300});
  CHECK(run.result_json_ == R"({"published_on_time":true,"steps":["index","thumbnails","faces"]})");
  auto const replayed = test.host_.replay(run.id_);
  REQUIRE(replayed.has_value());
  CHECK(replayed->verdict_ == wf::replay_verdict::consistent);
}
