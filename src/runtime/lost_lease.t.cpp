// Verifies a runtime whose host was suspended past a lease: the scheduler drops the attempt and goes on, a call that
// ran once is not repeated, and a scheduler that cannot go on says so.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import std;

namespace {

namespace activity = centurion::engine::activity;
namespace async    = centurion::engine::async;
namespace cap      = centurion::engine::capability;
namespace ext      = centurion::engine::extension;
namespace json     = centurion::engine::json;
namespace rt       = centurion::engine::runtime;
namespace st       = centurion::engine::store;

using namespace std::chrono_literals;

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-lease-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }
  ~workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  workspace(workspace const&)                    = delete;
  auto operator=(workspace const&) -> workspace& = delete;

  [[nodiscard]] auto database() const -> std::filesystem::path {
    return _path / "engine.db";
  }
  [[nodiscard]] auto options() const -> rt::runtime_options {
    auto options                           = rt::runtime_options{};
    options.database_                      = st::options{.path_ = database()};
    options.heartbeat_interval_            = 20ms;
    options.scheduling_.fallback_interval_ = 20ms;
    return options;
  }
  // As another process would, on a connection of its own.
  auto execute(std::string const& sql) const -> void {
    sqlite3* connection = nullptr;
    REQUIRE(sqlite3_open(database().c_str(), &connection) == SQLITE_OK);
    sqlite3_busy_timeout(connection, 5000);
    CHECK(sqlite3_exec(connection, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  }
};

auto until(auto const& condition) -> bool {
  auto const deadline = std::chrono::steady_clock::now() + 10s;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

// The first attempt works until it is stopped; every later one finishes at once.
class slow_first final : public ext::activity_handler {
  std::shared_ptr<std::atomic_int> _attempts;

public:
  explicit slow_first(std::shared_ptr<std::atomic_int> attempts) : _attempts(std::move(attempts)) {
  }
  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    if (_attempts->fetch_add(1) == 0) {
      co_await async::sleep_for(5min, context.cancellation_);
    }
    co_return activity::execution_result{.status_        = activity::execution_status::succeeded,
                                         .result_json_   = R"({"ok":true})",
                                         .error_class_   = {},
                                         .error_message_ = {},
                                         .error_json_    = {},
                                         .retry_after_   = std::nullopt};
  }
};

// `send.once` (once): works until it is stopped.
class send_once final : public cap::capability {
  cap::capability_descriptor       _descriptor{.name_                 = "send.once",
                                               .version_              = 1,
                                               .input_schema_digest_  = "in",
                                               .output_schema_digest_ = "out",
                                               .limits_schema_digest_ = "limits",
                                               .default_              = cap::call_default::once,
                                               .implementation_       = "fake"};
  std::shared_ptr<std::atomic_int> _calls;

public:
  explicit send_once(std::shared_ptr<std::atomic_int> calls) : _calls(std::move(calls)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context context, json::value, json::value) -> async::task<cap::call_outcome> override {
    ++*_calls;
    co_await async::sleep_for(5min, context.cancellation_);
    co_return std::unexpected(cap::capability_failure{.code_ = "stopped", .message_ = "stopped", .retryable_ = true});
  }
};

auto answered() -> cap::call_outcome {
  return cap::capability_result{.value_ = json::document::parse("{}").value(), .recorded_ = json::document::parse("{}").value()};
}

auto capability_named(std::string name, cap::call_default rule) -> cap::capability_descriptor {
  return cap::capability_descriptor{.name_                 = std::move(name),
                                    .version_              = 1,
                                    .input_schema_digest_  = "in",
                                    .output_schema_digest_ = "out",
                                    .limits_schema_digest_ = "limits",
                                    .default_              = rule,
                                    .implementation_       = "fake"};
}

// What `gate.wait` and `send.now` saw, shared with the test.
struct steps {
  std::atomic_int  waits_{};
  std::atomic_int  sends_{};
  std::atomic_bool released_{};
  bool             until_stopped_{}; // the first wait ends when its attempt is stopped, not when released
};

// `gate.wait`: the first call takes no notice of a stop until it is let go; every later one answers at once.
class gate_wait final : public cap::capability {
  cap::capability_descriptor _descriptor{capability_named("gate.wait", cap::call_default::run_again)};
  std::shared_ptr<steps>     _steps;

public:
  explicit gate_wait(std::shared_ptr<steps> seen) : _steps(std::move(seen)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context context, json::value, json::value) -> async::task<cap::call_outcome> override {
    if (_steps->waits_.fetch_add(1) == 0) {
      while (_steps->until_stopped_ ? !context.cancellation_.stop_requested() : !_steps->released_.load()) {
        co_await async::sleep_for(5ms, std::stop_token{});
      }
    }
    co_return answered();
  }
};

// `send.now` (once): counts its calls.
class send_now final : public cap::capability {
  cap::capability_descriptor _descriptor{capability_named("send.now", cap::call_default::once)};
  std::shared_ptr<steps>     _steps;

public:
  explicit send_now(std::shared_ptr<steps> seen) : _steps(std::move(seen)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> async::task<cap::call_outcome> override {
    ++_steps->sends_;
    co_return answered();
  }
};

auto descriptor_of(std::string name, st::activity_effect effect) -> ext::activity_descriptor {
  return ext::activity_descriptor{.namespace_               = "test",
                                  .name_                    = std::move(name),
                                  .contract_version_        = 1,
                                  .input_schema_digest_     = std::string(64, 'a'),
                                  .result_schema_digest_    = std::string(64, 'a'),
                                  .result_nullable_         = false,
                                  .effect_                  = effect,
                                  .required_capabilities_   = {},
                                  .max_concurrent_attempts_ = 4};
}

auto open(rt::runtime_options options) -> rt::runtime {
  auto opened = rt::runtime::open(std::move(options));
  INFO((opened ? std::string_view{} : opened.error().message()));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto start(rt::runtime& host, std::string const& type, std::vector<st::capability_grant> grants = {}) -> std::string {
  auto run = rt::start_script_run(
      host, rt::script_start{.source_ = std::format("return workflow.complete(workflow.activity('a', '{}', '{{}}'))\n", type),
                             .name_   = "lease",
                             .engine_version_ = "lua-5.5-v7",
                             .principal_      = "local",
                             .grants_         = std::move(grants)});
  INFO((run ? std::string_view{} : run.error().message()));
  REQUIRE(run.has_value());
  return run->id_;
}

auto status_of(rt::runtime& host, std::string const& run) -> st::run_status {
  auto report = host.run_until_settled(run, 10s);
  INFO((report ? std::string_view{} : report.error().message()));
  REQUIRE(report.has_value());
  REQUIRE(report->run_.has_value());
  return report->run_->status_;
}

constexpr auto end_leases = "UPDATE activities SET lease_expires_at = 1 WHERE status = 'running'";

// A step that waits, then sends once.
auto wait_then_send(rt::runtime_options options, std::shared_ptr<steps> const& seen) -> rt::runtime_options {
  auto registry = std::make_shared<ext::registry>();
  REQUIRE(registry
              ->register_lua_activity(descriptor_of("send", st::activity_effect::idempotent),
                                      ext::lua_activity_source{.surface_      = "lua-5.5-activity-v1",
                                                               .source_       = "capability.call('gate.wait', {})\n"
                                                                                "return capability.call('send.now', {})",
                                                               .modules_      = {},
                                                               .memory_bytes_ = 0,
                                                               .instructions_ = 0})
              .has_value());
  REQUIRE(registry->authorize("test.send@1", {}).has_value());
  options.extensions_   = registry;
  options.capabilities_ = {std::make_shared<gate_wait>(seen), std::make_shared<send_now>(seen)};
  return options;
}

auto const wait_and_send_grants = std::vector<st::capability_grant>{{.capability_ = "gate.wait", .limits_json_ = "{}"},
                                                                    {.capability_ = "send.now", .limits_json_ = "{}"}};

} // namespace

TEST_CASE("a scheduler that lost an activity's lease drops the attempt and goes on", "[runtime][lease]") {
  auto const space    = workspace{};
  auto       executor = async::thread_executor{};
  auto       attempts = std::make_shared<std::atomic_int>();
  auto       registry = std::make_shared<ext::registry>();
  REQUIRE(registry
              ->register_extension(
                  descriptor_of("slow", st::activity_effect::pure), [attempts] { return std::make_unique<slow_first>(attempts); },
                  executor)
              .has_value());
  REQUIRE(registry->authorize("test.slow@1", {}).has_value());
  auto options        = space.options();
  options.extensions_ = registry;
  auto host           = open(std::move(options));
  // Before the scheduler's thread: from then on only that thread writes through the runtime's connection.
  auto const run = start(host, "test.slow@1");
  REQUIRE(host.start().has_value());
  REQUIRE(until([&] { return attempts->load() == 1; }));

  space.execute(end_leases);

  CHECK(status_of(host, run) == st::run_status::completed);
  CHECK(attempts->load() == 2);
  CHECK(host.running());
  auto second = std::promise<std::string>{};
  host.post([&] { second.set_value(start(host, "test.slow@1")); });
  CHECK(status_of(host, second.get_future().get()) == st::run_status::completed);
  CHECK(host.stop().has_value());
}

TEST_CASE("a once call cut off by a lost lease is not made again", "[runtime][lease]") {
  auto const space    = workspace{};
  auto       calls    = std::make_shared<std::atomic_int>();
  auto       registry = std::make_shared<ext::registry>();
  REQUIRE(registry
              ->register_lua_activity(descriptor_of("send", st::activity_effect::idempotent),
                                      ext::lua_activity_source{.surface_      = "lua-5.5-activity-v1",
                                                               .source_       = R"(return capability.call("send.once", {}))",
                                                               .modules_      = {},
                                                               .memory_bytes_ = 0,
                                                               .instructions_ = 0})
              .has_value());
  REQUIRE(registry->authorize("test.send@1", {}).has_value());
  auto options          = space.options();
  options.extensions_   = registry;
  options.capabilities_ = {std::make_shared<send_once>(calls)};
  auto       host       = open(std::move(options));
  auto const run        = start(host, "test.send@1", {{.capability_ = "send.once", .limits_json_ = "{}"}});
  REQUIRE(host.start().has_value());
  REQUIRE(until([&] { return calls->load() == 1; }));

  space.execute(end_leases);

  // The retried attempt finds the call unclear and parks the activity. Read on a connection of its own.
  auto const parked = [&] {
    auto other = st::database::open(st::options{.path_ = space.database(), .read_only_ = true});
    REQUIRE(other.has_value());
    auto found = st::activity_repository{*other}.activities_requiring_reconciliation(2);
    return found && !found->empty();
  };
  CHECK(until(parked));
  CHECK(calls->load() == 1);
  CHECK(host.running());
  CHECK(host.stop().has_value());
}

TEST_CASE("a scheduler that cannot go on is no longer running and says why", "[runtime][lease]") {
  auto const space = workspace{};
  auto       host  = open(space.options());
  REQUIRE(host.start().has_value());
  REQUIRE(host.running());

  space.execute("ALTER TABLE durable_timers RENAME TO gone");

  CHECK(until([&] { return !host.running(); }));
  auto const restarted = host.start();
  REQUIRE_FALSE(restarted.has_value());
  CHECK(restarted.error().code() == rt::error_code::execution);
  auto const stopped = host.stop();
  REQUIRE_FALSE(stopped.has_value());
  CHECK(stopped.error().code() == rt::error_code::shutdown);
}

TEST_CASE("an attempt whose lease ran out unnoticed starts no further call", "[runtime][lease]") {
  auto const space   = workspace{};
  auto const seen    = std::make_shared<steps>();
  auto       options = wait_then_send(space.options(), seen);
  // No heartbeat comes, so the first attempt is never told that its lease is gone.
  options.lease_duration_     = 1h;
  options.heartbeat_interval_ = 10min;
  auto       host             = open(std::move(options));
  auto const run              = start(host, "test.send@1", wait_and_send_grants);
  REQUIRE(host.start().has_value());
  REQUIRE(until([&] { return seen->waits_.load() == 1; }));

  space.execute(end_leases);
  CHECK(status_of(host, run) == st::run_status::completed);
  seen->released_.store(true);
  std::this_thread::sleep_for(500ms);

  CHECK(seen->sends_.load() == 1);
  CHECK(host.stop().has_value());
}

TEST_CASE("an attempt that was told its lease is lost starts no further call", "[runtime][lease]") {
  auto const space     = workspace{};
  auto const seen      = std::make_shared<steps>();
  seen->until_stopped_ = true;
  auto       host      = open(wait_then_send(space.options(), seen));
  auto const run       = start(host, "test.send@1", wait_and_send_grants);
  REQUIRE(host.start().has_value());
  REQUIRE(until([&] { return seen->waits_.load() == 1; }));

  space.execute(end_leases);
  CHECK(status_of(host, run) == st::run_status::completed);
  std::this_thread::sleep_for(500ms);

  CHECK(seen->sends_.load() == 1);
  CHECK(host.stop().has_value());
}

TEST_CASE("an attempt that was told to stop starts no further call", "[runtime][lease]") {
  auto const space     = workspace{};
  auto const seen      = std::make_shared<steps>();
  seen->until_stopped_ = true;
  auto host            = open(wait_then_send(space.options(), seen));
  static_cast<void>(start(host, "test.send@1", wait_and_send_grants));
  REQUIRE(host.start().has_value());
  REQUIRE(until([&] { return seen->waits_.load() == 1; }));

  // The lease still holds: only the stop says that the attempt is over.
  CHECK(host.stop().has_value());

  CHECK(seen->sends_.load() == 0);
}
