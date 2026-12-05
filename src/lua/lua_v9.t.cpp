// The `lua-5.5-v9` surface (ADR-0022): `workflow.receive` is one durable command. A new one stops the evaluation; a
// recorded one that settled returns the received payload's JSON, or nil when it timed out.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.lua;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace lua      = centurion::engine::lua;
namespace workflow = centurion::engine::workflow;

auto resolver() -> lua::contract_resolver {
  return [](std::string_view) { return lua::contract_lookup{}; };
}

auto consume(workflow::evaluator evaluator, workflow::evaluation_context context,
             std::optional<workflow::evaluation_result>& result) -> centurion::engine::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto evaluate(std::string source, std::vector<workflow::recorded_signal> signals = {},
              lua::host_api api = lua::host_api::durable_v9) -> workflow::evaluation_result {
  auto evaluator = lua::make_evaluator(api, resolver());
  REQUIRE(evaluator.has_value());
  workflow::evaluation_context context{};
  context.definition_.source_ = std::move(source);
  context.run_.input_json_    = "{}";
  context.signals_            = std::move(signals);
  centurion::engine::async::manual_executor  executor;
  centurion::engine::async::task_scope       scope(executor);
  std::optional<workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*evaluator, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

auto received(std::string key, std::string name, std::optional<std::int64_t> timeout_ms, std::optional<std::string> payload)
    -> workflow::recorded_signal {
  return {.command_key_  = std::move(key),
          .name_         = std::move(name),
          .timeout_ms_   = timeout_ms,
          .settled_      = true,
          .payload_json_ = std::move(payload)};
}

} // namespace

TEST_CASE("lua-5.5-v9 names its engine version", "[lua][v9]") {
  CHECK(lua::engine_version(lua::host_api::durable_v9) == "lua-5.5-v9");
}

TEST_CASE("a new receive stops the evaluation with its command (ADR-0022)", "[lua][v9][signal]") {
  auto const open = evaluate(R"lua(workflow.receive("more", "photos.added") workflow.complete("{}"))lua");
  REQUIRE(open.status_ == workflow::evaluation_status::receive_signal);
  REQUIRE(open.signal_.has_value());
  CHECK(open.signal_->command_key_ == "more");
  CHECK(open.signal_->name_ == "photos.added");
  CHECK_FALSE(open.signal_->timeout_ms_.has_value());

  auto const bounded =
      evaluate(R"lua(workflow.receive("more", "photos.added", { timeout_ms = 60000 }) workflow.complete("{}"))lua");
  REQUIRE(bounded.status_ == workflow::evaluation_status::receive_signal);
  CHECK(bounded.signal_->timeout_ms_ == std::optional<std::int64_t>{60'000});
}

TEST_CASE("a settled receive returns its payload JSON, or nil for a timeout, in order (ADR-0022)", "[lua][v9][signal]") {
  auto const result = evaluate(
      R"lua(
local first = workflow.receive("one", "nudge")
local second = workflow.receive("two", "nudge", { timeout_ms = 0 })
workflow.complete(json.encode({ first = json.decode(first).n, timed_out = second == nil }))
)lua",
      {received("one", "nudge", std::nullopt, R"({"n":7})"), received("two", "nudge", 0, std::nullopt)});
  REQUIRE(result.status_ == workflow::evaluation_status::completed);
  CHECK(result.result_json_ == std::optional<std::string>{R"({"first":7,"timed_out":true})"});
  REQUIRE(result.replayed_signals_.size() == 2U);
  CHECK(result.replayed_signals_[1].timeout_ms_ == std::optional<std::int64_t>{0});
  REQUIRE(result.command_order_.size() == 2U);
  CHECK(result.command_order_[0].kind_ == workflow::command_kind::signal);
}

TEST_CASE("a recorded receive that has not settled is invalid history (ADR-0022)", "[lua][v9][signal]") {
  auto open         = received("more", "nudge", std::nullopt, std::nullopt);
  open.settled_     = false;
  auto const result = evaluate(R"lua(workflow.receive("more", "nudge") workflow.complete("{}"))lua", {open});
  REQUIRE(result.status_ == workflow::evaluation_status::failed);
  CHECK(result.error_json_.value_or("").contains("invalid_command_history"));
}

TEST_CASE("a receive's key, name and timeout are bounded, and a bad one fails the run (ADR-0022)", "[lua][v9][signal]") {
  for (auto const* source : {
           R"lua(workflow.receive("", "nudge"))lua",
           R"lua(workflow.receive("k", ""))lua",
           R"lua(workflow.receive("k", "no spaces"))lua",
           R"lua(workflow.receive("k", 5))lua",
           R"lua(workflow.receive("k", string.rep("n", 129)))lua",
           R"lua(workflow.receive("k", "nudge", 100))lua",
           R"lua(workflow.receive("k", "nudge", { timeout_ms = -1 }))lua",
           R"lua(workflow.receive("k", "nudge", { timeout_ms = 2592000001 }))lua",
           R"lua(workflow.receive("k", "nudge", { timeout_ms = 1.5 }))lua",
           R"lua(workflow.receive("k", "nudge", { timeout = 10 }))lua",
           R"lua(pcall(workflow.receive, "k", "") workflow.complete("{}"))lua",
       }) {
    INFO(source);
    auto const result = evaluate(source);
    REQUIRE(result.status_ == workflow::evaluation_status::failed);
    CHECK(result.error_json_.value_or("").contains(R"("code":"invalid_argument")"));
  }
  // The bounds themselves are accepted.
  CHECK(evaluate(R"lua(workflow.receive("k", string.rep("n", 128), { timeout_ms = 0 }))lua").status_ ==
        workflow::evaluation_status::receive_signal);
  CHECK(evaluate(R"lua(workflow.receive("k", "a.B:c_d-9", { timeout_ms = 2592000000 }))lua").status_ ==
        workflow::evaluation_status::receive_signal);
}

TEST_CASE("a receive key that repeats another command's key is invalid history (ADR-0022)", "[lua][v9][signal]") {
  auto const twice = evaluate(
      R"lua(
workflow.receive("same", "nudge")
workflow.sleep("same", 1)
)lua",
      {received("same", "nudge", std::nullopt, "{}")});
  REQUIRE(twice.status_ == workflow::evaluation_status::failed);
  CHECK(twice.error_json_.value_or("").contains("invalid_command_history"));
}

TEST_CASE("lua-5.5-v8 has no receive (ADR-0022)", "[lua][v9][signal]") {
  auto const result = evaluate(R"lua(workflow.receive("k", "nudge"))lua", {}, lua::host_api::durable_v8);
  REQUIRE(result.status_ == workflow::evaluation_status::failed);
  CHECK(result.error_json_.value_or("").contains("lua_runtime_error"));
}
