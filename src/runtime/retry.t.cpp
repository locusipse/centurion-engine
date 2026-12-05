// Verifies per-call retry policies end to end (ADR-0020): a `lua-5.5-v7` call's options decide how often and how fast
// a failed step is retried, `workflow.try_activity` returns the last failure as a value, and `workflow.fail` ends the
// run with a structured error.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;
import std;

namespace {

namespace rt  = centurion::engine::runtime;
namespace st  = centurion::engine::store;
namespace ext = centurion::engine::extension;
namespace act = centurion::engine::activity;

// Fails its first `fail` attempts (from its input, `{"fail":N}`), each with a retryable error whose code is `gone` when
// the input says so and `busy` otherwise, then completes with the attempt number. Counts the calls it served.
class flaky final : public ext::activity_handler {
public:
  explicit flaky(std::shared_ptr<std::atomic<int>> calls) : _calls(std::move(calls)) {
  }

  auto execute(centurion::engine::async::task_scope& /*owned_work*/, act::activity_context context)
      -> centurion::engine::async::task<act::execution_result> override {
    _calls->fetch_add(1);
    auto const& activity = context.claim_.activity_;
    auto const  input    = std::string_view{activity.input_json_};
    auto const  at       = input.find("\"fail\":");
    auto        fail     = 0;
    if (at != std::string_view::npos)
      std::from_chars(input.data() + at + 7, input.data() + input.size(), fail);
    // `{"slow":N}`: the first N attempts wait, until stopped, longer than any test's timeout; what they return is late.
    auto const slow_at = input.find("\"slow\":");
    auto       slow    = 0;
    if (slow_at != std::string_view::npos)
      std::from_chars(input.data() + slow_at + 7, input.data() + input.size(), slow);
    if (std::cmp_less_equal(activity.attempt_count_, slow)) {
      co_await centurion::engine::async::sleep_for(std::chrono::seconds{30}, context.cancellation_);
      co_return act::execution_result{.status_        = act::execution_status::succeeded,
                                      .result_json_   = R"({"late":true})",
                                      .error_class_   = {},
                                      .error_message_ = {},
                                      .error_json_    = std::nullopt,
                                      .retry_after_   = std::nullopt};
    }
    if (std::cmp_less_equal(activity.attempt_count_, fail)) {
      auto const code = input.contains("gone") ? "gone" : "busy";
      co_return act::execution_result{.status_        = act::execution_status::failed,
                                      .result_json_   = std::nullopt,
                                      .error_class_   = code,
                                      .error_message_ = "not yet",
                                      .error_json_ = std::format(R"({{"code":"{}","message":"not yet","retryable":true}})", code),
                                      .retry_after_ = std::nullopt};
    }
    co_return act::execution_result{.status_        = act::execution_status::succeeded,
                                    .result_json_   = std::format(R"({{"attempt":{}}})", activity.attempt_count_),
                                    .error_class_   = {},
                                    .error_message_ = {},
                                    .error_json_    = std::nullopt,
                                    .retry_after_   = std::nullopt};
  }

private:
  std::shared_ptr<std::atomic<int>> _calls;
};

struct outcome {
  st::workflow_run run_;
  int              calls_{};
};

auto run(std::string source) -> outcome {
  auto executor = centurion::engine::async::thread_executor{};
  auto calls    = std::make_shared<std::atomic<int>>(0);
  auto registry = std::make_shared<ext::registry>();
  REQUIRE(registry
              ->register_extension(
                  ext::activity_descriptor{.namespace_               = "test",
                                           .name_                    = "flaky",
                                           .contract_version_        = 1,
                                           .input_schema_digest_     = std::string(64, '0'),
                                           .result_schema_digest_    = std::string(64, '0'),
                                           .result_nullable_         = false,
                                           .effect_                  = st::activity_effect::idempotent,
                                           .required_capabilities_   = {},
                                           .max_concurrent_attempts_ = 4},
                  [calls] { return std::make_unique<flaky>(calls); }, executor)
              .has_value());
  REQUIRE(registry->authorize("test.flaky@1", {}).has_value());
  auto host = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = ":memory:"}, .extensions_ = registry});
  REQUIRE(host.has_value());
  auto const started = rt::start_script_run(*host, rt::script_start{.source_         = std::move(source),
                                                                    .name_           = "retry",
                                                                    .engine_version_ = "lua-5.5-v7",
                                                                    .input_json_     = "{}",
                                                                    .principal_      = "local"});
  REQUIRE(started.has_value());
  auto const settled = host->run_until_settled(started->id_, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  return {*settled->run_, calls->load()};
}

} // namespace

TEST_CASE("a call's retry policy retries a retryable failure until it succeeds (ADR-0020)", "[runtime][retry]") {
  auto const done = run(R"lua(
return workflow.complete(workflow.activity("fetch", "test.flaky@1", '{"fail":2}',
  { retry = { max_attempts = 3, initial_ms = 10, jitter = false } })))lua");
  CHECK(done.run_.status_ == st::run_status::completed);
  CHECK(done.run_.result_json_ == R"({"attempt":3})");
  CHECK(done.calls_ == 3);
}

TEST_CASE("try_activity returns the last failure once the attempts are used up, and fail ends the run (ADR-0020)",
          "[runtime][retry][try]") {
  auto const gave_up = run(R"lua(
local body, err = workflow.try_activity("fetch", "test.flaky@1", '{"fail":5}',
  { retry = { max_attempts = 2, initial_ms = 10 } })
if body then return workflow.complete(body) end
workflow.fail(json.encode({ code = "gave_up", last = json.decode(err).code })))lua");
  CHECK(gave_up.run_.status_ == st::run_status::failed);
  CHECK(gave_up.run_.error_json_ == R"({"code":"gave_up","last":"busy"})");
  CHECK(gave_up.calls_ == 2);
}

TEST_CASE("a non_retryable code and the legacy policy each stop after one attempt (ADR-0020)", "[runtime][retry]") {
  auto const named = run(R"lua(
local body, err = workflow.try_activity("fetch", "test.flaky@1", '{"fail":5,"gone":true}',
  { retry = { max_attempts = 5, initial_ms = 10, non_retryable = { "gone" } } })
return workflow.complete(json.encode({ code = json.decode(err).code })))lua");
  CHECK(named.run_.result_json_ == R"({"code":"gone"})");
  CHECK(named.calls_ == 1);

  // No options: the handler decides, and it asked for no retry, so one attempt fails the run as on v6.
  auto const legacy = run(R"lua(return workflow.complete(workflow.activity("fetch", "test.flaky@1", '{"fail":1}')))lua");
  CHECK(legacy.run_.status_ == st::run_status::failed);
  CHECK(legacy.calls_ == 1);
}

TEST_CASE("an attempt that outlives its attempt timeout is stopped, and the call retries it (ADR-0020)",
          "[runtime][retry][timeout]") {
  auto const done = run(R"lua(
return workflow.complete(workflow.activity("fetch", "test.flaky@1", '{"slow":1}',
  { attempt_timeout_ms = 1000, retry = { max_attempts = 2, initial_ms = 10 } })))lua");
  CHECK(done.run_.status_ == st::run_status::completed);
  CHECK(done.run_.result_json_ == R"({"attempt":2})");
  CHECK(done.calls_ == 2);
}

TEST_CASE("a running activity past its call's timeout fails for good, whatever attempts are left (ADR-0020)",
          "[runtime][retry][timeout]") {
  auto const timed_out = run(R"lua(
local body, err = workflow.try_activity("fetch", "test.flaky@1", '{"slow":9}',
  { timeout_ms = 1000, retry = { max_attempts = 5, initial_ms = 10 } })
return workflow.complete(json.encode({ code = json.decode(err).code })))lua");
  CHECK(timed_out.run_.status_ == st::run_status::completed);
  CHECK(timed_out.run_.result_json_ == R"({"code":"activity_timed_out"})");
  CHECK(timed_out.calls_ == 1);
}
