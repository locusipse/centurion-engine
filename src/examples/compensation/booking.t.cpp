// Runs the compensation example: a declined card releases the hold, a good card keeps it, and on lua-5.5-v5 a
// failing activity fails the run before the script can compensate. On lua-5.5-v7 the failure is a value, so the
// script releases the hold and fails the run with its own reason (ADR-0020).
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.compensation.booking;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.store;
import std;

namespace {

namespace example = centurion::engine::example;
namespace rt      = centurion::engine::runtime;
namespace st      = centurion::engine::store;

struct fixture {
  std::shared_ptr<example::compensation::inventory> stock_ = std::make_shared<example::compensation::inventory>();
  centurion::engine::async::thread_executor         executor_;
  rt::runtime                                       host_;

  fixture() : host_(open(stock_, executor_)) {
  }

  static auto open(std::shared_ptr<example::compensation::inventory> const& stock, centurion::engine::async::executor& on)
      -> rt::runtime {
    auto registry = example::support::make_registry(example::compensation::activities(stock), on);
    REQUIRE(registry.has_value());
    auto opened = rt::runtime::open({.database_ = {.path_ = ":memory:"}, .extensions_ = *registry});
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }

  auto book(std::string_view card, bool v7 = false) -> st::workflow_run {
    auto run = example::support::run_script(
        host_, {.file_           = v7 ? example::compensation::workflow_file_v7() : example::compensation::workflow_file(),
                .input_json_     = std::format(R"({{"item":"room-12","amount":120,"card":"{}"}})", card),
                .engine_version_ = v7 ? "lua-5.5-v7" : "lua-5.5-v5"});
    REQUIRE(run.has_value());
    return std::move(*run);
  }
};

} // namespace

TEST_CASE("compensation keeps the hold when payment succeeds", "[example][compensation]") {
  auto       test = fixture{};
  auto const run  = test.book("ok");
  CHECK(run.status_ == st::run_status::completed);
  CHECK(run.result_json_ == R"({"hold":"hold-room-12","status":"booked"})");
  CHECK(test.stock_->holds() == std::vector<std::string>{"hold-room-12"});
}

TEST_CASE("compensation releases the hold when the card is declined", "[example][compensation]") {
  auto       test = fixture{};
  auto const run  = test.book("declined");
  CHECK(run.status_ == st::run_status::completed);
  CHECK(run.result_json_ == R"({"reason":"card declined","status":"declined"})");
  CHECK(test.stock_->holds().empty());
}

TEST_CASE("compensation can't run when an activity fails: the run fails and the hold stays", "[example][compensation]") {
  auto       test = fixture{};
  auto const run  = test.book("broken");
  CHECK(run.status_ == st::run_status::failed);
  REQUIRE(run.error_json_.has_value());
  CHECK(run.error_json_->find("payment_unavailable") != std::string::npos);
  CHECK(test.stock_->holds() == std::vector<std::string>{"hold-room-12"});
}

TEST_CASE("compensation on v7 releases the hold when payment fails, and fails the run with its reason",
          "[example][compensation]") {
  auto       test = fixture{};
  auto const run  = test.book("broken", true);
  CHECK(run.status_ == st::run_status::failed);
  CHECK(run.error_json_ == R"({"cause":"payment_unavailable","code":"payment_failed","released":"hold-room-12"})");
  CHECK(test.stock_->holds().empty());
  // The paths that already worked are unchanged.
  CHECK(test.book("declined", true).result_json_ == R"({"reason":"card declined","status":"declined"})");
  CHECK(test.book("ok", true).result_json_ == R"({"hold":"hold-room-12","status":"booked"})");
}
