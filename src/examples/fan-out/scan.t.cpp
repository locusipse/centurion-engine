// Runs the fan-out example: a scan waits on one owned child per gallery, reads their results, and starts a
// detached warm-up; `collect_all` reports a broken gallery as a value, and `fail_fast` stops at it.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.example.fan_out.scan;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.store;
import std;

namespace {

namespace example = centurion::engine::example::fan_out;
namespace support = centurion::engine::example::support;
namespace st      = centurion::engine::store;

auto scan(std::vector<std::string> const& galleries, int concurrency, std::string_view on_failure)
    -> std::pair<st::workflow_run, std::optional<st::workflow_run>> {
  auto const space = support::scratch_directory{"fan-out"};
  auto       host  = centurion::engine::runtime::runtime::open({.database_ = {.path_ = (space.path() / "engine.db").string()}});
  REQUIRE(host.has_value());
  REQUIRE(example::install(*host).has_value());
  auto run = example::start_scan(*host, galleries, concurrency, on_failure);
  REQUIRE(run.has_value());
  REQUIRE(host->recover().has_value());
  REQUIRE(host->start().has_value());
  auto const scanned = support::settle(*host, run->id_);
  REQUIRE(scanned.has_value());
  std::optional<st::workflow_run> warmed;
  if (scanned->result_json_) {
    if (auto const warmup = support::member<std::string>(*scanned->result_json_, "warmup_run")) {
      auto settled = support::settle(*host, *warmup);
      REQUIRE(settled.has_value());
      warmed = *settled;
    }
  }
  REQUIRE(host->stop().has_value());
  return {*scanned, warmed};
}

} // namespace

TEST_CASE("fan-out collects every gallery's outcome and starts a warm-up it doesn't wait for", "[example][fan_out]") {
  auto const [run, warmup] = scan({"summer", "broken-roll", "autumn", "winter"}, 2, "collect_all");
  REQUIRE(run.status_ == st::run_status::completed);
  auto const result = run.result_json_.value_or("");
  CHECK(support::member<std::int64_t>(result, "succeeded") == 3);
  CHECK(support::member<std::string>(result, "failed") == "broken-roll");
  CHECK(support::member<std::int64_t>(result, "skipped") == 0);
  CHECK(support::member<std::int64_t>(result, "images") == 18); // summer, autumn, winter: six letters each
  REQUIRE(warmup.has_value());
  CHECK(warmup->status_ == st::run_status::completed);
  CHECK(warmup->result_json_ == R"({"thumbnails":18})");
  CHECK_FALSE(warmup->parent_run_id_.has_value());
}

TEST_CASE("fan-out with fail_fast stops at the first broken gallery and skips the rest", "[example][fan_out]") {
  auto const [run, warmup] = scan({"broken-roll", "summer", "autumn"}, 1, "fail_fast");
  REQUIRE(run.status_ == st::run_status::completed);
  auto const result = run.result_json_.value_or("");
  CHECK(support::member<std::int64_t>(result, "succeeded") == 0);
  CHECK(support::member<std::string>(result, "failed") == "broken-roll");
  CHECK(support::member<std::int64_t>(result, "skipped") == 2);
  CHECK(support::member<std::int64_t>(result, "images") == 0);
  REQUIRE(warmup.has_value());
  CHECK(warmup->result_json_ == R"({"thumbnails":0})");
}
