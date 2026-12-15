// Runs the retry-backoff example: a flaky fetch is retried with backoff until it answers, a missing source isn't
// retried, a fetch that never answers runs out of attempts, and a slow mirror is cut off by its timeout (ADR-0020).
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.retry_backoff.mirror;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.store;
import std;

namespace {

namespace example = centurion::engine::example;
namespace rt      = centurion::engine::runtime;
namespace st      = centurion::engine::store;

struct fixture {
  std::shared_ptr<std::atomic<int>>         fetches_ = std::make_shared<std::atomic<int>>(0);
  centurion::engine::async::thread_executor executor_;
  rt::runtime                               host_;

  fixture() : host_(open(fetches_, executor_)) {
  }

  static auto open(std::shared_ptr<std::atomic<int>> const& fetches, centurion::engine::async::executor& on) -> rt::runtime {
    auto registry = example::support::make_registry(example::retry_backoff::activities(fetches), on);
    REQUIRE(registry.has_value());
    auto opened = rt::runtime::open({.database_ = {.path_ = ":memory:"}, .extensions_ = *registry});
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }

  auto sync(std::string_view source, int flaky, bool slow = false) -> st::workflow_run {
    auto run = example::support::run_script(
        host_, {.file_           = example::retry_backoff::workflow_file(),
                .input_json_     = std::format(R"({{"source":"{}","flaky":{},"slow":{}}})", source, flaky, slow),
                .engine_version_ = "lua-5.5-v7"});
    REQUIRE(run.has_value());
    return std::move(*run);
  }
};

} // namespace

TEST_CASE("retry-backoff retries a flaky fetch until it answers", "[example][retry_backoff]") {
  auto       test = fixture{};
  auto const run  = test.sync("photos", 2);
  CHECK(run.status_ == st::run_status::completed);
  CHECK(run.result_json_ == R"({"attempts":3,"bytes":600,"mirrored":true})");
  CHECK(test.fetches_->load() == 3);
}

TEST_CASE("retry-backoff doesn't retry a missing source, and gives up on one that never answers", "[example][retry_backoff]") {
  auto       test    = fixture{};
  auto const missing = test.sync("missing", 0);
  CHECK(missing.status_ == st::run_status::failed);
  CHECK(missing.error_json_ == R"({"cause":"not_found","code":"fetch_failed"})");
  CHECK(test.fetches_->load() == 1);

  auto const down = test.sync("photos", 9);
  CHECK(down.status_ == st::run_status::failed);
  CHECK(down.error_json_ == R"({"cause":"unavailable","code":"fetch_failed"})");
  CHECK(test.fetches_->load() == 1 + 4);
}

TEST_CASE("retry-backoff skips a mirror that outlives its timeout", "[example][retry_backoff]") {
  auto       test = fixture{};
  auto const run  = test.sync("photos", 0, true);
  CHECK(run.status_ == st::run_status::completed);
  CHECK(run.result_json_ == R"({"attempts":1,"bytes":600,"mirror_error":"activity_timed_out","mirrored":false})");
}
