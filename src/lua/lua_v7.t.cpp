// The `lua-5.5-v7` surface: options on `workflow.activity`, frozen as a canonical retry policy
// document; `workflow.try_activity`, which returns a failed step as `nil, error`; and `workflow.fail`.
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
  return [](std::string_view) {
    return lua::contract_lookup{
        .registered_ = true, .authorized_ = true, .effect_ = store::activity_effect::idempotent, .contract_id_ = "contract-7"};
  };
}

auto consume(workflow::evaluator evaluator, workflow::evaluation_context context,
             std::optional<workflow::evaluation_result>& result) -> centurion::engine::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto recorded(store::activity_status status, std::optional<std::string> result_json = std::nullopt,
              std::optional<std::string> error_json = std::nullopt, std::string policy = R"json({"max_attempts":1})json")
    -> store::activity {
  return store::activity{
      .id_                         = "019e0000-0000-7000-8000-000000000020",
      .run_id_                     = "019e0000-0000-7000-8000-000000000010",
      .command_key_                = "fetch",
      .activity_type_              = "media.fetch@1",
      .effect_                     = store::activity_effect::idempotent,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .status_                     = status,
      .input_json_                 = "{}",
      .input_sha256_               = "",
      .result_json_                = std::move(result_json),
      .error_json_                 = std::move(error_json),
      .retry_policy_json_          = std::move(policy),
      .timeout_at_                 = std::nullopt,
      .next_attempt_at_            = std::nullopt,
      .lease_owner_                = std::nullopt,
      .lease_expires_at_           = std::nullopt,
      .heartbeat_at_               = std::nullopt,
      .lease_generation_           = 0,
      .cancellation_generation_    = 0,
      .attempt_count_              = 1,
      .created_at_                 = {},
      .started_at_                 = std::nullopt,
      .completed_at_               = std::nullopt,
      .contract_id_                = "contract-7",
  };
}

auto evaluate(std::string source, std::vector<store::activity> activities = {}, lua::host_api api = lua::host_api::durable_v7)
    -> workflow::evaluation_result {
  auto evaluator = lua::make_evaluator(api, resolver());
  REQUIRE(evaluator.has_value());
  workflow::evaluation_context context{};
  context.definition_.source_ = std::move(source);
  context.run_.input_json_    = "{}";
  context.activities_         = std::move(activities);
  centurion::engine::async::manual_executor  executor;
  centurion::engine::async::task_scope       scope(executor);
  std::optional<workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*evaluator, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

auto scheduled_policy(workflow::evaluation_result const& result) -> std::string {
  if (result.status_ != workflow::evaluation_status::schedule_activity || !result.activity_) {
    FAIL("the evaluation did not schedule an activity: " << result.error_json_.value_or("(no error)"));
  }
  return result.activity_->retry_policy_json_;
}

auto completed_with(workflow::evaluation_result const& result) -> std::string {
  if (result.status_ != workflow::evaluation_status::completed) {
    FAIL("the evaluation did not complete: " << result.error_json_.value_or("(no error)"));
  }
  return result.result_json_.value_or("");
}

auto failed_with(workflow::evaluation_result const& result, std::string_view code) -> bool {
  return result.status_ == workflow::evaluation_status::failed && result.error_json_ &&
         result.error_json_->contains(std::format(R"("code":"{}")", code));
}

} // namespace

TEST_CASE("v7 freezes a call's options as a canonical retry policy document", "[lua][v7][options]") {
  auto const full = evaluate(R"lua(
return workflow.complete(workflow.activity("fetch", "media.fetch@1", "{}", {
  retry = { max_attempts = 5, initial_ms = 500, backoff = 1.5, max_ms = 30000, jitter = false,
            non_retryable = { "not_found", "invalid_argument", "not_found" } },
  attempt_timeout_ms = 30000,
  timeout_ms = 600000,
})))lua");
  CHECK(scheduled_policy(full) ==
        R"({"attempt_timeout_ms":30000,"backoff":1.5,"initial_ms":500,"jitter":false,"max_attempts":5,"max_ms":30000,)"
        R"("non_retryable":["invalid_argument","not_found"],"schema_version":2,"timeout_ms":600000})");

  auto const defaults = evaluate(R"lua(return workflow.complete(workflow.activity("fetch", "media.fetch@1", "{}", {})))lua");
  CHECK(scheduled_policy(defaults) ==
        R"({"attempt_timeout_ms":null,"backoff":2,"initial_ms":1000,"jitter":true,"max_attempts":1,"max_ms":60000,)"
        R"("non_retryable":[],"schema_version":2,"timeout_ms":null})");

  // Without options, the legacy document: the handler decides, as on v6.
  auto const legacy = evaluate(R"lua(return workflow.complete(workflow.activity("fetch", "media.fetch@1", "{}")))lua");
  CHECK(scheduled_policy(legacy) == R"({"max_attempts":1})");
}

TEST_CASE("v7 refuses options it can't freeze, and pcall can't hide it", "[lua][v7][options]") {
  for (auto const* options :
       {"{ retries = {} }", "{ retry = { max_attempts = 0 } }", "{ retry = { max_attempts = 101 } }",
        "{ retry = { max_attempts = 2.5 } }", "{ retry = { backoff = 0.5 } }", "{ retry = { initial_ms = 5000, max_ms = 1000 } }",
        "{ retry = { jitter = 1 } }", "{ retry = { non_retryable = { '' } } }", "{ attempt_timeout_ms = 999 }",
        "{ timeout_ms = 86400001 }", "'fast'"}) {
    INFO(options);
    auto const result = evaluate(std::format(R"lua(
local ok = pcall(workflow.activity, "fetch", "media.fetch@1", "{{}}", {})
return workflow.complete("{{}}"))lua",
                                             options));
    CHECK(failed_with(result, "invalid_argument"));
  }
}

TEST_CASE("v6 ignores a fourth argument and has neither try_activity nor fail", "[lua][v7][compatibility]") {
  auto const ignored =
      evaluate(R"lua(return workflow.complete(workflow.activity("fetch", "media.fetch@1", "{}", { retry = 5 })))lua", {},
               lua::host_api::durable_v6);
  CHECK(scheduled_policy(ignored) == R"({"max_attempts":1})");
  auto const surface = evaluate(
      R"lua(return workflow.complete(json.encode({ try = workflow.try_activity == nil, fail = workflow.fail == nil })))lua", {},
      lua::host_api::durable_v6);
  CHECK(completed_with(surface) == R"({"fail":true,"try":true})");
}

TEST_CASE("try_activity returns a failed step as nil and its error, and the script goes on", "[lua][v7][try]") {
  constexpr std::string_view source = R"lua(
local body, err = workflow.try_activity("fetch", "media.fetch@1", "{}", { retry = { max_attempts = 3 } })
if body then return workflow.complete(body) end
return workflow.complete(json.encode({ recovered = json.decode(err).code })))lua";
  auto const                 policy = scheduled_policy(evaluate(std::string{source}));

  auto const failed =
      evaluate(std::string{source}, {recorded(store::activity_status::failed, std::nullopt,
                                              R"({"code":"not_found","message":"gone","retryable":false})", policy)});
  CHECK(completed_with(failed) == R"({"recovered":"not_found"})");
  REQUIRE(failed.replayed_commands_.size() == 1U);
  CHECK(failed.replayed_commands_.front().retry_policy_json_ == policy);

  auto const completed =
      evaluate(std::string{source}, {recorded(store::activity_status::completed, R"({"n":1})", std::nullopt, policy)});
  CHECK(completed_with(completed) == R"({"n":1})");
}

TEST_CASE("try_activity still fails the run on the engine's limits and on cancellation", "[lua][v7][try]") {
  constexpr std::string_view source    = R"lua(
local body, err = workflow.try_activity("fetch", "media.fetch@1", "{}")
return workflow.complete(json.encode({ caught = err ~= nil })))lua";
  auto const                 exhausted = evaluate(
      std::string{source},
      {recorded(
          store::activity_status::failed, std::nullopt,
          R"({"ceiling":"attempt_ceiling","code":"resource_exhausted","limit":16,"message":"used up","retryable":false})")});
  CHECK(failed_with(exhausted, "resource_exhausted"));
  auto const cancelled = evaluate(std::string{source}, {recorded(store::activity_status::cancelled, std::nullopt,
                                                                 R"({"code":"cancelled","message":"x","retryable":false})")});
  CHECK(failed_with(cancelled, "cancelled"));

  // workflow.activity is unchanged on v7: a failed step ends the run, and pcall can't catch it.
  auto const plain = evaluate(
      R"lua(
local ok = pcall(workflow.activity, "fetch", "media.fetch@1", "{}")
return workflow.complete(json.encode({ caught = not ok })))lua",
      {recorded(store::activity_status::failed, std::nullopt, R"({"code":"not_found","message":"gone","retryable":false})")});
  CHECK(failed_with(plain, "not_found"));
}

TEST_CASE("workflow.fail ends the run with a structured error at once", "[lua][v7][fail]") {
  auto const failed = evaluate(R"lua(
pcall(workflow.fail, json.encode({ code = "refresh_failed", gallery = "summer" }))
return workflow.complete("{}"))lua");
  REQUIRE(failed.status_ == workflow::evaluation_status::failed);
  CHECK(failed.error_json_ == R"({"code":"refresh_failed","gallery":"summer"})");

  for (auto const* argument : {"'not json'", "'[1]'", "'{}'", R"('{"code":""}')", R"('{"code":3}')"}) {
    INFO(argument);
    auto const refused = evaluate(std::format(R"lua(
local ok = pcall(workflow.fail, {})
return workflow.complete(json.encode({{ refused = not ok }})))lua",
                                              argument));
    CHECK(completed_with(refused) == R"({"refused":true})");
  }
}

// An activity's error is the host's own JSON and may carry any member. Only a bundle's own step reads one as `fatal`.
TEST_CASE("a recorded activity error with a fatal member is still a value of try_activity", "[lua][v7][try_activity]") {
  for (auto const api : {lua::host_api::durable_v7, lua::host_api::durable_v13, lua::host_api::durable_v15}) {
    for (auto const* fatal : {"true", "false"}) {
      auto const error = std::format(R"({{"code":"disk_full","message":"full","retryable":false,"fatal":{}}})", fatal);
      auto const run   = evaluate(R"lua(local value, failure = workflow.try_activity("fetch", "media.fetch@1", "{}")
workflow.complete(json.encode({ code = json.decode(failure).code, value = value == nil })))lua",
                                  {recorded(store::activity_status::failed, std::nullopt, error)}, api);
      CHECK(completed_with(run) == R"({"code":"disk_full","value":true})");
    }
  }
}
