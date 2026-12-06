// Verifies Lua activities through a whole runtime (ADR-0031): an activity is Lua code over the run's capabilities,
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
  std::atomic_int lookups{};
  std::atomic_int ticks{};
  std::atomic_int flaky{};
  std::atomic_int sends{};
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
    ++_counts->lookups;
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
    auto const n    = ++_counts->ticks;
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
    if (++_counts->flaky == 1) {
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
    auto const k = ++_counts->sends;
    if (k == 1) {
      throw std::runtime_error("the connection dropped");
    }
    auto text = std::format(R"({{"id":"m-{}"}})", k);
    co_return cap::capability_result{.value_ = document(text), .recorded_ = document(text)};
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
  std::shared_ptr<counts>    seen = std::make_shared<counts>();
  std::optional<rt::runtime> host;

  explicit harness(std::string source, std::uint64_t instructions = 0) {
    auto registry = std::make_shared<ext::registry>();
    REQUIRE(registry->register_lua_activity(job_descriptor(), job(std::move(source), instructions)).has_value());
    REQUIRE(registry->authorize("test.job@1", {}).has_value());
    auto opened = rt::runtime::open(
        rt::runtime_options{.database_     = {.path_ = ":memory:"},
                            .extensions_   = registry,
                            .capabilities_ = {std::make_shared<kv_lookup>(seen), std::make_shared<tick>(seen),
                                              std::make_shared<flaky>(seen), std::make_shared<mail_send>(seen)}});
    REQUIRE(opened.has_value());
    host.emplace(std::move(*opened));
  }

  // Starts a run whose workflow calls the activity once, with up to three attempts, and waits for it.
  auto run(rt::run_effects effects = {}) -> sc::wait_report {
    auto started = rt::start_script_run(
        *host,
        rt::script_start{.source_         = R"lua(return workflow.complete(workflow.activity("go", "test.job@1",
  '{"key":"a"}', { retry = { max_attempts = 3, initial_ms = 10, jitter = false } })))lua",
                         .name_           = "job",
                         .engine_version_ = "lua-5.5-v7",
                         .principal_      = "local",
                         .grants_  = {grant("kv.lookup", R"({"keys":["a"]})"), grant("tick"), grant("flaky"), grant("mail.send")},
                         .effects_ = effects});
    REQUIRE(started.has_value());
    auto settled = host->run_until_settled(started->id_, std::chrono::seconds{20});
    REQUIRE(settled.has_value());
    REQUIRE(settled->run_.has_value());
    return *settled;
  }

  auto rows(std::string_view sql) -> std::vector<std::string> {
    sqlite3_stmt* query = nullptr;
    REQUIRE(sqlite3_prepare_v2(host->database().native_handle(), std::string{sql}.c_str(), -1, &query, nullptr) == SQLITE_OK);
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

TEST_CASE("a Lua activity calls its run's capabilities and returns a value (ADR-0031 §1, §2)", "[runtime][lua_activity]") {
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

TEST_CASE("a retry reuses finished calls, runs fresh and failed ones again, and keeps every attempt (ADR-0031 §3)",
          "[runtime][lua_activity]") {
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
  CHECK(test.seen->lookups == 1);
  CHECK(test.seen->ticks == 3);
  CHECK(test.seen->flaky == 2);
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

TEST_CASE("an unclear once call without a check parks the activity for its run's owner (ADR-0031 §3, rule 4)",
          "[runtime][lua_activity]") {
  harness    test(R"lua(return capability.call("mail.send", { to = "x" }))lua");
  auto const parked = test.run();
  CHECK(parked.outcome_ == sc::wait_outcome::blocked);
  CHECK(parked.run_->status_ == st::run_status::waiting_activity);
  CHECK(test.rows("SELECT status FROM activities") == std::vector<std::string>{"reconciliation_required"});
  CHECK(test.rows("SELECT json_extract(error_json, '$.code') FROM activities") == std::vector<std::string>{"outcome_unclear"});
  // Sent at most once: the second attempt didn't call it.
  CHECK(test.seen->sends == 1);
  CHECK(test.calls() == std::vector<std::string>{"1:0:mail.send:started"});
  CHECK(test.rows("SELECT count(*) FROM activity_park_deadlines") == std::vector<std::string>{"0"});
}

TEST_CASE("a check settles an unclear once call: happened returns its value, not happened calls again (ADR-0031 §3)",
          "[runtime][lua_activity]") {
  SECTION("happened") {
    harness    test(R"lua(return capability.call("mail.send", { to = "x" }, {
  check = function(sent) return { happened = sent.to == "x", value = { id = "checked" } } end }))lua");
    auto const done = test.run();
    INFO(done.run_->error_json_.value_or(""));
    REQUIRE(done.run_->status_ == st::run_status::completed);
    CHECK(done.run_->result_json_ == std::optional<std::string>{R"({"id":"checked"})"});
    CHECK(test.seen->sends == 1);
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
    CHECK(test.seen->sends == 2);
  }
}

TEST_CASE("an unclear once call fails when the call or the run says so, or when its park times out (ADR-0031 §3)",
          "[runtime][lua_activity]") {
  SECTION("the call says fail") {
    harness    test(R"lua(return capability.call("mail.send", { to = "x" }, { unclear = "fail" }))lua");
    auto const done = test.run();
    CHECK(done.run_->status_ == st::run_status::failed);
    CHECK(done.run_->error_json_.value_or("").contains("effect_outcome_unknown"));
    CHECK(test.seen->sends == 1);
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

TEST_CASE("a Lua activity's failures: raised values, errors and limits (ADR-0031 §1, §2)", "[runtime][lua_activity]") {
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

TEST_CASE("a Lua activity's code is pinned at its first attempt (ADR-0031 §3)", "[runtime][lua_activity]") {
  harness test(R"lua(return { ok = true })lua");
  REQUIRE(test.run().run_->status_ == st::run_status::completed);
  auto const activity = test.rows("SELECT id FROM activities").at(0);
  auto const pinned   = test.host->effects().pin_lua_code(
      activity, st::lua_activity_code{.surface_ = "lua-5.5-activity-v1", .source_ = "return 2", .modules_ = {}},
      std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()));
  REQUIRE(pinned.has_value());
  CHECK(pinned->source_ == R"lua(return { ok = true })lua");
  REQUIRE(pinned->modules_.size() == 1U);
  CHECK(pinned->modules_[0].name_ == "util");
}

TEST_CASE("a Lua activity is registered idempotent, with a source (ADR-0031 §1)", "[runtime][lua_activity]") {
  ext::registry registry;
  auto          unsafe = job_descriptor();
  unsafe.effect_       = st::activity_effect::unsafe;
  CHECK(registry.register_lua_activity(unsafe, job("return 1")).error().code() == ext::error_code::invalid_descriptor);
  CHECK(registry.register_lua_activity(job_descriptor(), job("")).error().code() == ext::error_code::invalid_factory);
  REQUIRE(registry.register_lua_activity(job_descriptor(), job("return 1")).has_value());
  CHECK(registry.lua_activity_slots() == 2U);
}
