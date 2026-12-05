// The `lua-5.5-v8` surface (ADR-0021): `workflow.sleep` and `workflow.sleep_until` are one durable command each. A new
// one stops the evaluation; a recorded one that fired returns its fire time.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.lua;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace lua      = centurion::engine::lua;
namespace store    = centurion::engine::store;
namespace workflow = centurion::engine::workflow;

auto resolver() -> lua::contract_resolver {
  return [](std::string_view) { return lua::contract_lookup{}; };
}

auto consume(workflow::evaluator evaluator, workflow::evaluation_context context,
             std::optional<workflow::evaluation_result>& result) -> centurion::engine::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto evaluate(std::string source, std::vector<workflow::recorded_timer> timers = {},
              lua::host_api api = lua::host_api::durable_v8) -> workflow::evaluation_result {
  auto evaluator = lua::make_evaluator(api, resolver());
  REQUIRE(evaluator.has_value());
  workflow::evaluation_context context{};
  context.definition_.source_ = std::move(source);
  context.run_.input_json_    = "{}";
  context.timers_             = std::move(timers);
  centurion::engine::async::manual_executor  executor;
  centurion::engine::async::task_scope       scope(executor);
  std::optional<workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*evaluator, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

} // namespace

TEST_CASE("lua-5.5-v8 names its engine version", "[lua][v8]") {
  CHECK(lua::engine_version(lua::host_api::durable_v8) == "lua-5.5-v8");
}

TEST_CASE("a new sleep stops the evaluation with its command (ADR-0021)", "[lua][v8][timer]") {
  auto const sleep = evaluate(R"lua(workflow.sleep("settle", 1000) workflow.complete("{}"))lua");
  REQUIRE(sleep.status_ == workflow::evaluation_status::sleep);
  REQUIRE(sleep.timer_.has_value());
  CHECK(sleep.timer_->command_key_ == "settle");
  CHECK(sleep.timer_->kind_ == store::timer_kind::sleep);
  CHECK(sleep.timer_->requested_ms_ == 1000);

  auto const until = evaluate(R"lua(workflow.sleep_until("publish", 1760000000000) workflow.complete("{}"))lua");
  REQUIRE(until.status_ == workflow::evaluation_status::sleep);
  REQUIRE(until.timer_.has_value());
  CHECK(until.timer_->kind_ == store::timer_kind::until);
  CHECK(until.timer_->requested_ms_ == 1'760'000'000'000);
}

TEST_CASE("a fired sleep returns its recorded fire time and is replayed in order (ADR-0021)", "[lua][v8][timer]") {
  auto const result = evaluate(
      R"lua(
local fired = workflow.sleep("settle", 1000)
workflow.complete(json.encode({ fired = fired }))
)lua",
      {workflow::recorded_timer{
          .command_key_ = "settle", .kind_ = store::timer_kind::sleep, .requested_ms_ = 1000, .fired_at_ = 1'760'000'001'234}});
  REQUIRE(result.status_ == workflow::evaluation_status::completed);
  CHECK(result.result_json_ == std::optional<std::string>{R"({"fired":1760000001234})"});
  REQUIRE(result.replayed_timers_.size() == 1U);
  CHECK(result.replayed_timers_[0].command_key_ == "settle");
  REQUIRE(result.command_order_.size() == 1U);
  CHECK(result.command_order_[0].kind_ == workflow::command_kind::timer);
}

TEST_CASE("a recorded timer that has not fired is invalid history (ADR-0021)", "[lua][v8][timer]") {
  auto const result = evaluate(
      R"lua(workflow.sleep("settle", 1000) workflow.complete("{}"))lua",
      {workflow::recorded_timer{
          .command_key_ = "settle", .kind_ = store::timer_kind::sleep, .requested_ms_ = 1000, .fired_at_ = std::nullopt}});
  REQUIRE(result.status_ == workflow::evaluation_status::failed);
  CHECK(result.error_json_.value_or("").contains("invalid_command_history"));
}

TEST_CASE("a sleep's key and time are bounded, and a bad one fails the run (ADR-0021)", "[lua][v8][timer]") {
  for (auto const* source : {
           R"lua(workflow.sleep("", 10))lua",
           R"lua(workflow.sleep("k", -1))lua",
           R"lua(workflow.sleep("k", 2592000001))lua",
           R"lua(workflow.sleep("k", 1.5))lua",
           R"lua(workflow.sleep("k", "10"))lua",
           R"lua(workflow.sleep_until("k", -5))lua",
           R"lua(pcall(workflow.sleep, "k", -1) workflow.complete("{}"))lua",
       }) {
    INFO(source);
    auto const result = evaluate(source);
    REQUIRE(result.status_ == workflow::evaluation_status::failed);
    CHECK(result.error_json_.value_or("").contains(R"("code":"invalid_argument")"));
  }
  // The bounds themselves are accepted.
  CHECK(evaluate(R"lua(workflow.sleep("k", 0))lua").status_ == workflow::evaluation_status::sleep);
  CHECK(evaluate(R"lua(workflow.sleep("k", 2592000000))lua").status_ == workflow::evaluation_status::sleep);
}

TEST_CASE("a sleep key that repeats another command's key is invalid history (ADR-0021)", "[lua][v8][timer]") {
  // The first call replays its record; a second with the same key is refused.
  auto const twice = evaluate(
      R"lua(
workflow.sleep("same", 1)
workflow.sleep("same", 1)
)lua",
      {workflow::recorded_timer{.command_key_ = "same", .kind_ = store::timer_kind::sleep, .requested_ms_ = 1, .fired_at_ = 5}});
  REQUIRE(twice.status_ == workflow::evaluation_status::failed);
  CHECK(twice.error_json_.value_or("").contains("invalid_command_history"));
}

TEST_CASE("lua-5.5-v7 has no sleep (ADR-0021)", "[lua][v8][timer]") {
  auto const result = evaluate(R"lua(workflow.sleep("k", 1))lua", {}, lua::host_api::durable_v7);
  REQUIRE(result.status_ == workflow::evaluation_status::failed);
  CHECK(result.error_json_.value_or("").contains("lua_runtime_error"));
}
