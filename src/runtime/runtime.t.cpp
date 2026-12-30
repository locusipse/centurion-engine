// Verifies the runtime composition: bundle manifests and installation, input-contract admission,
// script runs, startup recovery, running to settlement and read-only replay.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <sqlite3.h>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.log;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.telemetry;
import centurion.engine.workflow;
import std;

#include "manifest_testing.hpp"

namespace {

namespace rt = centurion::engine::runtime;
namespace st = centurion::engine::store;

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-runtime-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }
  ~workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  workspace(workspace const&)                    = delete;
  auto operator=(workspace const&) -> workspace& = delete;

  [[nodiscard]] auto path() const -> std::filesystem::path const& {
    return _path;
  }
  [[nodiscard]] auto options() const -> rt::runtime_options {
    return rt::runtime_options{.database_ = st::options{.path_ = _path / "engine.db"}};
  }
  auto write(std::filesystem::path const& relative, std::string_view text) const -> void {
    std::filesystem::create_directories((_path / relative).parent_path());
    std::ofstream(_path / relative, std::ios::binary) << text;
  }
};

auto const echo_manifest = centurion::engine::testing::manifest_text(
    {.name_ = "echo", .engine_version_ = "lua-5.5-v2", .required_ = R"({"who":"string"})", .additional_ = false});
constexpr std::string_view echo_source = "return workflow.complete(workflow.input())\n";

auto open(workspace const& space) -> rt::runtime {
  auto opened = rt::runtime::open(space.options());
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto install_echo(workspace const& space, rt::runtime& host) -> void {
  space.write("bundles/echo/bundle.json", echo_manifest);
  space.write("bundles/echo/main.lua", echo_source);
  auto installed =
      rt::install_bundles(host.bundles(), space.path() / "bundles", [&host] { return host.new_identifier(); }, rt::utc_now());
  REQUIRE(installed.has_value());
  REQUIRE(installed->size() == 1);
}

// The threads the runtime's connection ran statements on, recorded while armed.
struct statement_threads {
  std::mutex                   mutex_;
  std::vector<std::thread::id> seen_;
  std::atomic<bool>            armed_{false};

  static auto record(unsigned /*event*/, void* self, void* /*statement*/, void* /*sql*/) -> int {
    auto& threads = *static_cast<statement_threads*>(self);
    if (threads.armed_) {
      std::scoped_lock lock(threads.mutex_);
      threads.seen_.push_back(std::this_thread::get_id());
    }
    return 0;
  }
};

} // namespace

TEST_CASE("bundle manifests are a closed schema", "[runtime][bundle]") {
  auto parsed = rt::parse_bundle_manifest(echo_manifest);
  REQUIRE(parsed.has_value());
  CHECK(parsed->name_ == "echo");
  CHECK(parsed->version_ == 1);
  CHECK(parsed->authorized_principals_ == std::vector<std::string>{"local"});
  CHECK(parsed->input_contract_json_.find(' ') == std::string::npos);

  auto text = std::string{echo_manifest};
  text.replace(text.find("authorized_principals"), 21, "authorised_principals");
  auto misspelled = rt::parse_bundle_manifest(text);
  REQUIRE_FALSE(misspelled.has_value());
  CHECK(misspelled.error().code() == rt::error_code::invalid);
  CHECK(misspelled.error().message().find("authorised_principals") != std::string_view::npos);

  auto missing = rt::parse_bundle_manifest(R"({"schema_version":2,"name":"a"})");
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().message().find("version, entry") != std::string_view::npos);

  CHECK_FALSE(rt::parse_bundle_manifest(R"({"schema_version":3})").has_value());
  CHECK_FALSE(rt::parse_bundle_manifest("[]").has_value());
}

TEST_CASE("a bundle's entry must stay inside its directory", "[runtime][bundle]") {
  workspace space;
  auto      manifest = std::string{echo_manifest};
  manifest.replace(manifest.find("main.lua"), 8, "../outside.lua");
  space.write("bundles/escape/bundle.json", manifest);
  space.write("bundles/outside.lua", echo_source);
  auto read = rt::read_bundle(space.path() / "bundles/escape");
  REQUIRE_FALSE(read.has_value());
  CHECK(read.error().message().find("outside the bundle directory") != std::string_view::npos);
}

TEST_CASE("installing is idempotent and refuses a changed bundle under the same version", "[runtime][bundle]") {
  workspace space;
  auto      host = open(space);
  install_echo(space, host);
  auto again = rt::install_bundles(
      host.bundles(), space.path() / "bundles/echo", [&host] { return host.new_identifier(); }, rt::utc_now());
  REQUIRE(again.has_value());
  CHECK(again->front().reinstalled_);

  space.write("bundles/echo/main.lua", "return workflow.complete('{}')\n");
  auto changed =
      rt::install_bundles(host.bundles(), space.path() / "bundles", [&host] { return host.new_identifier(); }, rt::utc_now());
  REQUIRE_FALSE(changed.has_value());
  CHECK(changed.error().message().find("bundle 'echo'") != std::string_view::npos);
}

TEST_CASE("bundle starts apply the input contract and record refusals", "[runtime][bundle]") {
  workspace space;
  auto      host = open(space);
  install_echo(space, host);

  auto const start = [&host](std::string input, std::string key, std::string principal = "local") {
    return rt::start_bundle_run(host, rt::bundle_start{.name_        = "echo",
                                                       .input_json_  = std::move(input),
                                                       .principal_   = std::move(principal),
                                                       .request_key_ = std::move(key)});
  };
  auto started = start(R"({"who":"a"})", "k1");
  REQUIRE(started.has_value());
  CHECK(started->input_json_ == R"({"who":"a"})");

  auto replayed = start(R"({"who":"a"})", "k1");
  REQUIRE(replayed.has_value());
  CHECK(replayed->id_ == started->id_);

  auto reused = start(R"({"who":"b"})", "k1");
  REQUIRE_FALSE(reused.has_value());
  CHECK(reused.error().code() == rt::error_code::conflict);

  for (auto const& [input, expected] : std::array{
           std::pair{std::string{"{}"}, std::string_view{"missing required field who"}},
           std::pair{std::string{R"({"who":1})"}, std::string_view{"must be a string"}},
           std::pair{std::string{R"({"who":"a","extra":true})"}, std::string_view{"not declared"}},
           std::pair{std::string{"[1]"}, std::string_view{"must be a JSON object"}},
       }) {
    auto refused = start(input, std::format("refused-{}", input));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == rt::error_code::refused);
    CHECK(refused.error().message().starts_with("invalid_argument\n"));
    CHECK(refused.error().message().find(expected) != std::string_view::npos);
  }

  auto stranger = start(R"({"who":"a"})", "k2", "someone-else");
  REQUIRE_FALSE(stranger.has_value());
  CHECK(stranger.error().message().starts_with("not_found\n"));

  REQUIRE(host.bundles().retire("echo", 1, rt::utc_now()).has_value());
  auto retired = rt::start_bundle_run(
      host, rt::bundle_start{
                .name_ = "echo", .version_ = 1, .input_json_ = R"({"who":"a"})", .principal_ = "local", .request_key_ = "k3"});
  REQUIRE_FALSE(retired.has_value());
  CHECK(retired.error().message().starts_with("not_found\n"));
}

TEST_CASE("a wait while the scheduler runs reads nothing on the calling thread", "[runtime][scheduling][command]") {
  workspace space;
  auto      host = open(space);
  install_echo(space, host);
  auto run = rt::start_bundle_run(
      host, rt::bundle_start{.name_ = "echo", .input_json_ = R"({"who":"a"})", .principal_ = "local", .request_key_ = "k"});
  REQUIRE(run.has_value());
  REQUIRE(host.recover().has_value());
  REQUIRE(host.start().has_value());
  auto* const       connection = host.database().native_handle();
  statement_threads threads;
  REQUIRE(sqlite3_trace_v2(connection, SQLITE_TRACE_STMT, &statement_threads::record, &threads) == SQLITE_OK);
  threads.armed_ = true;
  auto waited    = host.run_until_settled(run->id_, std::chrono::seconds{20});
  threads.armed_ = false;
  REQUIRE(host.stop().has_value());
  sqlite3_trace_v2(connection, 0, nullptr, nullptr);
  REQUIRE(waited.has_value());
  CHECK(waited->outcome_ == centurion::engine::scheduler::wait_outcome::settled);
  REQUIRE(waited->run_.has_value());
  CHECK(waited->run_->status_ == st::run_status::completed);
  // The scheduler's thread read the run; the calling thread, sharing its connection, read nothing.
  CHECK_FALSE(threads.seen_.empty());
  CHECK(std::ranges::count(threads.seen_, std::this_thread::get_id()) == 0);
}

TEST_CASE("a started runtime runs a bundle to completion and replays it", "[runtime]") {
  workspace space;
  auto      host = open(space);
  install_echo(space, host);
  auto run = rt::start_bundle_run(
      host, rt::bundle_start{.name_ = "echo", .input_json_ = R"({"who":"a"})", .principal_ = "local", .request_key_ = "k"});
  REQUIRE(run.has_value());
  REQUIRE(host.recover().has_value());
  REQUIRE(host.start().has_value());
  CHECK(host.running());
  auto waited = host.run_until_settled(run->id_, std::chrono::seconds{20});
  CHECK(host.running()); // started before the wait, so the wait leaves it running
  REQUIRE(host.stop().has_value());
  CHECK_FALSE(host.running());
  REQUIRE(waited.has_value());
  CHECK(waited->outcome_ == centurion::engine::scheduler::wait_outcome::settled);
  REQUIRE(waited->run_.has_value());
  CHECK(waited->run_->status_ == st::run_status::completed);
  CHECK(waited->run_->result_json_ == R"({"who":"a"})");

  auto consistent = host.replay(run->id_);
  REQUIRE(consistent.has_value());
  CHECK(consistent->verdict_ == centurion::engine::workflow::replay_verdict::consistent);

  auto diverged = host.replay(run->id_, std::string{R"(return workflow.complete('{"who":"b"}'))"});
  REQUIRE(diverged.has_value());
  CHECK(diverged->verdict_ == centurion::engine::workflow::replay_verdict::diverged);
}

TEST_CASE("script runs reuse their generated definition and wait on interactions", "[runtime][script]") {
  workspace                  space;
  auto                       host = open(space);
  constexpr std::string_view source =
      R"lua(return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Go?","type":"approval"}]])))lua";
  auto first =
      rt::start_script_run(host, rt::script_start{.source_ = std::string{source}, .name_ = "ask", .principal_ = "local"});
  auto second =
      rt::start_script_run(host, rt::script_start{.source_ = std::string{source}, .name_ = "ask", .principal_ = "local"});
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(first->definition_id_ == second->definition_id_);
  auto edited = rt::start_script_run(
      host, rt::script_start{.source_ = "return workflow.complete('{}')", .name_ = "ask", .principal_ = "local"});
  REQUIRE(edited.has_value());
  CHECK(edited->definition_id_ != first->definition_id_);

  auto waiting = host.run_until_settled(first->id_, std::chrono::seconds{20});
  CHECK_FALSE(host.running()); // the wait started the scheduler, so it stopped it
  REQUIRE(waiting.has_value());
  CHECK(waiting->outcome_ == centurion::engine::scheduler::wait_outcome::settled);
  REQUIRE(waiting->run_.has_value());
  CHECK(waiting->run_->status_ == st::run_status::waiting_user);
}

TEST_CASE("concurrent starts of one script from several runtimes share one definition", "[runtime][script][concurrency]") {
  // Each runtime has its own connection, as separate processes would. They start the same script at once,
  // so each looks for the generated definition before any has added it.
  workspace                space;
  constexpr int            runtimes = 8;
  constexpr int            rounds   = 10;
  std::vector<rt::runtime> hosts;
  for (int i = 0; i < runtimes; ++i) {
    hosts.push_back(open(space));
  }
  for (int round = 0; round < rounds; ++round) {
    auto const                                              name = std::format("shared-{}", round);
    std::latch                                              go(runtimes);
    std::vector<std::expected<st::workflow_run, rt::error>> started(
        runtimes, std::unexpected(rt::error{rt::error_code::invalid, "not run"}));
    {
      std::vector<std::jthread> callers;
      for (int i = 0; i < runtimes; ++i) {
        callers.emplace_back([&, i] {
          go.arrive_and_wait();
          started[static_cast<std::size_t>(i)] = rt::start_script_run(
              hosts[static_cast<std::size_t>(i)],
              rt::script_start{.source_ = "return workflow.complete('{}')", .name_ = name, .principal_ = "local"});
        });
      }
    }
    for (auto const& run : started) {
      INFO(std::format("round {}: {}", round, run ? std::string{"started"} : std::string{run.error().message()}));
      REQUIRE(run.has_value());
      CHECK(run->definition_id_ == started.front()->definition_id_);
    }
  }
}

TEST_CASE("checking a script evaluates it once and stores nothing", "[runtime][script]") {
  workspace space;
  auto      host    = open(space);
  auto      checked = rt::check_script(host, "return workflow.complete(workflow.input())", "", R"({"a":1})");
  REQUIRE(checked.has_value());
  CHECK(checked->status_ == centurion::engine::workflow::evaluation_status::completed);
  CHECK(checked->result_json_ == R"({"a":1})");

  auto broken = rt::check_script(host, "this is not lua", "", "{}");
  REQUIRE(broken.has_value());
  CHECK(broken->status_ == centurion::engine::workflow::evaluation_status::failed);

  CHECK_FALSE(rt::check_script(host, "return 1", "lua-9-v9", "{}").has_value());
  auto runs = host.workflows().runs_page(std::nullopt, 10);
  REQUIRE(runs.has_value());
  CHECK(runs->empty());
}

TEST_CASE("a runtime without extensions serves lua-5.5-v5 by name but not by default", "[runtime][script][v5]") {
  workspace space;
  auto      host = open(space);
  CHECK(host.default_engine_version() == "lua-5.5-v2");

  auto decoded = rt::check_script(host, "workflow.complete(json.encode(json.decode(workflow.input())))", "lua-5.5-v5",
                                  R"({"b":1,"a":[true]})");
  REQUIRE(decoded.has_value());
  CHECK(decoded->status_ == centurion::engine::workflow::evaluation_status::completed);
  CHECK(decoded->result_json_ == R"({"a":[true],"b":1})");

  // With no extensions, the v5 resolver registers nothing: scheduling an activity is refused, as on v4.
  auto scheduled = rt::check_script(host, R"(workflow.activity("k", "some.type", "{}"))", "lua-5.5-v5", "{}");
  REQUIRE(scheduled.has_value());
  CHECK(scheduled->status_ == centurion::engine::workflow::evaluation_status::failed);
  REQUIRE(scheduled->error_json_.has_value());
  CHECK(scheduled->error_json_->contains("unknown_contract"));
}

TEST_CASE("recovery admits pending runs left by a previous process", "[runtime][recovery]") {
  workspace   space;
  std::string run_id;
  {
    auto host = open(space);
    auto run  = rt::start_script_run(
        host, rt::script_start{.source_ = "return workflow.complete('{}')", .name_ = "r", .principal_ = "local"});
    REQUIRE(run.has_value());
    CHECK(run->status_ == st::run_status::pending);
    run_id = run->id_;
  }
  auto host      = open(space);
  auto recovered = host.recover();
  REQUIRE(recovered.has_value());
  CHECK(recovered->scanned_ == 1);
  CHECK(recovered->admitted_ == 1);
  CHECK(recovered->runnable_ == 1);
  auto run = host.workflows().run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == st::run_status::runnable);
}

TEST_CASE("a wait on a run nothing here can move returns blocked at once", "[runtime][scheduling][command]") {
  workspace  space;
  auto       host          = open(space);
  auto const now           = rt::utc_now();
  auto const definition_id = host.new_identifier();
  // A definition for a host surface this process doesn't serve: admitted, but never evaluated.
  REQUIRE(host.workflows()
              .insert_definition(st::workflow_definition{.id_                    = definition_id,
                                                         .name_                  = "elsewhere",
                                                         .version_               = 1,
                                                         .source_                = "return workflow.complete('{}')",
                                                         .source_sha256_         = std::string(64, 'e'),
                                                         .lua_version_           = "5.5",
                                                         .engine_version_        = "lua-9-v9",
                                                         .capabilities_json_     = "{}",
                                                         .default_policy_json_   = "{}",
                                                         .origin_                = st::workflow_origin::generated,
                                                         .created_by_session_id_ = std::nullopt,
                                                         .created_at_            = now})
              .has_value());
  auto const run_id = host.new_identifier();
  REQUIRE(host.workflows()
              .create_run(st::new_workflow_run{.id_                    = run_id,
                                               .definition_id_         = definition_id,
                                               .parent_run_id_         = std::nullopt,
                                               .root_run_id_           = std::nullopt,
                                               .continued_from_run_id_ = std::nullopt,
                                               .history_generation_    = 0,
                                               .parent_command_key_    = std::nullopt,
                                               .input_json_            = "{}",
                                               .policy_snapshot_json_  = "{}",
                                               .budget_snapshot_json_  = "{}",
                                               .auto_resume_           = true,
                                               .event_id_              = host.new_identifier(),
                                               .correlation_id_        = run_id,
                                               .started_payload_json_  = "{}",
                                               .created_at_            = now})
              .has_value());

  auto const began  = std::chrono::steady_clock::now();
  auto       waited = host.run_until_settled(run_id, std::chrono::seconds{30});
  REQUIRE(waited.has_value());
  CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{10}); // not the timeout
  CHECK(waited->outcome_ == centurion::engine::scheduler::wait_outcome::blocked);
  REQUIRE(waited->run_.has_value());
  CHECK(waited->run_->status_ == st::run_status::runnable);
  CHECK(waited->reason_.find("lua-9-v9") != std::string::npos);
  CHECK(waited->in_flight_ == 0U);
  CHECK_FALSE(host.running());
}

TEST_CASE("drain runs a script to completion on the calling thread", "[runtime][scheduling][immediate]") {
  workspace space;
  auto      host = open(space);
  auto      run  = rt::start_script_run(
      host, rt::script_start{.source_ = "return workflow.complete(workflow.input())", .name_ = "now", .principal_ = "local"});
  REQUIRE(run.has_value());

  auto drained = host.drain();
  REQUIRE(drained.has_value());
  CHECK(drained->outcome_ == centurion::engine::scheduler::wait_outcome::quiescent);
  CHECK(drained->in_flight_ == 0U);
  CHECK_FALSE(drained->next_deadline_.has_value());
  CHECK_FALSE(host.running());
  auto finished = host.workflows().run(run->id_);
  REQUIRE(finished.has_value());
  REQUIRE(finished->has_value());
  CHECK((**finished).status_ == st::run_status::completed);

  // The thread policy and the calling-thread policy don't run at once.
  REQUIRE(host.start().has_value());
  auto refused = host.drain();
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == rt::error_code::execution);
  REQUIRE(host.stop().has_value());
}

TEST_CASE("drain reports the next deadline and acts on it once the lent clock passes it", "[runtime][scheduling][immediate]") {
  workspace  space;
  auto       host    = open(space);
  auto const start   = rt::utc_now();
  auto const expires = start + std::chrono::seconds{5};
  auto const source  = std::format(
      R"lua(local answer = workflow.interact("ask", [[{{"version":1,"prompt":"Go?","type":"approval","expires_at":{}}}]])
return workflow.complete("{{}}"))lua",
      expires.time_since_epoch().count());
  auto run = rt::start_script_run(host, rt::script_start{.source_ = source, .name_ = "expiring", .principal_ = "local"});
  REQUIRE(run.has_value());

  auto clock_at = start;
  auto clock    = [&clock_at] { return clock_at; };
  auto first    = host.drain(clock);
  REQUIRE(first.has_value());
  CHECK(first->outcome_ == centurion::engine::scheduler::wait_outcome::quiescent);
  CHECK(first->next_deadline_ == expires);
  auto waiting = host.workflows().run(run->id_);
  REQUIRE(waiting.has_value());
  REQUIRE(waiting->has_value());
  CHECK((**waiting).status_ == st::run_status::waiting_user);

  // Nothing happens before the deadline, however often the caller drains.
  clock_at = expires - std::chrono::milliseconds{1};
  REQUIRE(host.drain(clock).has_value());
  waiting = host.workflows().run(run->id_);
  REQUIRE(waiting.has_value());
  CHECK((**waiting).status_ == st::run_status::waiting_user);

  clock_at    = expires;
  auto second = host.drain(clock);
  REQUIRE(second.has_value());
  CHECK_FALSE(second->next_deadline_.has_value());
  auto moved = host.workflows().run(run->id_);
  REQUIRE(moved.has_value());
  REQUIRE(moved->has_value());
  CHECK((**moved).status_ != st::run_status::waiting_user);
}

namespace {

// `test.wait@1`: the first attempt works until cancelled; every later attempt finishes at once.
class wait_handler final : public centurion::engine::extension::activity_handler {
  std::shared_ptr<std::atomic<int>> _attempts;

public:
  explicit wait_handler(std::shared_ptr<std::atomic<int>> attempts) : _attempts(std::move(attempts)) {
  }

  auto execute(centurion::engine::async::task_scope& /*owned_work*/, centurion::engine::activity::activity_context context)
      -> centurion::engine::async::task<centurion::engine::activity::execution_result> override {
    namespace activity = centurion::engine::activity;
    auto const input   = context.claim_.activity_.input_json_;
    if (input.find("long") != std::string::npos && _attempts->fetch_add(1) == 0) {
      co_await centurion::engine::async::sleep_for(std::chrono::minutes{5}, context.cancellation_);
      co_return activity::execution_result{
          .status_        = activity::execution_status::failed,
          .result_json_   = std::nullopt,
          .error_class_   = "cancelled",
          .error_message_ = "stopped",
          .error_json_    = R"({"code":"cancelled","message":"stopped","retryable":false})",
          .retry_after_   = std::nullopt,
      };
    }
    co_return activity::execution_result{.status_        = activity::execution_status::succeeded,
                                         .result_json_   = R"({"ok":true})",
                                         .error_class_   = {},
                                         .error_message_ = {},
                                         .error_json_    = std::nullopt,
                                         .retry_after_   = std::nullopt};
  }
};

// Fails with an error of its own that carries a member named `fatal`.
class full_disk_handler final : public centurion::engine::extension::activity_handler {
public:
  auto execute(centurion::engine::async::task_scope& /*owned_work*/, centurion::engine::activity::activity_context /*context*/)
      -> centurion::engine::async::task<centurion::engine::activity::execution_result> override {
    co_return centurion::engine::activity::execution_result{
        .status_        = centurion::engine::activity::execution_status::failed,
        .result_json_   = std::nullopt,
        .error_class_   = "disk_full",
        .error_message_ = "full",
        .error_json_    = R"({"code":"disk_full","message":"full","retryable":false,"fatal":true})",
        .retry_after_   = std::nullopt};
  }
};

} // namespace

TEST_CASE("stopping the scheduler releases the leases of the attempts it interrupts", "[runtime][scheduling][lease]") {
  // Stopping the scheduler (as a wait that started it does when its run settles) interrupts the attempts in
  // flight. Their leases must not outlive the stop: the next scheduler retries the activity at once, rather
  // than after the lease (30 s by default) runs out. One run only, so no evaluation is in flight at the stop.
  namespace ext = centurion::engine::extension;
  workspace  space;
  auto       executor   = centurion::engine::async::thread_executor{};
  auto       registry   = std::make_shared<ext::registry>();
  auto       attempts   = std::make_shared<std::atomic<int>>(0);
  auto const digest     = std::string(64, 'a');
  auto const descriptor = ext::activity_descriptor{.namespace_               = "test",
                                                   .name_                    = "wait",
                                                   .contract_version_        = 1,
                                                   .input_schema_digest_     = digest,
                                                   .result_schema_digest_    = digest,
                                                   .result_nullable_         = false,
                                                   .effect_                  = st::activity_effect::pure,
                                                   .required_capabilities_   = {},
                                                   .max_concurrent_attempts_ = 4};
  REQUIRE(registry->register_extension(
                      descriptor, [attempts] { return std::make_unique<wait_handler>(attempts); }, executor)
              .has_value());
  REQUIRE(registry->authorize(descriptor.qualified_name(), {}).has_value());
  auto options        = space.options();
  options.extensions_ = registry;
  auto opened         = rt::runtime::open(std::move(options));
  REQUIRE(opened.has_value());
  auto& host = *opened;

  constexpr std::string_view source = R"lua(
local done = workflow.activity("wait", "test.wait@1", workflow.input())
workflow.complete(done))lua";
  auto const                 start  = [&](std::string_view name, std::string_view input) {
    auto run = rt::start_script_run(host, rt::script_start{.source_         = std::string{source},
                                                           .name_           = std::string{name},
                                                           .engine_version_ = "lua-5.5-v5",
                                                           .input_json_     = std::string{input},
                                                           .principal_      = "local"});
    REQUIRE(run.has_value());
    return run->id_;
  };
  auto const slow = start("slow", R"({"kind":"long"})");

  // Stop once the run's attempt is working, so the stop interrupts it.
  REQUIRE(host.start().has_value());
  auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (attempts->load() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  REQUIRE(attempts->load() == 1);
  REQUIRE(host.stop().has_value());
  CHECK_FALSE(host.running());

  // The interrupted attempt is retried by the next scheduler, well inside the lease.
  auto const started   = std::chrono::steady_clock::now();
  auto const slow_done = host.run_until_settled(slow, std::chrono::seconds{10});
  REQUIRE(slow_done.has_value());
  INFO(slow_done->reason_);
  REQUIRE(slow_done->run_.has_value());
  CHECK(slow_done->run_->status_ == st::run_status::completed);
  CHECK(attempts->load() == 2);
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{10});
}

TEST_CASE("the runtime logs the error that ends its scheduler", "[runtime][scheduling][log]") {
  // A failed pass ends the scheduler's loop. The failure must be logged when it happens, not only returned by a
  // later `stop()`, or a host sees runs stop moving with nothing said.
  namespace log = centurion::engine::log;
  struct captured {
    std::mutex               mutex_;
    std::vector<std::string> errors_;
  };
  auto seen = std::make_shared<captured>();
  log::set_sink([seen](log::record const& record) {
    if (record.level_ == log::level::error) {
      std::scoped_lock lock(seen->mutex_);
      seen->errors_.emplace_back(record.message_);
    }
  });
  struct restore_sink {
    ~restore_sink() {
      centurion::engine::log::set_sink({});
    }
  } restore;

  workspace space;
  auto      host = open(space);
  REQUIRE(host.start().has_value());

  // Break the schema under the running scheduler, from a connection of the test's own: its next pass fails.
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open((space.path() / "engine.db").string().c_str(), &raw) == SQLITE_OK);
  sqlite3_busy_timeout(raw, 5000);
  REQUIRE(sqlite3_exec(raw, "ALTER TABLE workflow_runs RENAME TO workflow_runs_gone", nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(raw);

  auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  auto const logged   = [&] {
    std::scoped_lock lock(seen->mutex_);
    return !seen->errors_.empty();
  };
  while (!logged() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  auto const stopped = host.stop();
  CHECK_FALSE(stopped.has_value());
  REQUIRE(logged());
  std::scoped_lock lock(seen->mutex_);
  INFO(seen->errors_.front());
  CHECK(seen->errors_.front().find("scheduler") != std::string::npos);
}

TEST_CASE("recovery leaves a run another runtime is evaluating to that runtime", "[runtime][recovery][lease]") {
  // Runtime A evaluates a run slowly. Runtime B, on the same database, recovers (as `run start --wait` does) while A
  // is still evaluating. B must not take the run: A's lease is live. The run completes from A's one evaluation.
  workspace  space;
  auto       evaluations = std::make_shared<std::atomic<int>>(0);
  auto const slow        = [evaluations](centurion::engine::workflow::evaluation_context context)
      -> centurion::engine::async::task<centurion::engine::workflow::evaluation_result> {
    evaluations->fetch_add(1);
    co_await centurion::engine::async::sleep_for(std::chrono::seconds{2}, context.cancellation_);
    co_return centurion::engine::workflow::evaluation_result{
        .status_            = centurion::engine::workflow::evaluation_status::completed,
        .result_json_       = R"({"done":true})",
        .error_json_        = std::nullopt,
        .replayed_commands_ = {},
        .activity_          = std::nullopt,
    };
  };
  auto first = open(space);
  REQUIRE(first.evaluators().register_evaluator({.engine_version_ = "slow-1", .handler_ = slow}).has_value());
  auto run = rt::start_script_run(
      first, rt::script_start{
                 .source_ = "slow", .name_ = "slow", .engine_version_ = "slow-1", .input_json_ = "{}", .principal_ = "local"});
  REQUIRE(run.has_value());
  REQUIRE(first.start().has_value());

  auto       second   = open(space);
  auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (evaluations->load() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  REQUIRE(evaluations->load() == 1);
  auto recovered = second.recover();
  REQUIRE(recovered.has_value());
  CHECK(recovered->interrupted_ == 0U);

  st::workflow_run settled;
  while (std::chrono::steady_clock::now() < deadline) {
    auto read = second.workflows().run(run->id_);
    REQUIRE(read.has_value());
    REQUIRE(read->has_value());
    settled = **read;
    if (settled.status_ == st::run_status::completed)
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  REQUIRE(first.stop().has_value());
  CHECK(settled.status_ == st::run_status::completed);
  CHECK(settled.resume_count_ == 0U);
  CHECK(evaluations->load() == 1);
}

TEST_CASE("a run paused while it waits on an answer resumes to waiting on it", "[runtime][control][interaction]") {
  // Resume made the run runnable while its interaction stayed pending, and the next pass refused the pair as
  // inconsistent, ending the scheduler. A resumed run goes back to waiting on its pending interaction.
  workspace space;
  auto      host = open(space);
  auto      run  = rt::start_script_run(
      host,
      rt::script_start{
          .source_ =
              R"lua(return workflow.complete(workflow.interact("go", [[{"version":1,"prompt":"Go?","type":"approval"}]])))lua",
          .name_      = "ask",
          .principal_ = "local"});
  REQUIRE(run.has_value());
  REQUIRE(host.drain().has_value());
  auto const read = [&] {
    auto found = host.workflows().run(run->id_);
    REQUIRE(found.has_value());
    REQUIRE(found->has_value());
    return **found;
  };
  REQUIRE(read().status_ == st::run_status::waiting_user);
  auto const control = [&](st::run_control_operation operation) {
    auto result = host.controls().control(st::run_control_request{
        .operation_               = operation,
        .lineage_ref_             = std::nullopt,
        .run_id_                  = run->id_,
        .expected_event_sequence_ = read().last_event_sequence_,
        .correlation_id_          = run->id_,
        .reason_                  = "test",
        .requested_at_            = rt::utc_now(),
        .request_ =
            st::request_identity{.scope_ = "local", .key_ = host.new_identifier(), .operation_digest_ = std::string(64, 'd')},
        .event_factory_ = [&](std::string_view, std::string_view event_type, std::optional<std::string_view>,
                              std::uint64_t generation, std::uint64_t) -> std::expected<st::run_control_event_values, st::error> {
          return st::run_control_event_values{
              .id_           = host.new_identifier(),
              .payload_json_ = std::format(R"json({{"schema_version":1,"control_generation":{},"event_type":"{}"}})json",
                                           generation, event_type)};
        },
    });
    INFO((result.has_value() ? std::string_view{} : result.error().message()));
    REQUIRE(result.has_value());
  };

  control(st::run_control_operation::pause);
  REQUIRE(host.drain().has_value());
  REQUIRE(read().status_ == st::run_status::paused);
  control(st::run_control_operation::resume);
  CHECK(read().status_ == st::run_status::waiting_user);
  auto drained = host.drain();
  INFO((drained.has_value() ? std::string_view{} : drained.error().message()));
  CHECK(drained.has_value());
  CHECK(read().status_ == st::run_status::waiting_user);
}

namespace {

// The registry that serves `test.work@1`, and what runs it; declared before the runtime that uses it.
struct work_extension {
  centurion::engine::async::thread_executor               executor_;
  std::shared_ptr<centurion::engine::extension::registry> registry_{std::make_shared<centurion::engine::extension::registry>()};

  work_extension() {
    auto const digest     = std::string(64, 'a');
    auto const descriptor = centurion::engine::extension::activity_descriptor{.namespace_             = "test",
                                                                              .name_                  = "work",
                                                                              .contract_version_      = 1,
                                                                              .input_schema_digest_   = digest,
                                                                              .result_schema_digest_  = digest,
                                                                              .result_nullable_       = false,
                                                                              .effect_                = st::activity_effect::pure,
                                                                              .required_capabilities_ = {},
                                                                              .max_concurrent_attempts_ = 4};
    REQUIRE(registry_
                ->register_extension(
                    descriptor, [] { return std::make_unique<wait_handler>(std::make_shared<std::atomic<int>>()); }, executor_)
                .has_value());
    REQUIRE(registry_->authorize(descriptor.qualified_name(), {}).has_value());
  }
};

auto with_pools(workspace const& space, std::vector<st::pool_definition> pools, work_extension const& work) -> rt::runtime {
  auto options        = space.options();
  options.pools_      = std::move(pools);
  options.extensions_ = work.registry_;
  auto opened         = rt::runtime::open(std::move(options));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto const pooled_manifest = centurion::engine::testing::manifest_text({.name_ = "pooled", .pools_ = R"({"build":2})"});

auto install_pooled(workspace const& space, rt::runtime& host, std::string_view manifest, std::string_view uses) -> void {
  space.write("bundles/pooled/bundle.json", manifest);
  space.write("bundles/pooled/main.lua",
              std::format("return workflow.complete(workflow.activity('a', 'test.work@1', '{{}}', {{uses = {}}}))\n", uses));
  auto installed =
      rt::install_bundles(host.bundles(), space.path() / "bundles", [&host] { return host.new_identifier(); }, rt::utc_now());
  INFO((installed ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());
}

auto start_pooled(rt::runtime& host, std::string key) -> std::expected<st::workflow_run, rt::error> {
  return rt::start_bundle_run(
      host, rt::bundle_start{.name_ = "pooled", .input_json_ = "{}", .principal_ = "local", .request_key_ = std::move(key)});
}

auto run_of(rt::runtime& host, std::string_view id) -> st::workflow_run {
  auto run = host.workflows().run(id);
  REQUIRE((run.has_value() && run->has_value()));
  return **run;
}

} // namespace

TEST_CASE("the host's pools are the database's, and a host that names none leaves them", "[runtime][pool]") {
  workspace      space;
  work_extension work;
  {
    auto host = with_pools(space, {{.name_ = "build", .capacity_ = 2}, {.name_ = "disk", .capacity_ = 1}}, work);
  }
  {
    auto       host   = open(space);
    auto const listed = host.pools().list(rt::utc_now());
    REQUIRE(listed.has_value());
    CHECK(listed->size() == 2);
  }
  auto       host   = with_pools(space, {{.name_ = "build", .capacity_ = 4}}, work);
  auto const listed = host.pools().list(rt::utc_now());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK(listed->front().capacity_ == 4);

  auto options   = space.options();
  options.pools_ = std::vector<st::pool_definition>{{.name_ = "No Good", .capacity_ = 1}};
  auto refused   = rt::runtime::open(std::move(options));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == rt::error_code::invalid);
}

TEST_CASE("a bundle's pools are checked at its start and at each call", "[runtime][pool][bundle]") {
  CHECK_FALSE(rt::parse_bundle_manifest(centurion::engine::testing::manifest_text({.name_ = "a", .pools_ = R"({"build":0})"}))
                  .has_value());
  workspace      space;
  work_extension work;

  SECTION("a host without the pool refuses the start, naming it") {
    auto host = open(space);
    install_pooled(space, host, pooled_manifest, "{build = 1}");
    auto refused = start_pooled(host, "k1");
    INFO((refused ? std::string_view{} : refused.error().message()));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message().starts_with("pool_unavailable\n"));
    CHECK(refused.error().message().find("build") != std::string_view::npos);
  }
  SECTION("a call within the manifest waits while the slots are taken, and runs once they are free") {
    auto host = with_pools(space, {{.name_ = "build", .capacity_ = 4}}, work);
    install_pooled(space, host, pooled_manifest, "{build = 2}");
    REQUIRE(host.pools()
                .request(st::pool_request{.holder_id_        = "outside",
                                          .label_            = "a command",
                                          .uses_             = {{.pool_ = "build", .slots_ = 3}},
                                          .now_              = rt::utc_now(),
                                          .lease_expires_at_ = rt::utc_now() + std::chrono::minutes{5}})
                .has_value());
    auto run = start_pooled(host, "k1");
    INFO((run ? std::string_view{} : run.error().message()));
    REQUIRE(run.has_value());
    REQUIRE(host.drain().has_value());
    CHECK(run_of(host, run->id_).status_ == st::run_status::waiting_activity);
    auto const listed = host.pools().list(rt::utc_now());
    REQUIRE(listed.has_value());
    REQUIRE(listed->front().waiters_.size() == 1);
    CHECK(listed->front().waiters_.front().slots_ == 2);
    CHECK(listed->front().waiters_.front().waits_for_slot_);
    REQUIRE(host.pools().release("outside", rt::utc_now()).has_value());
    REQUIRE(host.drain().has_value());
    CHECK(run_of(host, run->id_).status_ == st::run_status::completed);
    CHECK(host.pools().list(rt::utc_now())->front().held_ == 0);
  }
  auto const fails_with = [&space, &work](std::string_view manifest, std::string_view uses, std::string_view why) {
    auto host = with_pools(space, {{.name_ = "build", .capacity_ = 4}, {.name_ = "disk", .capacity_ = 4}}, work);
    install_pooled(space, host, manifest, uses);
    auto run = start_pooled(host, "k1");
    INFO((run ? std::string_view{} : run.error().message()));
    REQUIRE(run.has_value());
    REQUIRE(host.drain().has_value());
    auto const ended = run_of(host, run->id_);
    CHECK(ended.status_ == st::run_status::failed);
    INFO(ended.error_json_.value_or(""));
    CHECK(ended.error_json_.value_or("").find(why) != std::string::npos);
  };
  SECTION("more than the manifest states fails the run") {
    fails_with(pooled_manifest, "{build = 3}", "more than the 2 the bundle's manifest states");
  }
  SECTION("a pool the manifest doesn't state fails the run") {
    fails_with(pooled_manifest, "{disk = 1}", "states no use of pool disk");
  }
  SECTION("a bundle that states no pools can't use one") {
    fails_with(centurion::engine::testing::manifest_text({.name_ = "pooled"}), "{build = 1}", "states no use of pool build");
  }
  SECTION("a pool the database doesn't have fails the run") {
    fails_with(pooled_manifest, "{nothing = 1}", "there is no pool named nothing");
  }
  SECTION("more than the capacity fails the run") {
    fails_with(pooled_manifest, "{build = 5}", "more than the pool's capacity of 4");
  }
  SECTION("no slots fails the run") {
    fails_with(pooled_manifest, "{build = 0}", "uses.build must be an integer");
  }
  SECTION("a wrong type fails the run") {
    fails_with(pooled_manifest, "'build'", "uses must be a table");
  }
}

TEST_CASE("an engine version without pools refuses the option as an unknown one", "[runtime][pool][script]") {
  workspace      space;
  work_extension work;
  auto           host = with_pools(space, {{.name_ = "build", .capacity_ = 1}}, work);
  auto           run  = rt::start_script_run(
      host,
      rt::script_start{.source_ = "return workflow.complete(workflow.activity('a', 'test.work@1', '{}', {uses = {build = 1}}))",
                       .name_   = "old",
                       .engine_version_ = "lua-5.5-v11",
                       .principal_      = "local"});
  REQUIRE(run.has_value());
  REQUIRE(host.drain().has_value());
  auto const ended = run_of(host, run->id_);
  CHECK(ended.status_ == st::run_status::failed);
  CHECK(ended.error_json_.value_or("").find("unknown option uses") != std::string::npos);
}

namespace {

namespace telemetry = centurion::engine::telemetry;

// Keeps the metric points named `engine.pool.wait`.
class pool_waits final : public telemetry::exporter {
  std::shared_ptr<std::vector<std::string>> _seen;

public:
  explicit pool_waits(std::shared_ptr<std::vector<std::string>> seen) : _seen(std::move(seen)) {
  }
  auto export_spans(std::span<telemetry::span const>, std::chrono::steady_clock::time_point) -> bool override {
    return true;
  }
  auto export_metrics(std::span<telemetry::metric_point const> batch, std::chrono::steady_clock::time_point) -> bool override {
    for (auto const& point : batch) {
      if (point.name_ != "engine.pool.wait") {
        continue;
      }
      auto line = std::string{};
      for (auto const& attribute : point.attributes_) {
        line += std::format("{}={};", attribute.key_, std::get<std::string>(attribute.value_));
      }
      _seen->push_back(std::move(line));
    }
    return true;
  }
  auto export_logs(std::span<telemetry::log_record const>, std::chrono::steady_clock::time_point) -> bool override {
    return true;
  }
};

} // namespace

TEST_CASE("each grant of a pool's slots records how long it waited", "[runtime][pool][telemetry]") {
  auto seen     = std::make_shared<std::vector<std::string>>();
  auto pipeline = std::make_shared<telemetry::pipeline>(std::make_unique<pool_waits>(seen));
  telemetry::install(pipeline);
  {
    workspace      space;
    work_extension work;
    auto           host = with_pools(space, {{.name_ = "build", .capacity_ = 1}}, work);
    REQUIRE(host.pools()
                .request(st::pool_request{.holder_id_        = "outside",
                                          .label_            = "a command",
                                          .uses_             = {{.pool_ = "build", .slots_ = 1}},
                                          .now_              = rt::utc_now(),
                                          .lease_expires_at_ = rt::utc_now() + std::chrono::minutes{5}})
                .has_value());
    REQUIRE(host.pools().release("outside", rt::utc_now()).has_value());
    auto run = rt::start_script_run(
        host,
        rt::script_start{.source_ = "return workflow.complete(workflow.activity('a', 'test.work@1', '{}', {uses = {build = 1}}))",
                         .name_   = "pooled",
                         .engine_version_ = "lua-5.5-v12",
                         .principal_      = "local"});
    REQUIRE(run.has_value());
    REQUIRE(host.drain().has_value());
    CHECK(run_of(host, run->id_).status_ == st::run_status::completed);
  }
  REQUIRE(pipeline->flush(std::chrono::seconds{5}));
  telemetry::install({});
  pipeline->shutdown();
  CHECK(*seen == std::vector<std::string>{"pool=build;holder=caller;", "pool=build;holder=activity;"});
}

TEST_CASE("a worker at its activity limit holds nothing back in a pool's queue", "[runtime][pool][scheduling]") {
  workspace      space;
  work_extension work;
  auto           options                  = space.options();
  options.pools_                          = std::vector<st::pool_definition>{{.name_ = "build", .capacity_ = 2}};
  options.extensions_                     = work.registry_;
  options.scheduling_.limits_.activities_ = 1U;
  auto opened                             = rt::runtime::open(std::move(options));
  REQUIRE(opened.has_value());
  auto&      host  = *opened;
  auto const start = [&host](std::string_view uses, std::string_view input) {
    auto run = rt::start_script_run(
        host, rt::script_start{.source_         = std::format("return workflow.complete(workflow.activity('a', 'test.work@1', "
                                                              "workflow.input(), {}))",
                                                              uses),
                               .name_           = std::format("limit-{}", input.size()),
                               .engine_version_ = "lua-5.5-v12",
                               .input_json_     = std::string{input},
                               .principal_      = "local"});
    INFO((run ? std::string_view{} : run.error().message()));
    REQUIRE(run.has_value());
    return run->id_;
  };
  // What the scheduler's thread answers: the only thread that may use the database while it runs.
  auto const on_scheduler = [&host]<typename T>(std::function<T()> read) {
    auto answer = std::make_shared<std::promise<T>>();
    host.post([answer, read] { answer->set_value(read()); });
    return answer->get_future().get();
  };
  auto const slow = start("{}", R"({"kind":"long"})");
  REQUIRE(host.start().has_value());
  auto const reaches = [&on_scheduler](std::function<bool()> done) {
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (!on_scheduler(done)) {
      if (std::chrono::steady_clock::now() > until) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return true;
  };
  auto const status = [&host](std::string const& id) { return run_of(host, id).status_; };
  REQUIRE(reaches([&] {
    auto const counts = host.pools().list(rt::utc_now());
    return counts.has_value() && status(slow) == st::run_status::waiting_activity;
  }));
  // Behind the long activity, which fills the worker: a step that wants both slots.
  auto const heavy =
      on_scheduler(std::function<std::string()>{[&start] { return start("{uses = {build = 2}}", R"({"kind":"heavy"})"); }});
  REQUIRE(reaches([&] { return status(heavy) == st::run_status::waiting_activity; }));
  REQUIRE(reaches([&] {
    auto const asked = host.pools().request(st::pool_request{.holder_id_        = "outside",
                                                             .label_            = "a command",
                                                             .uses_             = {{.pool_ = "build", .slots_ = 1}},
                                                             .now_              = rt::utc_now(),
                                                             .lease_expires_at_ = rt::utc_now() + std::chrono::minutes{5}});
    return asked.has_value() && *asked == st::pool_request_state::held;
  }));
  REQUIRE(host.stop().has_value());
}

namespace {

// `test.meet@1`: stays until two attempts run at once, or a while has passed, and notes the most that did.
class meet_handler final : public centurion::engine::extension::activity_handler {
  std::shared_ptr<std::atomic<int>> _running;
  std::shared_ptr<std::atomic<int>> _most;

public:
  meet_handler(std::shared_ptr<std::atomic<int>> running, std::shared_ptr<std::atomic<int>> most)
      : _running(std::move(running)), _most(std::move(most)) {
  }

  auto execute(centurion::engine::async::task_scope& /*owned_work*/, centurion::engine::activity::activity_context context)
      -> centurion::engine::async::task<centurion::engine::activity::execution_result> override {
    auto const running = _running->fetch_add(1) + 1;
    _most->store(std::max(_most->load(), running));
    for (auto left = 100; left != 0 && _most->load() < 2; --left) {
      co_await centurion::engine::async::sleep_for(std::chrono::milliseconds{5}, context.cancellation_);
    }
    _running->fetch_sub(1);
    co_return centurion::engine::activity::execution_result{.status_ = centurion::engine::activity::execution_status::succeeded,
                                                            .result_json_   = R"({"ok":true})",
                                                            .error_class_   = {},
                                                            .error_message_ = {},
                                                            .error_json_    = std::nullopt,
                                                            .retry_after_   = std::nullopt};
  }
};

} // namespace

TEST_CASE("steps of two runs take turns in a pool of one and run together in a pool of two", "[runtime][pool]") {
  auto const capacity   = GENERATE(1U, 2U);
  auto       running    = std::make_shared<std::atomic<int>>(0);
  auto       most       = std::make_shared<std::atomic<int>>(0);
  auto       executor   = centurion::engine::async::thread_executor{};
  auto       registry   = std::make_shared<centurion::engine::extension::registry>();
  auto const descriptor = centurion::engine::extension::activity_descriptor{.namespace_               = "test",
                                                                            .name_                    = "meet",
                                                                            .contract_version_        = 1,
                                                                            .input_schema_digest_     = std::string(64, 'a'),
                                                                            .result_schema_digest_    = std::string(64, 'a'),
                                                                            .result_nullable_         = false,
                                                                            .effect_                  = st::activity_effect::pure,
                                                                            .required_capabilities_   = {},
                                                                            .max_concurrent_attempts_ = 4};
  REQUIRE(
      registry->register_extension(
                  descriptor, [running, most] { return std::make_unique<meet_handler>(running, most); }, executor)
          .has_value());
  REQUIRE(registry->authorize(descriptor.qualified_name(), {}).has_value());
  workspace space;
  auto      options   = space.options();
  options.pools_      = std::vector<st::pool_definition>{{.name_ = "heavy", .capacity_ = capacity}};
  options.extensions_ = registry;
  auto opened         = rt::runtime::open(std::move(options));
  REQUIRE(opened.has_value());
  auto& host = *opened;
  auto  runs = std::vector<std::string>{};
  for (auto const* name : {"one project", "another project"}) {
    auto run = rt::start_script_run(
        host, rt::script_start{.source_         = "return workflow.complete(workflow.activity('a', 'test.meet@1', '{}', "
                                                  "{uses = {heavy = 1}}))",
                               .name_           = name,
                               .engine_version_ = "lua-5.5-v12",
                               .principal_      = "local"});
    REQUIRE(run.has_value());
    runs.push_back(run->id_);
  }
  REQUIRE(host.drain().has_value());
  for (auto const& id : runs) {
    CHECK(run_of(host, id).status_ == st::run_status::completed);
  }
  CHECK(most->load() == static_cast<int>(capacity));
}

TEST_CASE("a child run is held to its own bundle's pools", "[runtime][pool][bundle][children]") {
  workspace      space;
  work_extension work;
  auto const     manifest = [](std::string_view name, std::string_view pools) {
    return centurion::engine::testing::manifest_text({.name_ = name, .pools_ = pools, .children_ = R"(["leaf@1"])"});
  };
  space.write("bundles/leaf/bundle.json", manifest("leaf", R"({"build":1})"));
  space.write("bundles/leaf/main.lua",
              "return workflow.complete(workflow.activity('a', 'test.work@1', '{}', {uses = {build = 1}}))\n");
  space.write("bundles/tree/bundle.json", manifest("tree", "{}"));
  space.write("bundles/tree/main.lua", "return workflow.complete(workflow.child('one', 'leaf', '{}'))\n");
  auto const finished = [&space, &work](std::vector<st::pool_definition> pools) {
    auto host = with_pools(space, std::move(pools), work);
    auto installed =
        rt::install_bundles(host.bundles(), space.path() / "bundles", [&host] { return host.new_identifier(); }, rt::utc_now());
    REQUIRE(installed.has_value());
    auto run = rt::start_bundle_run(
        host,
        rt::bundle_start{.name_ = "tree", .input_json_ = "{}", .principal_ = "local", .request_key_ = host.new_identifier()});
    REQUIRE(run.has_value());
    auto settled = host.run_until_settled(run->id_, std::chrono::seconds{20});
    REQUIRE((settled.has_value() && settled->run_.has_value()));
    return *settled->run_;
  };
  auto const with = finished({{.name_ = "build", .capacity_ = 1}});
  INFO(with.error_json_.value_or(""));
  CHECK(with.status_ == st::run_status::completed);
  auto const without = finished({});
  CHECK(without.status_ == st::run_status::failed);
  CHECK(without.error_json_.value_or("").find("pool_unavailable") != std::string::npos);
}

TEST_CASE("try_activity returns a host activity's error that carries fatal, live and on replay", "[runtime][try_activity]") {
  namespace ext = centurion::engine::extension;
  workspace  space;
  auto       executor   = centurion::engine::async::thread_executor{};
  auto       registry   = std::make_shared<ext::registry>();
  auto const digest     = std::string(64, 'a');
  auto const descriptor = ext::activity_descriptor{.namespace_               = "test",
                                                   .name_                    = "write",
                                                   .contract_version_        = 1,
                                                   .input_schema_digest_     = digest,
                                                   .result_schema_digest_    = digest,
                                                   .result_nullable_         = false,
                                                   .effect_                  = st::activity_effect::pure,
                                                   .required_capabilities_   = {},
                                                   .max_concurrent_attempts_ = 4};
  REQUIRE(registry->register_extension(descriptor, [] { return std::make_unique<full_disk_handler>(); }, executor).has_value());
  REQUIRE(registry->authorize(descriptor.qualified_name(), {}).has_value());
  auto options        = space.options();
  options.extensions_ = registry;
  auto opened         = rt::runtime::open(std::move(options));
  REQUIRE(opened.has_value());
  auto& host = *opened;

  auto const run = rt::start_script_run(
      host, rt::script_start{.source_         = R"lua(local value, failure = workflow.try_activity("write", "test.write@1", "{}")
workflow.complete(json.encode({ code = json.decode(failure).code })))lua",
                             .name_           = "write",
                             .engine_version_ = "lua-5.5-v13",
                             .input_json_     = "{}",
                             .principal_      = "local"});
  REQUIRE(run.has_value());
  auto const done = host.run_until_settled(run->id_, std::chrono::seconds{10});
  REQUIRE(done.has_value());
  REQUIRE(done->run_.has_value());
  CHECK(done->run_->status_ == st::run_status::completed);
  CHECK(done->run_->result_json_ == std::optional<std::string>{R"({"code":"disk_full"})"});
  auto const replayed = host.replay(run->id_);
  REQUIRE(replayed.has_value());
  CHECK(replayed->verdict_ == centurion::engine::workflow::replay_verdict::consistent);
}
