// The worker's child-workflow dispositions: a `lua-5.5-v6` evaluation that issues a group records it and
// waits, the resolved group replays as the same command, and a detached start commits its run and wakes the parent.
// Starting, settling and resolving children here stands in for the scheduler pass that does it in a runtime.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.async;
import centurion.engine.lua;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

#include "../store/store_testing.hpp"

#include "workflow_testing.hpp"

using namespace centurion::engine::workflow::testing;

namespace {

namespace st = centurion::engine::store;
namespace wf = centurion::engine::workflow;

constexpr std::string_view definition_id = "019d0000-0000-7000-8000-000000000001";

// Resolves `child.wf` to the seeded definition and refuses anything else.
auto resolver() -> wf::child_resolver {
  return [](st::workflow_run const&, std::string_view ref, std::string_view, std::optional<std::vector<std::string>> const&) {
    if (ref == "child.wf")
      return wf::child_resolution{.definition_id_ = std::string(definition_id), .refusal_json_ = std::nullopt};
    return wf::child_resolution{.definition_id_ = std::nullopt,
                                .refusal_json_  = std::format(R"({{"code":"not_found","message":"no {}"}})", ref)};
  };
}

struct harness {
  workflow_workspace                 workspace_;
  st::database                       database_ = open_database(workspace_.database_path());
  st::workflow_repository            workflows_{database_};
  st::activity_repository            activities_{database_};
  st::interaction_repository         interactions_{database_};
  wf::evaluator_registry             registry_;
  identifier_sequence                identifiers_;
  std::optional<wf::workflow_worker> worker_;
  std::string                        run_id_;

  explicit harness(std::string source, bool with_resolver = true) {
    run_id_        = seed_runnable(workflows_, "lua-5.5-v6", std::move(source));
    auto evaluator = centurion::engine::lua::make_evaluator(
        centurion::engine::lua::host_api::durable_v6, [](std::string_view) { return centurion::engine::lua::contract_lookup{}; });
    REQUIRE(evaluator.has_value());
    REQUIRE(registry_.register_evaluator({.engine_version_ = "lua-5.5-v6", .handler_ = std::move(*evaluator)}).has_value());
    auto created = wf::workflow_worker::create(
        workflows_, activities_, registry_, [] { return workflow_time(10); }, [this] { return identifiers_(); }, &interactions_,
        wf::workflow_worker_options{.child_resolver_ = with_resolver ? resolver() : wf::child_resolver{}});
    REQUIRE(created.has_value());
    worker_.emplace(std::move(*created));
  }

  auto pass() -> void {
    centurion::engine::async::manual_executor executor;
    centurion::engine::async::task_scope      scope(executor);
    REQUIRE(worker_->dispatch_one(scope).value());
    auto joined = scope.join();
    CHECK(joined.failures_.empty());
  }

  auto read(std::string const& id) -> st::workflow_run {
    auto found = workflows_.run(id);
    REQUIRE(found.has_value());
    REQUIRE(found->has_value());
    return **found;
  }

  auto move(std::string const& id, st::run_status target, std::optional<std::string> result = std::nullopt,
            std::optional<std::string> failure = std::nullopt) -> void {
    auto current = read(id);
    auto moved   = workflows_.transition_run(st::run_transition{
        .run_id_             = id,
        .expected_status_    = current.status_,
        .expected_sequence_  = current.last_event_sequence_,
        .target_status_      = target,
        .result_json_        = std::move(result),
        .error_json_         = std::move(failure),
        .event_id_           = identifiers_(),
        .event_type_         = "workflow.status_changed",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = id,
        .payload_json_       = "{}",
        .created_at_         = workflow_time(11),
    });
    INFO((moved.has_value() ? std::string_view{} : moved.error().message()));
    REQUIRE(moved.has_value());
  }

  // Ends a started child as a runtime would: admitted, evaluated, then terminal.
  auto finish(std::string const& child, st::run_status end, std::string body) -> void {
    move(child, st::run_status::runnable);
    move(child, st::run_status::running);
    if (end == st::run_status::completed)
      move(child, end, std::move(body));
    else
      move(child, end, std::nullopt, std::move(body));
  }

  auto start(std::string const& key) -> st::child_item {
    auto started = workflows_.start_next_child(run_id_, key, identifiers_(), identifiers_(), workflow_time(12));
    REQUIRE(started.has_value());
    REQUIRE(started->has_value());
    return **started;
  }

  auto resolve(std::string const& key) -> void {
    auto resolved = workflows_.resolve_child_group(run_id_, key, identifiers_(), workflow_time(13));
    REQUIRE(resolved.has_value());
    REQUIRE(resolved->has_value());
  }

  auto replay(std::optional<std::string> source = std::nullopt) -> wf::replay_report {
    centurion::engine::async::manual_executor                  executor;
    centurion::engine::async::task_scope                       scope(executor);
    std::optional<std::expected<wf::replay_report, wf::error>> report;
    auto                                                       run = [&]() -> centurion::engine::async::task<void> {
      report = co_await wf::replay(workflows_, activities_, &interactions_, registry_, run_id_, std::move(source));
    };
    REQUIRE(scope.spawn(run()));
    CHECK(scope.join().failures_.empty());
    REQUIRE(report.has_value());
    REQUIRE(report->has_value());
    return **report;
  }
};

constexpr std::string_view fan_out = R"lua(
local outcome = workflow.children("ingest", {
  workflow = "child.wf",
  items = { { key = "a", input = '{"n":1}' }, { key = "b", input = '{"n":2}' }, { key = "c", input = '{"n":3}', workflow = "gone" } },
  concurrency = 2,
  on_failure = "collect_all",
})
local status, body = workflow.child_result("ingest", "a")
return workflow.complete(json.encode({ succeeded = outcome.succeeded, failed = outcome.failed, a = status, body = body,
  first = outcome.failures[1].key, second = outcome.failures[2].key, reason = outcome.failures[2].status }))
)lua";

} // namespace

TEST_CASE("a fan-out is recorded, waited on, and replayed as one command once it resolves", "[workflow][worker][children]") {
  harness at{std::string(fan_out)};
  at.pass();
  auto waiting = at.read(at.run_id_);
  CHECK(waiting.status_ == st::run_status::waiting_children);

  auto items = at.workflows_.child_items(at.run_id_, "ingest");
  REQUIRE(items.has_value());
  REQUIRE(items->size() == 3U);
  CHECK((*items)[0].definition_id_ == std::optional<std::string>{std::string(definition_id)});
  CHECK((*items)[2].status_ == st::child_item_status::settled);
  CHECK((*items)[2].terminal_status_ == std::optional<std::string>{"refused"});
  CHECK((*items)[2].refusal_json_->contains("not_found"));

  auto a = at.start("ingest");
  auto b = at.start("ingest");
  at.finish(*b.child_run_id_, st::run_status::failed, R"({"code":"boom"})");
  at.finish(*a.child_run_id_, st::run_status::completed, R"({"ingested":1})");
  at.resolve("ingest");

  at.pass();
  auto done = at.read(at.run_id_);
  REQUIRE(done.status_ == st::run_status::completed);
  CHECK(done.result_json_ ==
        std::optional<std::string>{R"({"a":"completed","body":"{\"ingested\":1}","failed":2,"first":"b","reason":"refused",)"
                                   R"("second":"c","succeeded":1})"});

  auto consistent = at.replay();
  CHECK(consistent.verdict_ == wf::replay_verdict::consistent);
  CHECK(consistent.commands_ == 1U);

  // A different item set is a different command: the recorded group's digest no longer matches.
  auto edited = std::string(fan_out);
  edited.replace(edited.find(R"('{"n":2}')"), 9, R"('{"n":9}')");
  CHECK(at.replay(edited).verdict_ == wf::replay_verdict::diverged);
}

TEST_CASE("a detached start commits a new root and evaluates the parent again", "[workflow][worker][detached]") {
  harness at{R"lua(
local id, refusal = workflow.start("warm", "child.wf", '{"g":1}')
local _, gone = workflow.start("cold", "gone", '{"g":2}')
return workflow.complete(json.encode({ id = id, gone = gone })))lua"};
  link_control_console(at.workspace_.database_path(), at.run_id_);

  at.pass();
  auto after_first = at.read(at.run_id_);
  CHECK(after_first.status_ == st::run_status::runnable);
  auto history = at.workflows_.events(at.run_id_);
  REQUIRE(history.has_value());
  CHECK(history->back().event_type_ == "child.started");
  CHECK(history->back().command_key_ == std::optional<std::string>{"warm"});

  at.pass(); // the refused start
  CHECK(at.read(at.run_id_).status_ == st::run_status::runnable);
  at.pass();
  auto done = at.read(at.run_id_);
  REQUIRE(done.status_ == st::run_status::completed);
  REQUIRE(done.result_json_.has_value());
  CHECK(done.result_json_->contains(R"("gone":"{\"code\":\"not_found\",\"message\":\"no gone\"}")"));

  auto recorded = at.workflows_.events(at.run_id_);
  REQUIRE(recorded.has_value());
  auto const started = std::ranges::find(*recorded, std::string_view{"child.started"}, &st::workflow_event::event_type_);
  REQUIRE(started != recorded->end());
  auto const id_at = started->payload_json_.find(R"("run_id":")") + 10;
  auto const child = started->payload_json_.substr(id_at, 36);
  auto       run   = at.read(child);
  CHECK_FALSE(run.parent_run_id_.has_value());
  CHECK(run.root_run_id_ == child);
  CHECK(run.status_ == st::run_status::pending);
  CHECK(done.result_json_->contains(child));

  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(at.workspace_.database_path().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(raw,
                             "select r.started_by_run_id, r.started_by_command_key, o.principal from workflow_runs r "
                             "join run_owners o on o.run_id = r.id where r.id = ?1",
                             -1, &query, nullptr) == SQLITE_OK);
  sqlite3_bind_text(query, 1, child.c_str(), -1, SQLITE_TRANSIENT);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(std::string(reinterpret_cast<char const*>(sqlite3_column_text(query, 0))) == at.run_id_);
  CHECK(std::string(reinterpret_cast<char const*>(sqlite3_column_text(query, 1))) == "warm");
  CHECK(std::string(reinterpret_cast<char const*>(sqlite3_column_text(query, 2))) == "principal:test");
  sqlite3_finalize(query);
  sqlite3_close(raw);

  CHECK(at.replay().verdict_ == wf::replay_verdict::consistent);
}

TEST_CASE("without a resolver, a child is refused and workflow.child fails its parent", "[workflow][worker][children]") {
  harness at{R"lua(return workflow.complete(workflow.child("scan", "child.wf", '{"s":1}')))lua", false};
  at.pass();
  REQUIRE(at.read(at.run_id_).status_ == st::run_status::waiting_children);
  at.resolve("scan");
  at.pass();
  auto failed = at.read(at.run_id_);
  REQUIRE(failed.status_ == st::run_status::failed);
  REQUIRE(failed.error_json_.has_value());
  CHECK(failed.error_json_->contains(R"("code":"child_failed")"));
  CHECK(failed.error_json_->contains(R"("status":"refused")"));
  CHECK(failed.error_json_->contains("not_configured"));
}

TEST_CASE("a script that finishes while owned children are live closes, and ends once they do",
          "[workflow][worker][children][closing]") {
  harness at{R"lua(
local outcome = workflow.children("pair", { workflow = "child.wf", concurrency = 2, on_failure = "fail_fast",
  items = { { key = "a", input = "{}" }, { key = "b", input = "{}" } } })
return workflow.complete(json.encode({ failed = outcome.failed })))lua"};
  link_control_console(at.workspace_.database_path(), at.run_id_);
  at.pass();
  auto a = at.start("pair");
  auto b = at.start("pair");
  at.finish(*a.child_run_id_, st::run_status::failed, R"({"code":"boom"})");
  at.resolve("pair");

  // b is still live: the outcome is held, and b is the engine's to cancel.
  at.pass();
  auto closing = at.read(at.run_id_);
  REQUIRE(closing.status_ == st::run_status::waiting_children);
  auto history = at.workflows_.events(at.run_id_);
  REQUIRE(history.has_value());
  CHECK(history->back().event_type_ == "workflow.closing");
  CHECK(history->back().payload_json_.contains(R"("outcome":"completed")"));
  auto closing_runs = at.workflows_.closing_runs();
  REQUIRE(closing_runs.has_value());
  CHECK(*closing_runs == std::vector<std::string>{at.run_id_});
  auto doomed = at.workflows_.children_to_cancel();
  REQUIRE(doomed.has_value());
  REQUIRE(doomed->size() == 1U);
  CHECK(doomed->front().run_id_ == *b.child_run_id_);
  CHECK(doomed->front().principal_ == std::optional<std::string>{"principal:test"});

  auto early = at.workflows_.finish_closing(at.run_id_, at.identifiers_(), workflow_time(14));
  REQUIRE(early.has_value());
  CHECK_FALSE(early->has_value());

  at.finish(*b.child_run_id_, st::run_status::failed, R"({"code":"late"})");
  auto finished = at.workflows_.finish_closing(at.run_id_, at.identifiers_(), workflow_time(15));
  INFO((finished.has_value() ? std::string_view{} : finished.error().message()));
  REQUIRE(finished.has_value());
  REQUIRE(finished->has_value());
  CHECK((**finished).status_ == st::run_status::completed);
  CHECK((**finished).result_json_ == std::optional<std::string>{R"({"failed":1})"});
  auto none = at.workflows_.children_to_cancel();
  REQUIRE(none.has_value());
  CHECK(none->empty());
}

TEST_CASE("a run that closes over a live child is held to its output contract too",
          "[workflow][worker][children][closing][contract]") {
  harness at{R"lua(
local outcome = workflow.children("pair", { workflow = "child.wf", concurrency = 2, on_failure = "fail_fast",
  items = { { key = "a", input = "{}" }, { key = "b", input = "{}" } } })
return workflow.complete(json.encode({ failed = outcome.failed })))lua"};
  execute_sql(at.workspace_.database_path(), std::format(R"sql(
insert into workflow_bundles (id, bundle_name, bundle_version, qualified_name, definition_id, input_contract_json,
  input_contract_sha256, authorized_principals_json, installed_at)
select '019d0000-0000-7000-8000-000000000090', 'held', 1, 'held@1', definition_id, '{{}}', '{}', '[]', 1
  from workflow_runs where id = '{}';
insert into workflow_bundle_manifests (bundle_id, manifest_json)
values ('019d0000-0000-7000-8000-000000000090', '{{"output_contract":{{"required":{{"failed":"string"}}}}}}');
)sql",
                                                         std::string(64, '0'), at.run_id_));
  at.pass();
  auto a = at.start("pair");
  auto b = at.start("pair");
  at.finish(*a.child_run_id_, st::run_status::failed, R"({"code":"boom"})");
  at.resolve("pair");
  at.pass();
  auto history = at.workflows_.events(at.run_id_);
  REQUIRE(history.has_value());
  CHECK(history->back().event_type_ == "workflow.closing");
  CHECK(history->back().payload_json_.contains(R"("outcome":"failed")"));
  at.finish(*b.child_run_id_, st::run_status::failed, R"({"code":"late"})");
  auto finished = at.workflows_.finish_closing(at.run_id_, at.identifiers_(), workflow_time(15));
  REQUIRE((finished.has_value() && finished->has_value()));
  CHECK((**finished).status_ == st::run_status::failed);
  CHECK_FALSE((**finished).result_json_.has_value());
  CHECK((**finished).error_json_.value_or("").contains("result field failed must be a string"));
}
