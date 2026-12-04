// The `lua-5.5-v6` surface (ADR-0015): `workflow.children`, `workflow.child`, `workflow.child_result` and
// `workflow.start`. A group or a detached start is one durable command: a new one stops the evaluation, and a
// recorded one is replayed from what the context carries.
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

auto evaluate(std::string source, std::vector<workflow::recorded_child_group> groups = {},
              std::vector<workflow::recorded_detached_start> starts = {}, lua::host_api api = lua::host_api::durable_v6)
    -> workflow::evaluation_result {
  auto evaluator = lua::make_evaluator(api, resolver());
  REQUIRE(evaluator.has_value());
  workflow::evaluation_context context{};
  context.definition_.source_ = std::move(source);
  context.run_.input_json_    = "{}";
  context.child_groups_       = std::move(groups);
  context.detached_starts_    = std::move(starts);
  centurion::engine::async::manual_executor  executor;
  centurion::engine::async::task_scope       scope(executor);
  std::optional<workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*evaluator, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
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

constexpr std::string_view fan_out = R"lua(
local outcome = workflow.children("ingest", {
  workflow = "media.gallery_ingestion",
  items = { { key = "g-01", input = '{"gallery":1}' },
            { key = "g-02", input = '{"gallery":2}' },
            { key = "g-03", input = '{"gallery":3}', workflow = "media.special@2" } },
  on_failure = "collect_all",
})
local status, body = workflow.child_result("ingest", "g-01")
local late = workflow.child_result("ingest", "g-03")
return workflow.complete(json.encode({
  total = outcome.total, succeeded = outcome.succeeded, failed = outcome.failed, cancelled = outcome.cancelled,
  skipped = outcome.skipped, first_failure = outcome.failures[1].key, failure_error = outcome.failures[1].error,
  truncated = outcome.failures_truncated, g01 = status, g01_body = body, g03 = late,
}))
)lua";

auto requested_items() -> std::vector<store::child_item_request> {
  return {
      {.item_key_      = "g-01",
       .workflow_ref_  = "media.gallery_ingestion",
       .definition_id_ = std::nullopt,
       .input_json_    = R"({"gallery":1})",
       .refusal_json_  = std::nullopt},
      {.item_key_      = "g-02",
       .workflow_ref_  = "media.gallery_ingestion",
       .definition_id_ = std::nullopt,
       .input_json_    = R"({"gallery":2})",
       .refusal_json_  = std::nullopt},
      {.item_key_      = "g-03",
       .workflow_ref_  = "media.special@2",
       .definition_id_ = std::nullopt,
       .input_json_    = R"({"gallery":3})",
       .refusal_json_  = std::nullopt},
  };
}

auto resolved_group(std::string command_key, store::child_failure_mode mode, std::uint32_t concurrency, std::string digest,
                    std::uint32_t items, std::vector<store::settled_child> settled,
                    std::optional<std::string> triggered_by = std::nullopt) -> workflow::recorded_child_group {
  return workflow::recorded_child_group{
      .group_   = store::child_group{.parent_run_id_   = "parent",
                                     .command_key_     = std::move(command_key),
                                     .on_failure_      = mode,
                                     .concurrency_     = concurrency,
                                     .item_count_      = items,
                                     .group_digest_    = std::move(digest),
                                     .open_            = false,
                                     .settled_through_ = settled.size(),
                                     .triggered_by_    = std::move(triggered_by),
                                     .created_at_      = {},
                                     .resolved_at_     = store::timestamp{}},
      .settled_ = std::move(settled),
  };
}

} // namespace

TEST_CASE("lua-5.5-v6 is a distinct engine version, and v5 doesn't gain its functions (ADR-0015)", "[lua][v6][version]") {
  CHECK(lua::engine_version(lua::host_api::durable_v6) == "lua-5.5-v6");
  CHECK_FALSE(lua::make_evaluator(lua::host_api::durable_v6).has_value());
  auto on_v5 = evaluate(R"lua(return workflow.complete(json.encode({
    children = workflow.children == nil, child = workflow.child == nil,
    child_result = workflow.child_result == nil, start = workflow.start == nil })))lua",
                        {}, {}, lua::host_api::durable_v5);
  CHECK(completed_with(on_v5) == R"({"child":true,"child_result":true,"children":true,"start":true})");
}

TEST_CASE("a new group stops the evaluation with the items in order and the store's digest (ADR-0015)", "[lua][v6][children]") {
  auto result = evaluate(std::string(fan_out));
  REQUIRE(result.status_ == workflow::evaluation_status::start_children);
  REQUIRE(result.children_.has_value());
  CHECK(result.children_->command_key_ == "ingest");
  CHECK(result.children_->on_failure_ == store::child_failure_mode::collect_all);
  CHECK(result.children_->concurrency_ == 8U);
  REQUIRE(result.children_->items_.size() == 3U);
  CHECK(result.children_->items_[2].item_key_ == "g-03");
  CHECK(result.children_->items_[2].workflow_ref_ == "media.special@2");
  auto const items = requested_items();
  CHECK(result.children_->group_digest_ == store::child_group_digest(items));
  CHECK(result.replayed_children_.empty());
}

TEST_CASE("a resolved group replays its outcome and child_result from what settled through it (ADR-0015)",
          "[lua][v6][children]") {
  auto const items  = requested_items();
  auto const digest = store::child_group_digest(items);
  // g-03 settled after the group resolved, so it is absent here, as the store leaves it out.
  auto result = evaluate(std::string(fan_out), {resolved_group("ingest", store::child_failure_mode::collect_all, 8, digest, 3,
                                                               {{.item_key_        = "g-01",
                                                                 .ordinal_         = 0,
                                                                 .settle_ordinal_  = 2,
                                                                 .terminal_status_ = "completed",
                                                                 .child_run_id_    = "c1",
                                                                 .body_json_       = R"({"ok":1})"},
                                                                {.item_key_        = "g-02",
                                                                 .ordinal_         = 1,
                                                                 .settle_ordinal_  = 1,
                                                                 .terminal_status_ = "failed",
                                                                 .child_run_id_    = "c2",
                                                                 .body_json_       = R"({"code":"boom"})"}})});
  CHECK(completed_with(result) == R"({"cancelled":0,"failed":1,"failure_error":"{\"code\":\"boom\"}","first_failure":"g-02",)"
                                  R"("g01":"completed","g01_body":"{\"ok\":1}","g03":"unsettled","skipped":1,"succeeded":1,)"
                                  R"("total":3,"truncated":false})");
  REQUIRE(result.replayed_children_.size() == 1U);
  CHECK(result.replayed_children_[0].group_digest_ == digest);
  CHECK(result.replayed_children_[0].items_.empty());
}

TEST_CASE("a group recorded but still open is history the run can't have resumed from (ADR-0015)", "[lua][v6][children]") {
  auto group =
      resolved_group("ingest", store::child_failure_mode::collect_all, 8, store::child_group_digest(requested_items()), 3, {});
  group.group_.open_ = true;
  auto result        = evaluate(std::string(fan_out), {group});
  CHECK(failed_with(result, "invalid_child_history"));
  CHECK(result.replayed_children_.size() == 1U);
}

TEST_CASE("workflow.children refuses a malformed spec as a script error (ADR-0015)", "[lua][v6][children]") {
  auto const refuses = [](std::string_view spec) {
    auto result = evaluate(std::format(R"lua(workflow.children("k", {{ {} }}) return workflow.complete("{{}}"))lua", spec));
    INFO(spec << " -> " << result.error_json_.value_or("(completed)"));
    return failed_with(result, "lua_runtime_error");
  };
  CHECK(refuses(R"(workflow = "w", items = { { key = "a", input = "{}" } })"));                             // no on_failure
  CHECK(refuses(R"(workflow = "w", on_failure = "collect_all", items = {})"));                              // no items
  CHECK(refuses(R"(on_failure = "collect_all", items = { { key = "a", input = "{}" } })"));                 // no workflow
  CHECK(refuses(R"(workflow = "w", on_failure = "fail_fast", items = { { key = "a b", input = "{}" } })")); // bad key
  CHECK(refuses(R"(workflow = "w", on_failure = "fail_fast", items = { { key = "a", input = "{" } })"));    // bad input
  CHECK(refuses(R"(workflow = "w", on_failure = "fail_fast", concurrency = 0, items = { { key = "a", input = "{}" } })"));
  CHECK(refuses(R"(workflow = "w", on_failure = "fail_fast",
                   items = { { key = "a", input = "{}" }, { key = "a", input = "{}" } })")); // duplicate key
}

TEST_CASE("workflow.child returns a completed child's result and fails the parent otherwise (ADR-0015)", "[lua][v6][child]") {
  constexpr std::string_view source = R"lua(return workflow.complete(workflow.child("scan", "media.source_scan", '{"s":1}')))lua";
  auto                       first  = evaluate(std::string(source));
  REQUIRE(first.status_ == workflow::evaluation_status::start_children);
  CHECK(first.children_->on_failure_ == store::child_failure_mode::fail_fast);
  CHECK(first.children_->concurrency_ == 1U);
  REQUIRE(first.children_->items_.size() == 1U);
  auto const digest = first.children_->group_digest_;

  auto completed = evaluate(std::string(source), {resolved_group("scan", store::child_failure_mode::fail_fast, 1, digest, 1,
                                                                 {{.item_key_        = "child",
                                                                   .ordinal_         = 0,
                                                                   .settle_ordinal_  = 1,
                                                                   .terminal_status_ = "completed",
                                                                   .child_run_id_    = "c1",
                                                                   .body_json_       = R"({"found":3})"}})});
  CHECK(completed_with(completed) == R"({"found":3})");

  auto failed = evaluate(std::string(source), {resolved_group("scan", store::child_failure_mode::fail_fast, 1, digest, 1,
                                                              {{.item_key_        = "child",
                                                                .ordinal_         = 0,
                                                                .settle_ordinal_  = 1,
                                                                .terminal_status_ = "failed",
                                                                .child_run_id_    = "c1",
                                                                .body_json_       = R"({"code":"boom"})"}},
                                                              "child")});
  REQUIRE(failed_with(failed, "child_failed"));
  CHECK(failed.error_json_->contains(R"("child":{"run_id":"c1","status":"failed","error":{"code":"boom"}})"));
  CHECK(failed.replayed_children_.size() == 1U);
}

TEST_CASE("workflow.start stops for a new start and replays the recorded run id or refusal (ADR-0015)", "[lua][v6][start]") {
  constexpr std::string_view source = R"lua(
local id, refusal = workflow.start("warm", "media.thumbnail_warmup", '{"g":1}')
return workflow.complete(json.encode({ id = id or "none", refusal = refusal or "none" })))lua";
  auto                       first  = evaluate(std::string(source));
  REQUIRE(first.status_ == workflow::evaluation_status::start_detached);
  REQUIRE(first.detached_start_.has_value());
  CHECK(first.detached_start_->command_key_ == "warm");
  CHECK(first.detached_start_->input_json_ == R"({"g":1})");
  CHECK(first.detached_start_->input_sha256_.size() == 64U);

  auto started = evaluate(std::string(source), {},
                          {{.command_key_  = "warm",
                            .workflow_ref_ = "media.thumbnail_warmup",
                            .input_sha256_ = first.detached_start_->input_sha256_,
                            .run_id_       = "r-1",
                            .refusal_json_ = std::nullopt}});
  CHECK(completed_with(started) == R"({"id":"r-1","refusal":"none"})");
  REQUIRE(started.replayed_starts_.size() == 1U);
  CHECK(started.replayed_starts_[0].input_sha256_ == first.detached_start_->input_sha256_);

  auto refused = evaluate(std::string(source), {},
                          {{.command_key_  = "warm",
                            .workflow_ref_ = "media.thumbnail_warmup",
                            .input_sha256_ = first.detached_start_->input_sha256_,
                            .run_id_       = std::nullopt,
                            .refusal_json_ = R"({"code":"not_found"})"}});
  CHECK(completed_with(refused) == R"({"id":"none","refusal":"{\"code\":\"not_found\"}"})");
}

TEST_CASE("a command key names one command across activities, groups and starts (ADR-0015)", "[lua][v6][keys]") {
  auto result = evaluate(R"lua(
workflow.start("same", "w", "{}")
return workflow.complete("{}"))lua",
                         {},
                         {{.command_key_  = "same",
                           .workflow_ref_ = "w",
                           .input_sha256_ = std::string(64, 'a'),
                           .run_id_       = "r",
                           .refusal_json_ = std::nullopt}});
  REQUIRE(result.status_ == workflow::evaluation_status::completed);
  auto twice = evaluate(R"lua(
workflow.start("same", "w", "{}")
workflow.child("same", "w", "{}")
return workflow.complete("{}"))lua",
                        {},
                        {{.command_key_  = "same",
                          .workflow_ref_ = "w",
                          .input_sha256_ = std::string(64, 'a'),
                          .run_id_       = "r",
                          .refusal_json_ = std::nullopt}});
  CHECK(failed_with(twice, "invalid_command_history"));
}
