// Moved from Centurion tests/lua (b98cb4aa), without the case that runs Centurion's built-in
// interactive chat workflow, which stays in Centurion.
// Verifies sandboxed Lua workflow evaluation and durable host calls.
// The suite covers language/API versions, command decoding, replay, instruction and memory ceilings, forbidden libraries,
// malformed workflows, deterministic results, and store-backed host behavior.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.lua;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  // The engine's bounded defaults (Centurion's tests resolved its runtime policy with no overrides).
  auto const [policy, budget] = centurion::engine::store::default_admission_snapshots();
  return {std::string{policy}, std::string{budget}};
}

auto context_with_source(std::string source, std::string input_json = "{}",
                         std::vector<centurion::engine::store::activity>    activities   = {},
                         std::vector<centurion::engine::store::interaction> interactions = {})
    -> centurion::engine::workflow::evaluation_context {
  return centurion::engine::workflow::evaluation_context{
      .definition_ =
          centurion::engine::store::workflow_definition{
              .id_                    = "019e0000-0000-7000-8000-000000000001",
              .name_                  = "lua-sandbox-test",
              .version_               = 1,
              .source_                = std::move(source),
              .source_sha256_         = std::string(64, 'a'),
              .lua_version_           = "5.5",
              .engine_version_        = "lua-5.5",
              .capabilities_json_     = "{}",
              .default_policy_json_   = "{}",
              .origin_                = centurion::engine::store::workflow_origin::builtin,
              .created_by_session_id_ = std::nullopt,
              .created_at_            = {},
          },
      .run_ =
          centurion::engine::store::workflow_run{
              .id_                      = "019e0000-0000-7000-8000-000000000010",
              .definition_id_           = "019e0000-0000-7000-8000-000000000001",
              .parent_run_id_           = std::nullopt,
              .root_run_id_             = "019e0000-0000-7000-8000-000000000010",
              .continued_from_run_id_   = std::nullopt,
              .history_generation_      = 0,
              .parent_command_key_      = std::nullopt,
              .status_                  = centurion::engine::store::run_status::running,
              .input_json_              = std::move(input_json),
              .result_json_             = std::nullopt,
              .error_json_              = std::nullopt,
              .policy_snapshot_json_    = default_admission_snapshots().first,
              .budget_snapshot_json_    = default_admission_snapshots().second,
              .auto_resume_             = true,
              .control_intent_          = std::nullopt,
              .control_generation_      = 0,
              .control_origin_run_id_   = std::nullopt,
              .control_requested_at_    = std::nullopt,
              .cancellation_generation_ = 0,
              .replay_count_            = 0,
              .resume_count_            = 0,
              .last_event_sequence_     = 1,
              .started_at_              = std::nullopt,
              .suspended_at_            = std::nullopt,
              .completed_at_            = std::nullopt,
              .created_at_              = {},
              .updated_at_              = {},
          },
      .history_      = {},
      .activities_   = std::move(activities),
      .interactions_ = std::move(interactions),
  };
}

auto completed_activity(std::string result_json = R"json({"echoed":true})json") -> centurion::engine::store::activity {
  return centurion::engine::store::activity{
      .id_                         = "019e0000-0000-7000-8000-000000000020",
      .run_id_                     = "019e0000-0000-7000-8000-000000000010",
      .command_key_                = "echo",
      .activity_type_              = "fake.echo",
      .effect_                     = centurion::engine::store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .status_                     = centurion::engine::store::activity_status::completed,
      .input_json_                 = R"json({"value":42})json",
      .input_sha256_               = "dc60e632a90329ccfd34fbe904d94704dbbb6669575185e26389854ff64139c3",
      .result_json_                = std::move(result_json),
      .error_json_                 = std::nullopt,
      .retry_policy_json_          = R"json({"max_attempts":1})json",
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
      .contract_id_                = std::nullopt,
  };
}

auto recorded_interaction(centurion::engine::store::interaction_status status =
                              centurion::engine::store::interaction_status::pending) -> centurion::engine::store::interaction {
  const auto answered = status == centurion::engine::store::interaction_status::answered;
  return {.id_                       = "019e0000-0000-7000-8000-000000000030",
          .run_id_                   = "019e0000-0000-7000-8000-000000000010",
          .command_key_              = "approve",
          .activity_id_              = std::nullopt,
          .requester_ref_            = std::nullopt,
          .interaction_version_      = 1,
          .type_                     = centurion::engine::store::interaction_type::approval,
          .status_                   = status,
          .prompt_                   = "Deploy now?",
          .options_json_             = std::nullopt,
          .spec_json_                = R"json({"prompt":"Deploy now?","type":"approval","version":1})json",
          .spec_sha256_              = "f3dc2137bb351c5c937dcaf43e98cec2dce6875d984fbd965a434923e22315a0",
          .response_json_            = answered ? std::optional<std::string>{R"json("approve")json"} : std::nullopt,
          .response_sha256_          = answered ? std::optional<std::string>{std::string(64, 'b')} : std::nullopt,
          .requested_event_sequence_ = 3,
          .terminal_event_sequence_  = answered ? std::optional<std::uint64_t>{4} : std::nullopt,
          .requested_at_             = {},
          .resolved_at_ =
              answered ? std::optional<centurion::engine::store::timestamp>{centurion::engine::store::timestamp{}} : std::nullopt,
          .expires_at_ = std::nullopt};
}

auto consume(centurion::engine::workflow::evaluator evaluator, centurion::engine::workflow::evaluation_context context,
             std::optional<centurion::engine::workflow::evaluation_result>& result) -> centurion::engine::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto evaluate(std::string source, centurion::engine::lua::sandbox_limits limits = {},
              centurion::engine::lua::host_api api = centurion::engine::lua::host_api::completion_v0,
              std::string input_json = "{}", std::vector<centurion::engine::store::activity> activities = {},
              std::vector<centurion::engine::store::interaction> interactions = {})
    -> centurion::engine::workflow::evaluation_result {
  auto evaluator = centurion::engine::lua::make_evaluator(api, limits);
  REQUIRE(evaluator.has_value());
  centurion::engine::async::manual_executor                     executor;
  centurion::engine::async::task_scope                          scope(executor);
  std::optional<centurion::engine::workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(
      *evaluator, context_with_source(std::move(source), std::move(input_json), std::move(activities), std::move(interactions)),
      result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

TEST_CASE("durable Lua exposes frozen run input", "[lua][host][input]") {
  auto result = evaluate("return workflow.complete(workflow.input())", {}, centurion::engine::lua::host_api::durable_v1,
                         R"json({"request":"build"})json");
  REQUIRE(result.status_ == centurion::engine::workflow::evaluation_status::completed);
  CHECK(result.result_json_ == R"json({"request":"build"})json");
  CHECK(centurion::engine::lua::engine_version(centurion::engine::lua::host_api::durable_v1) == "lua-5.5-v1");
}

TEST_CASE("interaction Lua emits a canonical frozen approval command", "[lua][host][interaction]") {
  auto result = evaluate(
      R"lua(local answer = workflow.interact("approve", [[{"version":1,"prompt":"Deploy now?","type":"approval"}]])
return workflow.complete(answer))lua",
      {}, centurion::engine::lua::host_api::durable_v2);
  REQUIRE(result.status_ == centurion::engine::workflow::evaluation_status::request_interaction);
  REQUIRE(result.interaction_.has_value());
  CHECK(result.interaction_->command_key_ == "approve");
  CHECK(result.interaction_->type_ == centurion::engine::store::interaction_type::approval);
  CHECK(result.interaction_->spec_json_ == R"json({"prompt":"Deploy now?","type":"approval","version":1})json");
  CHECK(result.interaction_->spec_sha256_ == "f3dc2137bb351c5c937dcaf43e98cec2dce6875d984fbd965a434923e22315a0");
  CHECK(result.command_order_.empty());
  CHECK(centurion::engine::lua::engine_version(centurion::engine::lua::host_api::durable_v2) == "lua-5.5-v2");
}

TEST_CASE("interaction Lua reproduces pending wait and answered replay", "[lua][host][interaction][replay]") {
  constexpr std::string_view source =
      R"lua(local answer = workflow.interact("approve", [[{"prompt":"Deploy now?","type":"approval","version":1}]])
return workflow.complete(answer))lua";
  auto pending =
      evaluate(std::string(source), {}, centurion::engine::lua::host_api::durable_v2, "{}", {}, {recorded_interaction()});
  REQUIRE(pending.status_ == centurion::engine::workflow::evaluation_status::waiting_interaction);
  REQUIRE(pending.replayed_interactions_.size() == 1U);
  REQUIRE(pending.command_order_.size() == 1U);
  CHECK(pending.command_order_.front().kind_ == centurion::engine::workflow::command_kind::interaction);

  auto answered = evaluate(std::string(source), {}, centurion::engine::lua::host_api::durable_v2, "{}", {},
                           {recorded_interaction(centurion::engine::store::interaction_status::answered)});
  REQUIRE(answered.status_ == centurion::engine::workflow::evaluation_status::completed);
  CHECK(answered.result_json_ == R"json("approve")json");
  CHECK(answered.replayed_interactions_.size() == 1U);
}

TEST_CASE("interaction Lua rejects malformed and type-incompatible envelopes", "[lua][host][interaction][validation]") {
  for (const auto specification : {
           R"json({"prompt":"","type":"question","version":1})json",
           R"json({"options":["a"],"prompt":"Pick","type":"question","version":1})json",
           R"json({"prompt":"Pick","type":"choice","version":1})json",
           R"json({"options":["a","a"],"prompt":"Pick","type":"choice","version":1})json",
           R"json({"extra":true,"prompt":"Ask","type":"question","version":1})json",
       }) {
    auto result = evaluate(std::format("return workflow.interact(\"key\", [[{}]])", specification), {},
                           centurion::engine::lua::host_api::durable_v2);
    CHECK(result.status_ == centurion::engine::workflow::evaluation_status::failed);
    CHECK_FALSE(result.interaction_.has_value());
  }
}

TEST_CASE("interaction Lua returns stable expiry and cancellation failures", "[lua][host][interaction][terminal]") {
  constexpr std::string_view source =
      R"lua(return workflow.complete(workflow.interact("approve", [[{"prompt":"Deploy now?","type":"approval","version":1}]])))lua";
  for (const auto status :
       {centurion::engine::store::interaction_status::expired, centurion::engine::store::interaction_status::cancelled}) {
    auto result =
        evaluate(std::string(source), {}, centurion::engine::lua::host_api::durable_v2, "{}", {}, {recorded_interaction(status)});
    REQUIRE(result.status_ == centurion::engine::workflow::evaluation_status::failed);
    REQUIRE(result.error_json_.has_value());
    CHECK(result.error_json_->contains(
        status == centurion::engine::store::interaction_status::expired ? "interaction_expired" : "interaction_cancelled"));
    CHECK(result.replayed_interactions_.size() == 1U);
  }
}

TEST_CASE("completion-only Lua preserves its frozen host surface", "[lua][host][version]") {
  auto result = evaluate("return workflow.complete(workflow.input())");
  CHECK(result.status_ == centurion::engine::workflow::evaluation_status::failed);
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->find("lua_runtime_error") != std::string::npos);
}

TEST_CASE("durable Lua emits a pure activity command", "[lua][host][activity]") {
  auto result = evaluate(
      R"lua(local result = workflow.activity("echo", "fake.echo", [[{"value":42}]])
return workflow.complete(result))lua",
      {}, centurion::engine::lua::host_api::durable_v1);
  REQUIRE(result.status_ == centurion::engine::workflow::evaluation_status::schedule_activity);
  REQUIRE(result.activity_.has_value());
  CHECK(result.activity_->command_key_ == "echo");
  CHECK(result.activity_->activity_type_ == "fake.echo");
  CHECK(result.activity_->effect_ == centurion::engine::store::activity_effect::pure);
  CHECK(result.activity_->input_sha256_ == "dc60e632a90329ccfd34fbe904d94704dbbb6669575185e26389854ff64139c3");
  CHECK(result.activity_->retry_policy_json_ == R"json({"max_attempts":1})json");
  CHECK(result.replayed_commands_.empty());
}

TEST_CASE("durable Lua replays a completed activity result", "[lua][host][activity][replay]") {
  auto result = evaluate(
      R"lua(local result = workflow.activity("echo", "fake.echo", [[{"value":42}]])
return workflow.complete(result))lua",
      {}, centurion::engine::lua::host_api::durable_v1, "{}", {completed_activity()});
  REQUIRE(result.status_ == centurion::engine::workflow::evaluation_status::completed);
  CHECK(result.result_json_ == R"json({"echoed":true})json");
  REQUIRE(result.replayed_commands_.size() == 1U);
  CHECK(result.replayed_commands_.front().command_key_ == "echo");
}

TEST_CASE("durable Lua converts a failed recorded activity into workflow failure", "[lua][host][activity][failure]") {
  auto activity         = completed_activity();
  activity.status_      = centurion::engine::store::activity_status::failed;
  activity.result_json_ = std::nullopt;
  activity.error_json_  = R"json({"code":"echo_failed","retryable":false})json";
  auto result           = evaluate(
      R"lua(local result = workflow.activity("echo", "fake.echo", [[{"value":42}]])
return workflow.complete(result))lua",
      {}, centurion::engine::lua::host_api::durable_v1, "{}", {std::move(activity)});
  CHECK(result.status_ == centurion::engine::workflow::evaluation_status::failed);
  CHECK(result.error_json_ == R"json({"code":"echo_failed","retryable":false})json");
  CHECK(result.replayed_commands_.size() == 1U);
}

} // namespace

TEST_CASE("sandboxed Lua completes with validated JSON", "[lua][sandbox][complete]") {
  auto result = evaluate(R"lua(return workflow.complete([[{"ok":true}]]))lua");
  REQUIRE(result.status_ == centurion::engine::workflow::evaluation_status::completed);
  CHECK(result.result_json_ == R"json({"ok":true})json");
  CHECK(centurion::engine::lua::language_version() == "5.5");
}

TEST_CASE("sandboxed Lua exposes no operating-system library", "[lua][sandbox][capability]") {
  auto result = evaluate(R"lua(return workflow.complete(os.execute("echo forbidden")))lua");
  CHECK(result.status_ == centurion::engine::workflow::evaluation_status::failed);
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->find("lua_runtime_error") != std::string::npos);
}

TEST_CASE("sandboxed Lua terminates instruction runaway", "[lua][sandbox][limit]") {
  auto result = evaluate("while true do end", centurion::engine::lua::sandbox_limits{
                                                  .memory_bytes_ = 256U * 1024U,
                                                  .instructions_ = 2000,
                                              });
  CHECK(result.status_ == centurion::engine::workflow::evaluation_status::failed);
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->find("lua_runtime_error") != std::string::npos);
}

TEST_CASE("sandboxed Lua enforces its allocator ceiling", "[lua][sandbox][memory]") {
  std::string source = "local value = {";
  for (auto index = 0; index < 50'000; ++index) {
    source += "1,";
  }
  source += R"lua(} return workflow.complete("{}"))lua";
  auto result = evaluate(std::move(source), centurion::engine::lua::sandbox_limits{
                                                .memory_bytes_ = 64U * 1024U,
                                                .instructions_ = 1'000'000,
                                            });
  CHECK(result.status_ == centurion::engine::workflow::evaluation_status::failed);
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->find("lua_memory_limit") != std::string::npos);
}

TEST_CASE("sandboxed Lua rejects invalid result JSON", "[lua][sandbox][result]") {
  auto result = evaluate(R"lua(return workflow.complete("not-json"))lua");
  CHECK(result.status_ == centurion::engine::workflow::evaluation_status::failed);
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->find("invalid_workflow_result") != std::string::npos);
}

// ------------------------------------------------------------------------------------------------
// The journaled liveness-hold pair on `lua-5.5-v4`.
//
// These cases are about the *evaluator's* half of the mechanism: what the hold pair records, what it
// refuses, what it reconstructs, and what an older frozen surface must still not see. The durable
// half -- that the decision reaches history, that a real registry ends up counting exactly one hold
// across a real replay, and that recovery re-derives it -- is in
// `tests/runtime/liveness_journal_tests.cpp`, because none of that can be established against an
// evaluation in isolation.
// ------------------------------------------------------------------------------------------------

namespace {

/** @brief A resolver that registers nothing, which is all these cases need. */
auto empty_contract_resolver() -> centurion::engine::lua::contract_resolver {
  return [](std::string_view) { return centurion::engine::lua::contract_lookup{.registered_ = false, .authorized_ = false}; };
}

/**
 * @brief Evaluate one source against the `durable_v4` surface with a supplied committed journal.
 * @param source Workflow source.
 * @param journal Liveness decisions already committed to this run's history, in order.
 * @return The evaluation result.
 */
auto evaluate_v4(std::string source, std::vector<centurion::engine::workflow::liveness_decision> journal = {})
    -> centurion::engine::workflow::evaluation_result {
  auto evaluator =
      centurion::engine::lua::make_evaluator(centurion::engine::lua::host_api::durable_v4, empty_contract_resolver());
  REQUIRE(evaluator.has_value());
  auto context              = context_with_source(std::move(source));
  context.liveness_journal_ = std::move(journal);
  centurion::engine::async::manual_executor                     executor;
  centurion::engine::async::task_scope                          scope(executor);
  std::optional<centurion::engine::workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*evaluator, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

} // namespace

TEST_CASE("lua-5.5-v4 is a distinct frozen engine version that requires a contract resolver", "[lua][host][liveness]") {
  CHECK(centurion::engine::lua::engine_version(centurion::engine::lua::host_api::durable_v4) == "lua-5.5-v4");
  CHECK(centurion::engine::lua::engine_version(centurion::engine::lua::host_api::durable_v3) == "lua-5.5-v3");

  // v4 is v3 plus the hold pair, so it inherits v3's requirement that a host implement contracts
  // before it advertises a contract-resolving surface. Asserted on the diagnostic, not merely on
  // failure, so a refusal for some unrelated reason would not pass for this one.
  auto unresolved = centurion::engine::lua::make_evaluator(centurion::engine::lua::host_api::durable_v4);
  REQUIRE_FALSE(unresolved.has_value());
  CHECK(unresolved.error() == "the lua-5.5-v4 host surface requires a contract resolver");

  auto empty = centurion::engine::lua::make_evaluator(centurion::engine::lua::host_api::durable_v4,
                                                      centurion::engine::lua::contract_resolver{});
  REQUIRE_FALSE(empty.has_value());
  CHECK(empty.error() == "the lua-5.5-v4 host surface requires a non-empty contract resolver");

  auto composed = centurion::engine::lua::make_evaluator(centurion::engine::lua::host_api::durable_v4, empty_contract_resolver());
  CHECK(composed.has_value());
}

TEST_CASE("an older frozen Lua surface does not gain the liveness hold pair", "[lua][host][liveness]") {
  // A definition committed against `lua-5.5-v3` or earlier must see exactly the
  // surface it was admitted with: the hold pair absent, and calling it an error rather than a
  // silently available capability. Checked on all three older surfaces, and on both halves of the
  // pair, because a version gate that was applied to `hold` alone would pass a test that only looked
  // at `hold`.
  for (const auto api : {centurion::engine::lua::host_api::durable_v1, centurion::engine::lua::host_api::durable_v2}) {
    for (const auto* call : {"workflow.hold", "workflow.release"}) {
      auto result = evaluate(std::format(R"lua({}("worker")
return workflow.complete("{{}}"))lua",
                                         call),
                             {}, api);
      CHECK(result.status_ == centurion::engine::workflow::evaluation_status::failed);
      CHECK(result.error_json_->contains("lua_runtime_error"));
    }
  }
  // `durable_v3` needs the resolver overload, so it is exercised separately rather than skipped --
  // it is the surface most likely to be reached for by mistake, being the one immediately below v4.
  auto v3 = centurion::engine::lua::make_evaluator(centurion::engine::lua::host_api::durable_v3, empty_contract_resolver());
  REQUIRE(v3.has_value());
  centurion::engine::async::manual_executor                     executor;
  centurion::engine::async::task_scope                          scope(executor);
  std::optional<centurion::engine::workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*v3, context_with_source(R"lua(workflow.hold("worker")
return workflow.complete("{}"))lua"),
                              result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  CHECK(result->status_ == centurion::engine::workflow::evaluation_status::failed);

  // The positive control: the identical source on v4 does *not* fail, so the three refusals above
  // are the version gate rather than a broken script.
  auto held = evaluate_v4(R"lua(workflow.hold("worker")
return workflow.complete("{}"))lua");
  CHECK(held.status_ == centurion::engine::workflow::evaluation_status::completed);
}

TEST_CASE("a new Lua liveness hold is recorded as a decision rather than resolved", "[lua][host][liveness]") {
  auto result = evaluate_v4(R"lua(workflow.hold("worker")
return workflow.complete("{}"))lua");
  REQUIRE(result.status_ == centurion::engine::workflow::evaluation_status::completed);
  CHECK(result.liveness_decisions_ ==
        std::vector<centurion::engine::workflow::liveness_decision>{{.label_ = "worker", .acquire_ = true}});
  CHECK(result.replayed_liveness_.empty());

  auto released = evaluate_v4(R"lua(workflow.hold("worker")
workflow.release("worker")
return workflow.complete("{}"))lua");
  CHECK(released.liveness_decisions_ == std::vector<centurion::engine::workflow::liveness_decision>{
                                            {.label_ = "worker", .acquire_ = true}, {.label_ = "worker", .acquire_ = false}});
}

TEST_CASE("a replayed Lua liveness hold is reconstructed and emits no new decision", "[lua][host][liveness]") {
  // The property the whole design exists for, at the layer where it is decided. The evaluator
  // re-executes the *whole* script on every evaluation, so `workflow.hold` is reached every time; what
  // must not happen is that it decides again.
  const auto source    = R"lua(workflow.hold("worker")
return workflow.complete("{}"))lua";
  const auto committed = std::vector<centurion::engine::workflow::liveness_decision>{{.label_ = "worker", .acquire_ = true}};

  // Three evaluations against the same committed journal, exactly as three suspensions would produce.
  for (int evaluation = 0; evaluation < 3; ++evaluation) {
    auto replayed = evaluate_v4(source, committed);
    INFO("evaluation " << evaluation);
    REQUIRE(replayed.status_ == centurion::engine::workflow::evaluation_status::completed);
    CHECK(replayed.replayed_liveness_ == committed);
    // The assertion that matters: *no* new decision. A host function that acquired directly would
    // produce one more acquire here on every pass, and the registry counts rather than deduplicates,
    // so the host would never retire.
    CHECK(replayed.liveness_decisions_.empty());
  }

  // The negative control for the same three evaluations. With the journal *not* carried forward --
  // which is precisely what an un-journaled host function amounts to -- every evaluation decides
  // again, and the decisions accumulate without bound. This is the failure the journal prevents, and
  // asserting it here is what stops the loop above from passing for the wrong reason.
  std::size_t unjournaled_total{};
  for (int evaluation = 0; evaluation < 3; ++evaluation) {
    unjournaled_total += evaluate_v4(source).liveness_decisions_.size();
  }
  CHECK(unjournaled_total == 3U);
}

TEST_CASE("a Lua liveness decision diverging from history is reported as reconstructed, not reconciled",
          "[lua][host][liveness]") {
  // The evaluator does not silently reconcile a divergence: it reports what the script said, and the
  // worker compares that against the committed journal and fails the run as nondeterministic. The
  // durable half of this is asserted in tests/runtime/liveness_journal_tests.cpp; here it is enough
  // that the divergence survives to the result rather than being papered over.
  auto diverged = evaluate_v4(R"lua(workflow.hold("other")
return workflow.complete("{}"))lua",
                              {{.label_ = "worker", .acquire_ = true}});
  CHECK(diverged.replayed_liveness_ ==
        std::vector<centurion::engine::workflow::liveness_decision>{{.label_ = "other", .acquire_ = true}});
  CHECK(diverged.liveness_decisions_.empty());

  // A release where history recorded an acquire diverges on kind rather than on label, and must be
  // reported just as faithfully -- a comparison on labels alone would miss it.
  auto kind = evaluate_v4(R"lua(workflow.release("worker")
return workflow.complete("{}"))lua",
                          {{.label_ = "worker", .acquire_ = true}});
  CHECK(kind.replayed_liveness_ ==
        std::vector<centurion::engine::workflow::liveness_decision>{{.label_ = "worker", .acquire_ = false}});
}

TEST_CASE("a hostile Lua liveness label is refused at acquisition with a specific diagnostic", "[lua][host][liveness]") {
  // Every one of these is refused at acquisition, not truncated, not escaped later.
  // The label reaches the registry name, the durable journal, the status report and any log line, so
  // bounding it here is what lets all four treat it as already safe.
  struct hostile {
    std::string_view name_;
    std::string      label_;
  };
  const auto cases = std::vector<hostile>{
      {"double quote", R"(wor"ker)"},
      {"backslash", R"(wor\ker)"},
      {"newline", "wor\nker"},
      {"carriage return", "wor\rker"},
      {"tab", "wor\tker"},
      {"nul byte", std::string("wor\0ker", 7)},
      {"space", "wor ker"},
      {"key separator", "run/worker"},
      {"composed-key marker", "@worker"},
      {"non-ASCII", "wörker"},
      {"json brace", "{\"label\":\"x\"}"},
      {"over-long", std::string(65, 'a')},
      {"empty", ""},
  };
  for (const auto& hostile_case : cases) {
    INFO(hostile_case.name_);
    // Written as a Lua long-bracket literal so the *source* carries the bytes verbatim rather than
    // relying on Lua escaping to reproduce them.
    auto result = evaluate_v4(std::format(R"lua(workflow.hold([==[{}]==])
return workflow.complete("{{}}"))lua",
                                          hostile_case.label_));
    REQUIRE(result.status_ == centurion::engine::workflow::evaluation_status::failed);
    CHECK(result.error_json_->contains("lua_runtime_error"));
    // Nothing was recorded. A label refused at acquisition that still reached the journal would be
    // the injection this refusal exists to stop, one layer further in.
    CHECK(result.liveness_decisions_.empty());
    CHECK(result.replayed_liveness_.empty());
  }

  // Exactly at the bound is accepted, one byte over is not, so the refusal is a bound rather than a
  // blanket rejection of long labels.
  const auto at_bound = std::string(64, 'a');
  auto       accepted = evaluate_v4(std::format(R"lua(workflow.hold("{}")
return workflow.complete("{{}}"))lua",
                                                at_bound));
  REQUIRE(accepted.status_ == centurion::engine::workflow::evaluation_status::completed);
  CHECK(accepted.liveness_decisions_ ==
        std::vector<centurion::engine::workflow::liveness_decision>{{.label_ = at_bound, .acquire_ = true}});

  // Every byte the charset permits round-trips whole, so the bound is the only thing narrowing what
  // a caller may name.
  auto permitted = evaluate_v4(R"lua(workflow.hold("acme.worker:1_a-B9")
return workflow.complete("{}"))lua");
  REQUIRE(permitted.status_ == centurion::engine::workflow::evaluation_status::completed);
  CHECK(permitted.liveness_decisions_.front().label_ == "acme.worker:1_a-B9");
}

TEST_CASE("the Lua liveness label charset is exactly what the journal and the registry key accept", "[lua][host][liveness]") {
  // `centurion.engine.workflow` and `centurion.daemon` each spell this charset, and `engine.cpp`
  // static_asserts that the two agree. This checks the third party to that agreement -- the Lua
  // binding -- against the predicate it must match, over all 256 byte values rather than over a
  // handful of interesting ones. A byte the binding accepted and the journal refused would be a hold
  // taken and then lost at the durable boundary.
  for (int byte = 0; byte < 256; ++byte) {
    const auto value = static_cast<char>(static_cast<unsigned char>(byte));
    const auto label = std::string(1, value);
    INFO("byte 0x" << std::format("{:02x}", byte));
    auto       result   = evaluate_v4(std::format(R"lua(workflow.hold([==[{}]==])
return workflow.complete("{{}}"))lua",
                                                  label));
    const auto accepted = result.status_ == centurion::engine::workflow::evaluation_status::completed;
    CHECK(accepted == centurion::engine::workflow::is_permitted_liveness_byte(value));
  }
}

TEST_CASE("a Lua activity that runs out of memory anywhere ends with an outcome", "[lua][activity]") {
  namespace lua     = centurion::engine::lua;
  auto const bridge = lua::activity_bridge{};
  auto const input  = std::format(R"({{"text":"{}"}})", std::string(64U * 1024U, 'x'));
  for (std::string_view const source : {
           "return 1",
           "error({ code = 'mine', message = 'm', retryable = true })",
           "error(setmetatable({}, { __index = function() error('x') end }))",
           "local keep = {} while true do keep[#keep + 1] = { code = 'mine' } end",
           "local keep = {} local ok = pcall(function() while true do keep[#keep + 1] = string.rep('x', 64) .. #keep end end) "
           "error({ code = 'mine' })",
       }) {
    auto const code = centurion::engine::store::lua_activity_code{
        .surface_ = "lua-5.5-activity-v1", .source_ = std::string{source}, .modules_ = {}};
    for (std::size_t limit = 24U * 1024U; limit <= 512U * 1024U; limit += 997U) {
      auto const outcome = lua::run_activity(code, input, bridge, lua::activity_limits{.memory_bytes_ = limit}, {});
      REQUIRE((outcome.ending_ != lua::activity_ending::unclear));
    }
  }
}
