// Verifies `retry_delay` (ADR-0020): the legacy policy leaves the decision to the handler; a version-2 policy retries
// only a retryable failure whose code it doesn't exclude, while attempts are left, after its backoff.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.activity;
import centurion.engine.store;
import std;

namespace {

namespace act = centurion::engine::activity;
namespace st  = centurion::engine::store;
using std::chrono::milliseconds;

auto activity(std::uint64_t attempt, std::string policy) -> st::activity {
  return st::activity{
      .id_                         = "a",
      .run_id_                     = "r",
      .command_key_                = "fetch",
      .activity_type_              = "test.flaky@1",
      .effect_                     = st::activity_effect::idempotent,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .status_                     = st::activity_status::running,
      .input_json_                 = "{}",
      .input_sha256_               = "",
      .result_json_                = std::nullopt,
      .error_json_                 = std::nullopt,
      .retry_policy_json_          = std::move(policy),
      .timeout_at_                 = std::nullopt,
      .next_attempt_at_            = std::nullopt,
      .lease_owner_                = std::nullopt,
      .lease_expires_at_           = std::nullopt,
      .heartbeat_at_               = std::nullopt,
      .lease_generation_           = 0,
      .cancellation_generation_    = 0,
      .attempt_count_              = attempt,
      .created_at_                 = {},
      .started_at_                 = std::nullopt,
      .completed_at_               = std::nullopt,
      .contract_id_                = std::nullopt,
  };
}

auto failure(std::optional<std::string> error_json, std::optional<milliseconds> retry_after = std::nullopt)
    -> act::execution_result {
  return act::execution_result{.status_        = act::execution_status::failed,
                               .result_json_   = std::nullopt,
                               .error_class_   = "x",
                               .error_message_ = "x",
                               .error_json_    = std::move(error_json),
                               .retry_after_   = retry_after};
}

auto policy(std::string_view extra = "") -> std::string {
  return std::format(R"({{"attempt_timeout_ms":null,"backoff":3,"initial_ms":100,"jitter":false,"max_attempts":4,)"
                     R"("max_ms":1000,"non_retryable":["gone"],"schema_version":2,"timeout_ms":null{}}})",
                     extra);
}

constexpr auto transient = R"({"code":"busy","message":"x","retryable":true})";

} // namespace

TEST_CASE("the legacy policy leaves the retry to the handler", "[activity][retry]") {
  CHECK(act::retry_delay(activity(9, R"({"max_attempts":1})"), failure(transient)) == std::nullopt);
  CHECK(act::retry_delay(activity(9, R"({"max_attempts":1})"), failure(std::nullopt, milliseconds{250})) == milliseconds{250});
}

TEST_CASE("a version-2 policy backs off exponentially up to its cap, while attempts are left", "[activity][retry]") {
  CHECK(act::retry_delay(activity(1, policy()), failure(transient)) == milliseconds{100});
  CHECK(act::retry_delay(activity(2, policy()), failure(transient)) == milliseconds{300});
  CHECK(act::retry_delay(activity(3, policy()), failure(transient)) == milliseconds{900});
  CHECK(act::retry_delay(activity(4, policy()), failure(transient)) == std::nullopt); // the fourth was the last
  // The handler's retry_after_ is a floor, and also marks a failure retryable.
  CHECK(act::retry_delay(activity(1, policy()), failure(std::nullopt, milliseconds{700})) == milliseconds{700});
  CHECK(act::retry_delay(activity(3, policy()), failure(std::nullopt, milliseconds{5})) == milliseconds{900});
}

TEST_CASE("a version-2 policy retries only what the handler marks retryable and the call doesn't exclude", "[activity][retry]") {
  CHECK(act::retry_delay(activity(1, policy()), failure(std::nullopt)) == std::nullopt);
  CHECK(act::retry_delay(activity(1, policy()), failure(R"({"code":"busy"})")) == std::nullopt);
  CHECK(act::retry_delay(activity(1, policy()), failure(R"({"code":"busy","retryable":false})")) == std::nullopt);
  CHECK(act::retry_delay(activity(1, policy()), failure(R"({"code":"gone","retryable":true})")) == std::nullopt);
  CHECK(act::retry_delay(activity(1, policy()), failure(R"({"code":"gone"})", milliseconds{10})) == std::nullopt);
}

TEST_CASE("jitter draws each delay from the upper half of the backoff", "[activity][retry]") {
  auto const jittered = std::string(policy()).replace(policy().find("\"jitter\":false"), 14, "\"jitter\":true");
  for (int i = 0; i < 200; ++i) {
    auto const delay = act::retry_delay(activity(2, jittered), failure(transient));
    REQUIRE(delay.has_value());
    CHECK(*delay >= milliseconds{150});
    CHECK(*delay <= milliseconds{300});
  }
}

TEST_CASE("only a well-formed version-2 document is a call policy", "[activity][retry][store]") {
  auto const parsed = st::parse_call_policy(policy());
  REQUIRE(parsed.has_value());
  CHECK(parsed->max_attempts_ == 4U);
  CHECK(parsed->backoff_ == 3.0);
  CHECK(parsed->non_retryable_ == std::vector<std::string>{"gone"});
  CHECK_FALSE(parsed->timeout_.has_value());
  auto const timed =
      st::parse_call_policy(std::string(policy()).replace(policy().find("\"timeout_ms\":null"), 17, "\"timeout_ms\":5000"));
  REQUIRE(timed.has_value());
  CHECK(timed->timeout_ == milliseconds{5000});
  for (auto const* other : {R"({"max_attempts":1})", "{}", "not json", R"({"schema_version":3,"max_attempts":2})",
                            R"({"schema_version":2,"max_attempts":0,"initial_ms":1,"max_ms":1,"backoff":2,"jitter":true})"}) {
    INFO(other);
    CHECK_FALSE(st::parse_call_policy(other).has_value());
  }
}
