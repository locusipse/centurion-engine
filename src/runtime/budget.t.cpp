// Verifies run resource budgets end to end (ADR-0012): an exhausted budget fails the run with a classified error
// instead of stalling it, and a consumer can give runs a budget, as a runtime profile or per start.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace rt  = centurion::engine::runtime;
namespace st  = centurion::engine::store;
namespace ext = centurion::engine::extension;
namespace act = centurion::engine::activity;

// An extension that completes at once.
class echo final : public ext::activity_handler {
public:
  auto execute(centurion::engine::async::task_scope& /*owned_work*/, act::activity_context /*context*/)
      -> centurion::engine::async::task<act::execution_result> override {
    co_return act::execution_result{.status_        = act::execution_status::succeeded,
                                    .result_json_   = R"({"ok":true})",
                                    .error_class_   = {},
                                    .error_message_ = {},
                                    .error_json_    = std::nullopt,
                                    .retry_after_   = std::nullopt};
  }
};

auto echo_registry(centurion::engine::async::executor& on) -> std::shared_ptr<ext::registry> {
  auto registry = std::make_shared<ext::registry>();
  REQUIRE(registry
              ->register_extension(
                  ext::activity_descriptor{.namespace_               = "test",
                                           .name_                    = "echo",
                                           .contract_version_        = 1,
                                           .input_schema_digest_     = std::string(64, '0'),
                                           .result_schema_digest_    = std::string(64, '0'),
                                           .result_nullable_         = false,
                                           .effect_                  = st::activity_effect::pure,
                                           .required_capabilities_   = {},
                                           .max_concurrent_attempts_ = 4},
                  [] { return std::make_unique<echo>(); }, on)
              .has_value());
  REQUIRE(registry->authorize("test.echo@1", {}).has_value());
  return registry;
}

// A script that runs `count` echo activities one after another.
auto steps(int count) -> std::string {
  return std::format(R"(for i = 1, {} do workflow.activity("step" .. i, "test.echo@1", "{{}}") end
workflow.complete('{{"done":true}}'))",
                     count);
}

struct outcome {
  std::optional<st::workflow_run> run_;
  bool                            stopped_cleanly_{};
  std::string                     stop_error_;
};

auto run_script(rt::runtime_options options, rt::script_start start) -> outcome {
  auto executor       = centurion::engine::async::thread_executor{};
  options.extensions_ = echo_registry(executor);
  auto host           = rt::runtime::open(std::move(options));
  REQUIRE(host.has_value());
  auto const run = rt::start_script_run(*host, start);
  REQUIRE(run.has_value());
  REQUIRE(host->start().has_value());
  auto const settled      = host->run_until_settled(run->id_, std::chrono::seconds{20});
  auto const stopped      = host->stop();
  auto       result       = outcome{};
  result.stopped_cleanly_ = stopped.has_value();
  result.stop_error_      = stopped ? std::string{} : std::string(stopped.error().message());
  auto const latest       = host->workflows().run(run->id_);
  REQUIRE(latest.has_value());
  result.run_ = *latest;
  REQUIRE(settled.has_value());
  return result;
}

auto script(int count) -> rt::script_start {
  return rt::script_start{.source_         = steps(count),
                          .name_           = "budget",
                          .engine_version_ = "lua-5.5-v5",
                          .input_json_     = "{}",
                          .principal_      = "local",
                          .auto_resume_    = true};
}

} // namespace

TEST_CASE("a run that exhausts its attempt budget fails with resource_exhausted instead of stalling", "[runtime][budget]") {
  // The compiled default admits 16 attempts per run.
  auto const result = run_script(rt::runtime_options{.database_ = {.path_ = ":memory:"}}, script(17));
  INFO(result.stop_error_);
  CHECK(result.stopped_cleanly_);
  REQUIRE(result.run_.has_value());
  CHECK(result.run_->status_ == st::run_status::failed);
  CHECK(result.run_->error_json_.value_or("").contains(R"("code":"resource_exhausted")"));
  CHECK(result.run_->error_json_.value_or("").contains(R"("ceiling":"attempt_ceiling")"));
}
