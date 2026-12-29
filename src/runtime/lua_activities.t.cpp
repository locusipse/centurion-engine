// Verifies Lua activities through a whole runtime: an activity is Lua code over the run's capabilities,
// with its input decoded and its value returned; failures are values; a retry starts the code from the top and each
// call follows its rule (a finished call is reused unless fresh, an unfinished one runs again, an unclear once call is
// checked, parked or failed); a park can time out; limits end the attempt; and the code is pinned at the first attempt.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import std;

#include "manifest_testing.hpp"

namespace {

namespace cap  = centurion::engine::capability;
namespace ext  = centurion::engine::extension;
namespace json = centurion::engine::json;
namespace rt   = centurion::engine::runtime;
namespace sc   = centurion::engine::scheduler;
namespace st   = centurion::engine::store;

auto descriptor_of(std::string name, cap::call_default fallback) -> cap::capability_descriptor {
  return cap::capability_descriptor{.name_                 = std::move(name),
                                    .version_              = 1,
                                    .input_schema_digest_  = "in",
                                    .output_schema_digest_ = "out",
                                    .limits_schema_digest_ = "limits",
                                    .default_              = fallback,
                                    .implementation_       = "fake"};
}

auto document(std::string const& text) -> json::document {
  return json::document::parse(text).value();
}

// How often each toy capability was really called.
struct counts {
  std::atomic_int lookups_{};
  std::atomic_int ticks_{};
  std::atomic_int flaky_{};
  std::atomic_int sends_{};
};

// `kv.lookup` (once): `{"value": "secret-<key>"}` for a key the grant allows, recorded redacted.
class kv_lookup final : public cap::capability {
  cap::capability_descriptor _descriptor = descriptor_of("kv.lookup", cap::call_default::once);
  std::shared_ptr<counts>    _counts;

public:
  explicit kv_lookup(std::shared_ptr<counts> seen) : _counts(std::move(seen)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value input, json::value limits)
      -> centurion::engine::async::task<cap::call_outcome> override {
    ++_counts->lookups_;
    auto key     = input.at_key("key").value().get<std::string>().value();
    auto allowed = false;
    for (auto const listed : limits.at_key("keys").value().get_array().value()) {
      allowed = allowed || listed.get<std::string>().value() == key;
    }
    if (!allowed) {
      co_return std::unexpected(cap::capability_failure{
          .code_ = "key_not_allowed", .message_ = std::format("{} isn't in the grant", key), .retryable_ = false});
    }
    co_return cap::capability_result{.value_    = document(std::format(R"({{"value":"secret-{}"}})", key)),
                                     .recorded_ = document(R"({"value":"[redacted]"})")};
  }
};

// `tick` (run again): `{"n": k}`, counting every real call.
class tick final : public cap::capability {
  cap::capability_descriptor _descriptor = descriptor_of("tick", cap::call_default::run_again);
  std::shared_ptr<counts>    _counts;

public:
  explicit tick(std::shared_ptr<counts> seen) : _counts(std::move(seen)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    auto const n    = ++_counts->ticks_;
    auto       text = std::format(R"({{"n":{}}})", n);
    co_return cap::capability_result{.value_ = document(text), .recorded_ = document(text)};
  }
};

// `flaky` (run again): fails, retryable, on its first call; then returns `{}`.
class flaky final : public cap::capability {
  cap::capability_descriptor _descriptor = descriptor_of("flaky", cap::call_default::run_again);
  std::shared_ptr<counts>    _counts;

public:
  explicit flaky(std::shared_ptr<counts> seen) : _counts(std::move(seen)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    if (++_counts->flaky_ == 1) {
      co_return std::unexpected(cap::capability_failure{.code_ = "busy", .message_ = "try again", .retryable_ = true});
    }
    co_return cap::capability_result{.value_ = document("{}"), .recorded_ = document("{}")};
  }
};

// `mail.send` (once): its first call throws, so nobody knows whether it sent; later calls return `{"id": "m-<k>"}`.
class mail_send final : public cap::capability {
  cap::capability_descriptor _descriptor = descriptor_of("mail.send", cap::call_default::once);
  std::shared_ptr<counts>    _counts;

public:
  explicit mail_send(std::shared_ptr<counts> seen) : _counts(std::move(seen)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    auto const k = ++_counts->sends_;
    if (k == 1) {
      throw std::runtime_error("the connection dropped");
    }
    auto text = std::format(R"({{"id":"m-{}"}})", k);
    co_return cap::capability_result{.value_ = document(text), .recorded_ = document(text)};
  }
};

// `witness` (run again): answers `{}` and keeps every context it was called with, in call order.
class witness final : public cap::capability {
  cap::capability_descriptor           _descriptor = descriptor_of("witness", cap::call_default::run_again);
  std::mutex                           _mutex;
  std::vector<cap::capability_context> _contexts;

public:
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context context, json::value, json::value)
      -> centurion::engine::async::task<cap::call_outcome> override {
    {
      std::scoped_lock lock(_mutex);
      _contexts.push_back(std::move(context));
    }
    co_return cap::capability_result{.value_ = document("{}"), .recorded_ = document("{}")};
  }
  auto contexts() -> std::vector<cap::capability_context> {
    std::scoped_lock lock(_mutex);
    return _contexts;
  }
};

auto grant(std::string name, std::string limits = "{}") -> st::capability_grant {
  return {.capability_ = std::move(name), .limits_json_ = std::move(limits)};
}

auto job(std::string source, std::uint64_t instructions = 0) -> ext::lua_activity_source {
  return ext::lua_activity_source{
      .surface_      = "lua-5.5-activity-v1",
      .source_       = std::move(source),
      .modules_      = {st::definition_module{
          .name_ = "util", .source_sha256_ = {}, .source_ = "return { twice = function(x) return x * 2 end }"}},
      .memory_bytes_ = 0,
      .instructions_ = instructions,
  };
}

auto job_descriptor() -> ext::activity_descriptor {
  return ext::activity_descriptor{.namespace_               = "test",
                                  .name_                    = "job",
                                  .contract_version_        = 1,
                                  .input_schema_digest_     = std::string(64, '0'),
                                  .result_schema_digest_    = std::string(64, '0'),
                                  .result_nullable_         = false,
                                  .effect_                  = st::activity_effect::idempotent,
                                  .required_capabilities_   = {},
                                  .max_concurrent_attempts_ = 2};
}

// A runtime serving `test.job@1`, a Lua activity with @p source, over the four toy capabilities.
struct harness {
  std::shared_ptr<counts>    seen_ = std::make_shared<counts>();
  std::optional<rt::runtime> host_;

  explicit harness(std::string source, std::uint64_t instructions = 0) {
    auto registry = std::make_shared<ext::registry>();
    REQUIRE(registry->register_lua_activity(job_descriptor(), job(std::move(source), instructions)).has_value());
    REQUIRE(registry->authorize("test.job@1", {}).has_value());
    auto opened = rt::runtime::open(
        rt::runtime_options{.database_     = {.path_ = ":memory:"},
                            .extensions_   = registry,
                            .capabilities_ = {std::make_shared<kv_lookup>(seen_), std::make_shared<tick>(seen_),
                                              std::make_shared<flaky>(seen_), std::make_shared<mail_send>(seen_)}});
    REQUIRE(opened.has_value());
    host_.emplace(std::move(*opened));
  }

  // Starts a run whose workflow calls the activity once, with up to three attempts, and waits for it.
  auto run(rt::run_effects effects = {}) -> sc::wait_report {
    auto started = rt::start_script_run(
        *host_,
        rt::script_start{.source_         = R"lua(return workflow.complete(workflow.activity("go", "test.job@1",
  '{"key":"a"}', { retry = { max_attempts = 3, initial_ms = 10, jitter = false } })))lua",
                         .name_           = "job",
                         .engine_version_ = "lua-5.5-v7",
                         .principal_      = "local",
                         .grants_  = {grant("kv.lookup", R"({"keys":["a"]})"), grant("tick"), grant("flaky"), grant("mail.send")},
                         .effects_ = effects});
    REQUIRE(started.has_value());
    auto settled = host_->run_until_settled(started->id_, std::chrono::seconds{20});
    REQUIRE(settled.has_value());
    REQUIRE(settled->run_.has_value());
    return *settled;
  }

  auto rows(std::string_view sql) -> std::vector<std::string> {
    sqlite3_stmt* query = nullptr;
    REQUIRE(sqlite3_prepare_v2(host_->database().native_handle(), std::string{sql}.c_str(), -1, &query, nullptr) == SQLITE_OK);
    auto out = std::vector<std::string>{};
    while (sqlite3_step(query) == SQLITE_ROW) {
      auto const* text = sqlite3_column_text(query, 0);
      out.emplace_back(text == nullptr ? "NULL" : reinterpret_cast<char const*>(text));
    }
    sqlite3_finalize(query);
    return out;
  }

  // Each call as `attempt:position:capability:state`, by the attempt's ordinal.
  auto calls() -> std::vector<std::string> {
    return rows(R"sql(
SELECT a.ordinal || ':' || c.position || ':' || c.capability || ':' || c.state
FROM capability_calls c INNER JOIN activity_attempts a ON a.id = c.attempt_id
ORDER BY c.id)sql");
  }
};

} // namespace

namespace {

// A runtime serving `test.job@1`, a Lua activity that calls `witness` once, and a directory of bundles to install.
struct provenance_harness {
  std::shared_ptr<witness> witnessed_ = std::make_shared<witness>();
  std::filesystem::path    directory_ =
      std::filesystem::temp_directory_path() /
      std::format("centurion-provenance-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  std::optional<rt::runtime> host_;

  provenance_harness() {
    auto registry = std::make_shared<ext::registry>();
    REQUIRE(registry->register_lua_activity(job_descriptor(), job(R"lua(capability.call("witness", {}) return { ok = true })lua"))
                .has_value());
    REQUIRE(registry->authorize("test.job@1", {}).has_value());
    auto opened = rt::runtime::open(
        rt::runtime_options{.database_ = {.path_ = ":memory:"}, .extensions_ = registry, .capabilities_ = {witnessed_}});
    REQUIRE(opened.has_value());
    host_.emplace(std::move(*opened));
    std::filesystem::create_directories(directory_);
  }

  provenance_harness(provenance_harness const&)                    = delete;
  auto operator=(provenance_harness const&) -> provenance_harness& = delete;

  ~provenance_harness() {
    std::error_code ignored;
    std::filesystem::remove_all(directory_, ignored);
  }

  auto write(std::string const& relative, std::string_view text) const -> void {
    std::filesystem::create_directories((directory_ / relative).parent_path());
    std::ofstream(directory_ / relative, std::ios::binary) << text;
  }

  auto bundle(std::string_view name, std::string_view main, bool granted) const -> void {
    write(std::format("{}/bundle.json", name),
          centurion::engine::testing::manifest_text({.name_           = name,
                                                     .engine_version_ = "lua-5.5-v11",
                                                     .needs_          = granted ? R"([{"capability":"witness"}])" : "[]",
                                                     .children_       = R"(["leaf@1","relay@1"])"}));
    write(std::format("{}/main.lua", name), main);
  }

  auto settle(std::string const& run_id) -> st::workflow_run {
    auto settled = host_->run_until_settled(run_id, std::chrono::seconds{20});
    REQUIRE(settled.has_value());
    REQUIRE(settled->run_.has_value());
    INFO(settled->run_->error_json_.value_or(""));
    REQUIRE(settled->run_->status_ == st::run_status::completed);
    return *settled->run_;
  }

  auto started_run_id(std::string_view command_key) -> std::string {
    sqlite3_stmt* query = nullptr;
    REQUIRE(sqlite3_prepare_v2(host_->database().native_handle(),
                               "SELECT id FROM workflow_runs WHERE started_by_command_key = ?1", -1, &query,
                               nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_bind_text(query, 1, std::string{command_key}.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    REQUIRE(sqlite3_step(query) == SQLITE_ROW);
    auto id = std::string{reinterpret_cast<char const*>(sqlite3_column_text(query, 0))};
    sqlite3_finalize(query);
    return id;
  }

  auto definition_of(st::workflow_run const& run) -> st::workflow_definition {
    auto found = host_->workflows().definition(run.definition_id_);
    REQUIRE(found.has_value());
    REQUIRE(found->has_value());
    return **found;
  }
};

constexpr std::string_view call_job = R"lua(workflow.activity("go", "test.job@1", "{}") workflow.complete("{}"))lua";

} // namespace

TEST_CASE("a capability learns the run's root and the definition it executes", "[runtime][lua_activity][provenance]") {
  provenance_harness test;
  // `leaf` calls the activity; `tree` calls it, then runs `leaf` as a child, which holds the tree's grant.
  test.bundle("leaf", call_job, false);
  test.bundle("tree",
              R"lua(workflow.activity("go", "test.job@1", "{}") workflow.child("one", "leaf", "{}") workflow.complete("{}"))lua",
              true);
  REQUIRE(rt::install_bundles(
              test.host_->bundles(), test.directory_, [&test] { return test.host_->new_identifier(); }, rt::utc_now())
              .has_value());

  auto bundled =
      rt::start_bundle_run(*test.host_, rt::bundle_start{.name_ = "tree", .principal_ = "local", .request_key_ = "one"});
  REQUIRE(bundled.has_value());
  auto const tree = test.settle(bundled->id_);
  auto const seen = test.witnessed_->contexts();
  REQUIRE(seen.size() == 2);

  // The bundle's own call: its run is the root, and its definition came from an installed file.
  auto const tree_definition = test.definition_of(tree);
  CHECK(seen[0].run_id_ == tree.id_);
  CHECK(seen[0].root_run_id_ == tree.id_);
  CHECK(seen[0].caller_.definition_id_ == tree.definition_id_);
  CHECK(seen[0].caller_.name_ == "tree");
  CHECK(seen[0].caller_.version_ == 1);
  CHECK(seen[0].caller_.source_sha256_ == tree_definition.source_sha256_);
  CHECK(seen[0].caller_.source_sha256_.size() == 64);
  CHECK(seen[0].caller_.origin_ == st::workflow_origin::file);
  // The bundle's manifest fixed its grants, so it is also who granted them.
  CHECK(seen[0].granted_by_.definition_id_ == tree.definition_id_);
  CHECK(seen[0].granted_by_.origin_ == st::workflow_origin::file);
  // The activity type that makes the call, for the bundle's call and its child's.
  CHECK(seen[0].activity_type_ == "test.job@1");
  CHECK(seen[1].activity_type_ == "test.job@1");

  // The child's call: its own run and definition, the tree's root.
  CHECK(seen[1].run_id_ != tree.id_);
  CHECK(seen[1].root_run_id_ == tree.id_);
  CHECK(seen[1].caller_.name_ == "leaf");
  CHECK(seen[1].caller_.origin_ == st::workflow_origin::file);
  CHECK(seen[1].caller_.definition_id_ != tree.definition_id_);
  // It holds the tree's grant: the tree's definition granted it.
  CHECK(seen[1].granted_by_.definition_id_ == tree.definition_id_);
  CHECK(seen[1].granted_by_.name_ == "tree");

  // A script is a generated definition, and a root of its own.
  auto scripted = rt::start_script_run(*test.host_, rt::script_start{.source_         = std::string{call_job},
                                                                     .name_           = "probe",
                                                                     .engine_version_ = "lua-5.5-v11",
                                                                     .principal_      = "local",
                                                                     .grants_         = {grant("witness")}});
  REQUIRE(scripted.has_value());
  auto const script = test.settle(scripted->id_);
  auto const after  = test.witnessed_->contexts();
  REQUIRE(after.size() == 3);
  CHECK(after[2].run_id_ == script.id_);
  CHECK(after[2].root_run_id_ == script.id_);
  CHECK(after[2].caller_.name_ == "script:probe");
  CHECK(after[2].caller_.origin_ == st::workflow_origin::generated);
  CHECK(after[2].caller_.source_sha256_ == test.definition_of(script).source_sha256_);
  CHECK(after[2].granted_by_.definition_id_ == script.definition_id_);
  CHECK(after[2].granted_by_.origin_ == st::workflow_origin::generated);

  // A run that a workflow starts with `workflow.start` is detached: it is a root of its own, not its starter's.
  test.bundle("launcher", R"lua(workflow.start("later", "leaf", "{}", { grants = { "witness" } }) workflow.complete("{}"))lua",
              true);
  REQUIRE(rt::install_bundles(
              test.host_->bundles(), test.directory_, [&test] { return test.host_->new_identifier(); }, rt::utc_now())
              .has_value());
  auto launched =
      rt::start_bundle_run(*test.host_, rt::bundle_start{.name_ = "launcher", .principal_ = "local", .request_key_ = "two"});
  REQUIRE(launched.has_value());
  auto const launcher = test.settle(launched->id_);
  auto const later    = test.settle(test.started_run_id("later"));
  auto const detached = test.witnessed_->contexts();
  REQUIRE(detached.size() == 4);
  CHECK(later.id_ != launcher.id_);
  CHECK(detached[3].run_id_ == later.id_);
  CHECK(detached[3].root_run_id_ == later.id_);
  CHECK(detached[3].root_run_id_ != launcher.id_);
  CHECK(detached[3].caller_.name_ == "leaf");
  // Its grants were fixed by the launcher's manifest, through the start.
  CHECK(detached[3].granted_by_.definition_id_ == launcher.definition_id_);
  CHECK(detached[3].granted_by_.origin_ == st::workflow_origin::file);
}

TEST_CASE("an installed definition reached from a script still reports the script as who granted",
          "[runtime][lua_activity][provenance]") {
  provenance_harness test;
  // `leaf` and `relay` are installed bundles with no grants of their own. A script that holds the grant runs `leaf` as a
  // child, starts it detached, and starts `relay` detached, which starts `leaf` again: every one of those calls is made
  // by an installed definition, with grants a script chose.
  test.bundle("leaf", call_job, false);
  test.bundle("relay", R"lua(workflow.start("hop", "leaf", "{}", { grants = { "witness" } }) workflow.complete("{}"))lua", false);
  REQUIRE(rt::install_bundles(
              test.host_->bundles(), test.directory_, [&test] { return test.host_->new_identifier(); }, rt::utc_now())
              .has_value());

  auto const source = std::string{
      R"lua(
workflow.child("kid", "leaf", "{}")
workflow.start("detached", "leaf", "{}", { grants = { "witness" } })
workflow.start("relayed", "relay", "{}", { grants = { "witness" } })
workflow.complete("{}"))lua"};
  auto scripted = rt::start_script_run(*test.host_, rt::script_start{.source_         = source,
                                                                     .name_           = "chooser",
                                                                     .engine_version_ = "lua-5.5-v11",
                                                                     .principal_      = "local",
                                                                     .grants_         = {grant("witness")}});
  REQUIRE(scripted.has_value());
  auto const script = test.settle(scripted->id_);
  test.settle(test.started_run_id("detached"));
  auto const relayed = test.settle(test.started_run_id("relayed"));
  auto const hop     = test.settle(test.started_run_id("hop"));

  auto const seen = test.witnessed_->contexts();
  REQUIRE(seen.size() == 3);
  auto const script_id = test.definition_of(script).id_;
  for (auto const& call : seen) {
    // The executing definition is the installed bundle ...
    CHECK(call.caller_.name_ == "leaf");
    CHECK(call.caller_.origin_ == st::workflow_origin::file);
    // ... but the script chose the grants, however many starts away.
    CHECK(call.granted_by_.definition_id_ == script_id);
    CHECK(call.granted_by_.name_ == "script:chooser");
    CHECK(call.granted_by_.origin_ == st::workflow_origin::generated);
  }
  CHECK(hop.root_run_id_ == hop.id_);
  CHECK(hop.id_ != relayed.id_);

  // A run continued as new carries its root's id and grants, and its own definition's identity.
  auto const leaf_definition = seen[0].caller_.definition_id_;
  auto       continuation =
      test.host_->workflows().create_run(st::new_workflow_run{.id_                    = test.host_->new_identifier(),
                                                              .definition_id_         = leaf_definition,
                                                              .parent_run_id_         = std::nullopt,
                                                              .root_run_id_           = std::nullopt,
                                                              .continued_from_run_id_ = script.id_,
                                                              .history_generation_    = script.history_generation_ + 1,
                                                              .parent_command_key_    = std::nullopt,
                                                              .input_json_            = "{}",
                                                              .policy_snapshot_json_  = script.policy_snapshot_json_,
                                                              .budget_snapshot_json_  = script.budget_snapshot_json_,
                                                              .auto_resume_           = true,
                                                              .event_id_              = test.host_->new_identifier(),
                                                              .correlation_id_        = script.id_,
                                                              .started_payload_json_  = R"({"schema_version":1})",
                                                              .created_at_            = rt::utc_now()});
  REQUIRE(continuation.has_value());
  CHECK(continuation->root_run_id_ == script.id_);
  test.settle(continuation->id_);
  auto const after = test.witnessed_->contexts();
  REQUIRE(after.size() == 4);
  CHECK(after[3].run_id_ == continuation->id_);
  CHECK(after[3].root_run_id_ == script.id_);
  CHECK(after[3].caller_.name_ == "leaf");
  CHECK(after[3].caller_.origin_ == st::workflow_origin::file);
  CHECK(after[3].granted_by_.definition_id_ == script_id);
  CHECK(after[3].granted_by_.origin_ == st::workflow_origin::generated);
}

TEST_CASE("a Lua activity calls its run's capabilities and returns a value", "[runtime][lua_activity]") {
  harness    test(R"lua(
local got = capability.call("kv.lookup", { key = input.key })
local t = capability.call("tick", {})
local ok, err = pcall(capability.call, "kv.lookup", { key = "z" })
return { value = got.value, n = t.n, caught = not ok, code = err.code, retryable = err.retryable,
         doubled = require("util").twice(21) })lua");
  auto const done = test.run();
  INFO(done.run_->error_json_.value_or(""));
  REQUIRE(done.run_->status_ == st::run_status::completed);
  auto const result = done.run_->result_json_.value_or("");
  CHECK(result.contains(R"("value":"secret-a")"));
  CHECK(result.contains(R"("n":1)"));
  CHECK(result.contains(R"("caught":true)"));
  CHECK(result.contains(R"("code":"key_not_allowed")"));
  CHECK(result.contains(R"("retryable":false)"));
  CHECK(result.contains(R"("doubled":42)"));
  CHECK(test.calls() == std::vector<std::string>{"1:0:kv.lookup:finished", "1:1:tick:finished", "1:2:kv.lookup:failed"});
  // The contract a Lua activity freezes is idempotent: its retries are made safe call by call.
  CHECK(test.rows("SELECT effect_class FROM activities") == std::vector<std::string>{"idempotent"});
}

TEST_CASE("a retry reuses finished calls, runs fresh and failed ones again, and keeps every attempt", "[runtime][lua_activity]") {
  harness    test(R"lua(
local got = capability.call("kv.lookup", { key = "a" })
local first = capability.call("tick", {})
local fresh = capability.call("tick", {}, { fresh = true })
capability.call("flaky", {})
return { value = got.value, first = first.n, fresh = fresh.n })lua");
  auto const done = test.run();
  INFO(done.run_->error_json_.value_or(""));
  REQUIRE(done.run_->status_ == st::run_status::completed);
  auto const result = done.run_->result_json_.value_or("");
  // The lookup's record is redacted, so the retry got its value from memory, not from the record.
  CHECK(result.contains(R"("value":"secret-a")"));
  CHECK(result.contains(R"("first":1)"));
  CHECK(result.contains(R"("fresh":3)"));
  CHECK(test.seen_->lookups_ == 1);
  CHECK(test.seen_->ticks_ == 3);
  CHECK(test.seen_->flaky_ == 2);
  CHECK(test.calls() == std::vector<std::string>{"1:0:kv.lookup:finished", "1:1:tick:finished", "1:2:tick:finished",
                                                 "1:3:flaky:failed", "2:0:kv.lookup:memoized", "2:1:tick:memoized",
                                                 "2:2:tick:finished", "2:3:flaky:finished"});
  CHECK(test.rows("SELECT rule FROM capability_calls WHERE position = 2 ORDER BY id") ==
        std::vector<std::string>{"fresh", "fresh"});
  // A memoized call names the call whose value it returned.
  CHECK(test.rows("SELECT count(*) FROM capability_calls m INNER JOIN capability_calls o ON o.id = m.reuses "
                  "WHERE m.state = 'memoized' AND o.state = 'finished' AND o.position = m.position") ==
        std::vector<std::string>{"2"});
}

TEST_CASE("an unclear once call without a check parks the activity for its run's owner", "[runtime][lua_activity]") {
  harness    test(R"lua(return capability.call("mail.send", { to = "x" }))lua");
  auto const parked = test.run();
  CHECK(parked.outcome_ == sc::wait_outcome::blocked);
  CHECK(parked.run_->status_ == st::run_status::waiting_activity);
  CHECK(test.rows("SELECT status FROM activities") == std::vector<std::string>{"reconciliation_required"});
  CHECK(test.rows("SELECT json_extract(error_json, '$.code') FROM activities") == std::vector<std::string>{"outcome_unclear"});
  // Sent at most once: the second attempt didn't call it.
  CHECK(test.seen_->sends_ == 1);
  CHECK(test.calls() == std::vector<std::string>{"1:0:mail.send:started"});
  CHECK(test.rows("SELECT count(*) FROM activity_park_deadlines") == std::vector<std::string>{"0"});
}

TEST_CASE("a check settles an unclear once call: happened returns its value, not happened calls again",
          "[runtime][lua_activity]") {
  SECTION("happened") {
    harness    test(R"lua(return capability.call("mail.send", { to = "x" }, {
  check = function(sent) return { happened = sent.to == "x", value = { id = "checked" } } end }))lua");
    auto const done = test.run();
    INFO(done.run_->error_json_.value_or(""));
    REQUIRE(done.run_->status_ == st::run_status::completed);
    CHECK(done.run_->result_json_ == std::optional<std::string>{R"({"id":"checked"})"});
    CHECK(test.seen_->sends_ == 1);
    CHECK(test.calls() == std::vector<std::string>{"1:0:mail.send:started", "2:0:mail.send:finished"});
    CHECK(test.rows("SELECT output_json FROM capability_calls WHERE state = 'finished'") ==
          std::vector<std::string>{R"({"id":"checked"})"});
  }
  SECTION("didn't happen") {
    harness    test(R"lua(return capability.call("mail.send", { to = "x" }, {
  check = function() return { happened = false } end }))lua");
    auto const done = test.run();
    INFO(done.run_->error_json_.value_or(""));
    REQUIRE(done.run_->status_ == st::run_status::completed);
    CHECK(done.run_->result_json_ == std::optional<std::string>{R"({"id":"m-2"})"});
    CHECK(test.seen_->sends_ == 2);
  }
}

TEST_CASE("an unclear once call fails when the call or the run says so, or when its park times out", "[runtime][lua_activity]") {
  SECTION("the call says fail") {
    harness    test(R"lua(return capability.call("mail.send", { to = "x" }, { unclear = "fail" }))lua");
    auto const done = test.run();
    CHECK(done.run_->status_ == st::run_status::failed);
    CHECK(done.run_->error_json_.value_or("").contains("effect_outcome_unknown"));
    CHECK(test.seen_->sends_ == 1);
  }
  SECTION("the run says fail") {
    harness    test(R"lua(return capability.call("mail.send", { to = "x" }))lua");
    auto const done = test.run(rt::run_effects{.unclear_ = st::unclear_call::fail});
    CHECK(done.run_->status_ == st::run_status::failed);
    CHECK(done.run_->error_json_.value_or("").contains("effect_outcome_unknown"));
  }
  SECTION("the call overrides the run") {
    harness    test(R"lua(return capability.call("mail.send", { to = "x" }, { unclear = "park" }))lua");
    auto const done = test.run(rt::run_effects{.unclear_ = st::unclear_call::fail});
    CHECK(done.outcome_ == sc::wait_outcome::blocked);
    CHECK(test.rows("SELECT status FROM activities") == std::vector<std::string>{"reconciliation_required"});
  }
  SECTION("the park times out") {
    harness    test(R"lua(return capability.call("mail.send", { to = "x" }))lua");
    auto const done = test.run(rt::run_effects{.park_timeout_ = std::chrono::milliseconds{50}});
    CHECK(done.run_->status_ == st::run_status::failed);
    CHECK(test.rows("SELECT json_extract(error_json, '$.code') FROM activities") ==
          std::vector<std::string>{"effect_outcome_unknown"});
    CHECK(test.rows("SELECT count(*) FROM activity_park_deadlines") == std::vector<std::string>{"1"});
  }
}

TEST_CASE("a Lua activity's failures: raised values, errors and limits", "[runtime][lua_activity]") {
  SECTION("a raised failure value is the activity's failure, not retried unless it says so") {
    harness    test(R"lua(error({ code = "bad_reply", message = "the reply was empty" }))lua");
    auto const done = test.run();
    CHECK(done.run_->status_ == st::run_status::failed);
    CHECK(done.run_->error_json_.value_or("").contains("bad_reply"));
    CHECK(test.rows("SELECT count(*) FROM activity_attempts") == std::vector<std::string>{"1"});
  }
  SECTION("a plain error is activity_error") {
    harness    test(R"lua(local t = nil; return t.field)lua");
    auto const done = test.run();
    CHECK(done.run_->status_ == st::run_status::failed);
    CHECK(done.run_->error_json_.value_or("").contains("activity_error"));
  }
  SECTION("the instruction limit is resource_exhausted, retried") {
    harness    test(R"lua(while true do end)lua", 100'000);
    auto const done = test.run();
    CHECK(done.run_->status_ == st::run_status::failed);
    CHECK(done.run_->error_json_.value_or("").contains("resource_exhausted"));
    CHECK(test.rows("SELECT count(*) FROM activity_attempts") == std::vector<std::string>{"3"});
  }
  SECTION("no io, os or clock") {
    harness    test(R"lua(return { io = type(io), os = type(os), load = type(load) })lua");
    auto const done = test.run();
    REQUIRE(done.run_->status_ == st::run_status::completed);
    CHECK(done.run_->result_json_ == std::optional<std::string>{R"({"io":"nil","load":"nil","os":"nil"})"});
  }
}

TEST_CASE("a Lua activity's error text is cut at 4096 bytes, on a whole character", "[runtime][lua_activity]") {
  // One byte ahead of two-byte characters, so that the limit falls inside one.
  auto h = harness{"error('x' .. string.rep('\u{e9}', 3000000), 0)"};
  static_cast<void>(h.run());
  CHECK(h.rows("SELECT count(*) FROM activities WHERE length(CAST(error_json AS BLOB)) > 4200") == std::vector<std::string>{"0"});
  auto const text = h.rows("SELECT json_extract(error_json, '$.message') FROM activities").at(0);
  CHECK(text.size() <= 4096U);
  CHECK(text.ends_with("\u00e9 [cut]"));
}

TEST_CASE("a Lua activity's error text that is not UTF-8 is kept, within the limit", "[runtime][lua_activity]") {
  auto h = harness{"error(string.rep('\\255', 100000), 0)"};
  static_cast<void>(h.run());
  auto const text = h.rows("SELECT json_extract(error_json, '$.message') FROM activities").at(0);
  CHECK(text.size() <= 4096U);
  CHECK(text.starts_with("\xef\xbf\xbd\xef\xbf\xbd"));
  CHECK(text.ends_with("\xef\xbf\xbd [cut]"));
}

TEST_CASE("a Lua activity's code is pinned at its first attempt", "[runtime][lua_activity]") {
  harness test(R"lua(return { ok = true })lua");
  REQUIRE(test.run().run_->status_ == st::run_status::completed);
  auto const activity = test.rows("SELECT id FROM activities").at(0);
  auto const pinned   = test.host_->effects().pin_lua_code(
      activity, st::lua_activity_code{.surface_ = "lua-5.5-activity-v1", .source_ = "return 2", .modules_ = {}},
      std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()));
  REQUIRE(pinned.has_value());
  CHECK(pinned->source_ == R"lua(return { ok = true })lua");
  REQUIRE(pinned->modules_.size() == 1U);
  CHECK(pinned->modules_[0].name_ == "util");
}

TEST_CASE("a Lua activity is registered idempotent, with a source", "[runtime][lua_activity]") {
  ext::registry registry;
  auto          unsafe = job_descriptor();
  unsafe.effect_       = st::activity_effect::unsafe;
  CHECK(registry.register_lua_activity(unsafe, job("return 1")).error().code() == ext::error_code::invalid_descriptor);
  CHECK(registry.register_lua_activity(job_descriptor(), job("")).error().code() == ext::error_code::invalid_factory);
  REQUIRE(registry.register_lua_activity(job_descriptor(), job("return 1")).has_value());
  CHECK(registry.lua_activity_slots() == 2U);
}
