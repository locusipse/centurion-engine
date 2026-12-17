// Verifies the lua-activity example: the Lua activity labels a photo over its two capabilities; when a lookup fails
// once, the retry reuses the finished calls, calls the clock afresh, and the effect log keeps both attempts; and a key
// outside the grant fails the activity.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.example.lua_activity.toys;
import centurion.engine.example.support;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;

namespace {

namespace example = centurion::engine::example;
namespace rt      = centurion::engine::runtime;
namespace st      = centurion::engine::store;

struct labelled {
  st::workflow_run                                 run_;
  std::vector<st::capability_call>                 calls_;
  std::shared_ptr<example::lua_activity::counters> seen_;
};

auto label(std::string albums, bool busy_once) -> labelled {
  auto registry = std::make_shared<centurion::engine::extension::registry>();
  REQUIRE(example::lua_activity::register_label(*registry).has_value());
  auto seen = std::make_shared<example::lua_activity::counters>();
  auto host = rt::runtime::open({.database_     = {.path_ = ":memory:"},
                                 .extensions_   = registry,
                                 .capabilities_ = example::lua_activity::capabilities(seen, busy_once)});
  REQUIRE(host.has_value());
  auto run = example::support::run_script(*host, {.file_           = example::lua_activity::workflow_file(),
                                                  .input_json_     = std::format(R"({{"id":"p1","albums":[{}]}})", albums),
                                                  .engine_version_ = "lua-5.5-v7",
                                                  .grants_         = example::lua_activity::grants()});
  REQUIRE(run.has_value());
  auto calls = host->effects().calls(run->id_);
  REQUIRE(calls.has_value());
  return {*run, *calls, seen};
}

auto states(std::vector<st::capability_call> const& calls) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& call : calls) {
    out.push_back(std::format("{} {}", call.capability_, st::to_string(call.state_)));
  }
  return out;
}

} // namespace

TEST_CASE("lua-activity labels a photo over its two capabilities", "[example][lua_activity]") {
  auto const done = label("42,7", false);
  INFO(done.run_.error_json_.value_or(""));
  REQUIRE(done.run_.status_ == st::run_status::completed);
  CHECK(done.run_.result_json_ ==
        std::optional<std::string>{R"({"finished_ms":2000,"label":"Holidays, Beach","photo":"p1","started_ms":1000})"});
  CHECK(states(done.calls_) ==
        std::vector<std::string>{"clock.now finished", "kv.get finished", "kv.get finished", "clock.now finished"});
}

TEST_CASE("lua-activity's retry reuses what finished and calls the clock afresh", "[example][lua_activity]") {
  auto const done = label("42,7", true);
  INFO(done.run_.error_json_.value_or(""));
  REQUIRE(done.run_.status_ == st::run_status::completed);
  // The start time is the first attempt's; the finish time is the second's.
  CHECK(done.run_.result_json_ ==
        std::optional<std::string>{R"({"finished_ms":2000,"label":"Holidays, Beach","photo":"p1","started_ms":1000})"});
  CHECK(states(done.calls_) == std::vector<std::string>{"clock.now finished", "kv.get finished", "kv.get failed",
                                                        "clock.now memoized", "kv.get memoized", "kv.get finished",
                                                        "clock.now finished"});
  CHECK(done.seen_->clock_ == 2);
  CHECK(done.seen_->kv_ == 3);
}

TEST_CASE("lua-activity fails when an album isn't found", "[example][lua_activity]") {
  auto const done = label("42,5", false);
  CHECK(done.run_.status_ == st::run_status::failed);
  CHECK(done.run_.error_json_.value_or("").contains("not_found"));
}
