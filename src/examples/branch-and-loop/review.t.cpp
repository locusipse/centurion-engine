// Runs the branch-and-loop example: the loop stops when the reviewer approves, gives up at its cap, and
// replays to the same decisions.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.branch_and_loop.review;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace example = centurion::engine::example;
namespace rt      = centurion::engine::runtime;
namespace st      = centurion::engine::store;

struct fixture {
  centurion::engine::async::thread_executor executor_;
  rt::runtime                               host_;

  fixture() : host_(open(executor_)) {
  }

  static auto open(centurion::engine::async::executor& on) -> rt::runtime {
    auto registry = example::support::make_registry(example::branch_and_loop::activities(), on);
    REQUIRE(registry.has_value());
    auto opened = rt::runtime::open({.database_ = {.path_ = ":memory:"}, .extensions_ = *registry});
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }

  auto review(int approve_at, int max_rounds) -> st::workflow_run {
    auto run = example::support::run_script(
        host_, {.file_       = example::branch_and_loop::workflow_file(),
                .input_json_ = std::format(R"({{"topic":"notes","approve_at":{},"max_rounds":{}}})", approve_at, max_rounds)});
    REQUIRE(run.has_value());
    return std::move(*run);
  }
};

} // namespace

TEST_CASE("branch-and-loop stops at the round the reviewer approves", "[example][branch_and_loop]") {
  auto       test = fixture{};
  auto const run  = test.review(2, 3);
  CHECK(run.status_ == st::run_status::completed);
  CHECK(run.result_json_ == R"json({"rounds":2,"status":"approved","text":"notes, draft 2 (tighten round 1)"})json");
}

TEST_CASE("branch-and-loop gives up at its cap", "[example][branch_and_loop]") {
  auto       test = fixture{};
  auto const run  = test.review(9, 3);
  CHECK(run.status_ == st::run_status::completed);
  CHECK(run.result_json_ == R"({"notes":"tighten round 3","rounds":3,"status":"gave_up"})");
}

TEST_CASE("branch-and-loop replays to the same decisions", "[example][branch_and_loop]") {
  auto       test   = fixture{};
  auto const run    = test.review(3, 5);
  auto const replay = test.host_.replay(run.id_);
  REQUIRE(replay.has_value());
  CHECK(replay->verdict_ == centurion::engine::workflow::replay_verdict::consistent);
  CHECK(replay->commands_ == 6); // three rounds, a draft and a review each
}
