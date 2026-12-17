// Runs the start-and-forget example: the ingest run completes without waiting for the warm-up it starts,
// the warm-up runs on its own, and starting it again for the same parent returns the same run.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.start_and_forget.gallery;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.store;
import std;

namespace {

namespace example = centurion::engine::example;
namespace rt      = centurion::engine::runtime;
namespace st      = centurion::engine::store;

struct fixture {
  example::support::scratch_directory       space_{"start-and-forget"};
  std::filesystem::path                     database_ = space_.path() / "engine.db";
  centurion::engine::async::thread_executor executor_;
  rt::runtime                               host_;

  fixture() : host_(open(database_, executor_)) {
  }

  static auto open(std::filesystem::path const& database, centurion::engine::async::executor& on) -> rt::runtime {
    auto registry = example::support::make_registry(example::start_and_forget::activities(database), on);
    REQUIRE(registry.has_value());
    auto opened = rt::runtime::open({.database_ = {.path_ = database.string()}, .extensions_ = *registry});
    REQUIRE(opened.has_value());
    REQUIRE(example::start_and_forget::install(*opened).has_value());
    return std::move(*opened);
  }
};

} // namespace

TEST_CASE("start-and-forget completes the ingest and leaves the warm-up to run on its own", "[example][start_and_forget]") {
  auto test   = fixture{};
  auto ingest = rt::start_bundle_run(
      test.host_, {.name_ = "ingest", .input_json_ = R"({"gallery":"summer"})", .principal_ = "local", .request_key_ = "one"});
  REQUIRE(ingest.has_value());
  REQUIRE(test.host_.start().has_value()); // after the start: one scheduler for both runs
  auto const ingested = example::support::settle(test.host_, ingest->id_);
  REQUIRE(ingested.has_value());
  CHECK(ingested->status_ == st::run_status::completed);
  REQUIRE(ingested->result_json_.has_value());
  auto const warmup_run = example::support::member<std::string>(*ingested->result_json_, "warmup_run");
  REQUIRE(warmup_run.has_value());

  auto const warmed = example::support::settle(test.host_, *warmup_run);
  REQUIRE(warmed.has_value());
  CHECK(warmed->status_ == st::run_status::completed);
  CHECK(warmed->result_json_ == R"({"gallery":"summer","warmed":3})");
  CHECK(test.host_.stop().has_value());
}

TEST_CASE("start-and-forget starts one warm-up per parent, however often it is asked", "[example][start_and_forget]") {
  auto       test   = fixture{};
  auto const first  = example::start_and_forget::start_warmup(test.database_, "parent-1", "summer");
  auto const second = example::start_and_forget::start_warmup(test.database_, "parent-1", "summer");
  auto const other  = example::start_and_forget::start_warmup(test.database_, "parent-2", "summer");
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  REQUIRE(other.has_value());
  CHECK(*first == *second);
  CHECK(*first != *other);
}
