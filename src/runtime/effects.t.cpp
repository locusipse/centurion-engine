// Verifies the effect log through a whole runtime: a native activity's capability calls are each recorded
// around the call, in order, in the capability's record form; a run may capture metadata only, has a byte ceiling, and
// may let its payloads be pruned once its activities are settled; a child run holds its parent's settings; and rows
// settle once and are never deleted.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.telemetry;
import std;

namespace {

namespace act  = centurion::engine::activity;
namespace cap  = centurion::engine::capability;
namespace ext  = centurion::engine::extension;
namespace json = centurion::engine::json;
namespace rt   = centurion::engine::runtime;
namespace st   = centurion::engine::store;

// Keeps the metric points and log records a pipeline sends it.
struct captured {
  std::mutex                                              mutex_;
  std::vector<centurion::engine::telemetry::metric_point> metrics_;
  std::vector<centurion::engine::telemetry::log_record>   logs_;
};

class capturing_exporter final : public centurion::engine::telemetry::exporter {
  std::shared_ptr<captured> _into;

public:
  explicit capturing_exporter(std::shared_ptr<captured> into) : _into(std::move(into)) {
  }
  auto export_spans(std::span<centurion::engine::telemetry::span const> /*batch*/,
                    std::chrono::steady_clock::time_point /*deadline*/) -> bool override {
    return true;
  }
  auto export_metrics(std::span<centurion::engine::telemetry::metric_point const> batch,
                      std::chrono::steady_clock::time_point /*deadline*/) -> bool override {
    std::scoped_lock const lock{_into->mutex_};
    _into->metrics_.insert(_into->metrics_.end(), batch.begin(), batch.end());
    return true;
  }
  auto export_logs(std::span<centurion::engine::telemetry::log_record const> batch,
                   std::chrono::steady_clock::time_point /*deadline*/) -> bool override {
    std::scoped_lock const lock{_into->mutex_};
    _into->logs_.insert(_into->logs_.end(), batch.begin(), batch.end());
    return true;
  }
};

// `kv.lookup`: returns `{"value": "secret-<key>"}` for a key its grant's limits allow, and records the value redacted.
class kv_lookup final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = "kv.lookup",
                                         .version_              = 2,
                                         .input_schema_digest_  = "in",
                                         .output_schema_digest_ = "out",
                                         .limits_schema_digest_ = "limits",
                                         .default_              = cap::call_default::once,
                                         .implementation_       = "fake"};

public:
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  // One capability, two implementations: the key `z` is answered by a stricter one.
  [[nodiscard]] auto implementation_of(json::value input) const -> std::string override {
    return input.at_key("key").value().get<std::string>().value() == "z" ? "fake/strict" : _descriptor.implementation_;
  }
  auto call(cap::capability_context, json::value input, json::value limits)
      -> centurion::engine::async::task<cap::call_outcome> override {
    auto key     = input.at_key("key").value().get<std::string>().value();
    auto allowed = false;
    if (auto keys = limits.at_key("keys"); keys) {
      for (auto const listed : keys->get_array().value()) {
        allowed = allowed || listed.get<std::string>().value() == key;
      }
    }
    if (!allowed) {
      co_return std::unexpected(cap::capability_failure{
          .code_ = "key_not_allowed", .message_ = std::format("{} isn't in the grant", key), .retryable_ = false});
    }
    co_return cap::capability_result{.value_    = json::document::parse(std::format(R"({{"value":"secret-{}"}})", key)).value(),
                                     .recorded_ = json::document::parse(R"({"value":"[redacted]"})").value()};
  }
};

class clock_capability final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = "clock",
                                         .version_              = 1,
                                         .input_schema_digest_  = "in",
                                         .output_schema_digest_ = "out",
                                         .limits_schema_digest_ = "limits",
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = "real"};

public:
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    co_return cap::capability_result{.value_    = json::document::parse(R"({"now":1})").value(),
                                     .recorded_ = json::document::parse(R"({"now":1})").value()};
  }
};

// `test.lookup@1`: looks up each key of its input, then reads the clock, and returns what it saw. A failed lookup is
// reported in the result, not as the activity's failure.
class lookup final : public ext::activity_handler {
  std::shared_ptr<rt::runtime*> _host;

public:
  explicit lookup(std::shared_ptr<rt::runtime*> host) : _host(std::move(host)) {
  }

  auto execute(centurion::engine::async::task_scope&, act::activity_context context)
      -> centurion::engine::async::task<act::execution_result> override {
    auto calls = (*_host)->attempt_calls_for(context.claim_, context.cancellation_);
    if (!calls) {
      co_return act::execution_result{.status_        = act::execution_status::failed,
                                      .result_json_   = std::nullopt,
                                      .error_class_   = "no_calls",
                                      .error_message_ = std::string{calls.error().message()},
                                      .error_json_    = std::nullopt,
                                      .retry_after_   = std::nullopt};
    }
    auto input = json::document::parse(context.claim_.activity_.input_json_).value();
    auto seen  = std::vector<std::string>{};
    for (auto const key : input.at_key("keys").value().get_array().value()) {
      auto request = json::document::parse(std::format(R"({{"key":"{}"}})", key.get<std::string>().value())).value();
      auto outcome = co_await calls->call("kv.lookup", request.root());
      seen.push_back(outcome ? outcome->value_.at_key("value").value().get<std::string>().value() : outcome.error().code_);
    }
    auto empty = json::document::parse("{}").value();
    auto now   = co_await calls->call("clock", empty.root());
    auto out   = json::writer{};
    out.begin_object().key("seen").begin_array();
    for (auto const& item : seen) {
      out.value(std::string_view{item});
    }
    out.end_array().key("clock").value(now.has_value()).end_object();
    co_return act::execution_result{.status_        = act::execution_status::succeeded,
                                    .result_json_   = out.finish().value(),
                                    .error_class_   = {},
                                    .error_message_ = {},
                                    .error_json_    = std::nullopt,
                                    .retry_after_   = std::nullopt};
  }
};

auto grant(std::string name, std::string limits = "{}") -> st::capability_grant {
  return {.capability_ = std::move(name), .limits_json_ = std::move(limits)};
}

struct harness {
  centurion::engine::async::thread_executor executor_{};
  std::shared_ptr<rt::runtime*>             slot_ = std::make_shared<rt::runtime*>(nullptr);
  std::optional<rt::runtime>                host_;

  harness() {
    auto registry = std::make_shared<ext::registry>();
    REQUIRE(registry
                ->register_extension(
                    ext::activity_descriptor{.namespace_               = "test",
                                             .name_                    = "lookup",
                                             .contract_version_        = 1,
                                             .input_schema_digest_     = std::string(64, '0'),
                                             .result_schema_digest_    = std::string(64, '0'),
                                             .result_nullable_         = false,
                                             .effect_                  = st::activity_effect::idempotent,
                                             .required_capabilities_   = {"kv.lookup"},
                                             .max_concurrent_attempts_ = 4},
                    [slot = slot_] { return std::make_unique<lookup>(slot); }, executor_)
                .has_value());
    REQUIRE(registry->authorize("test.lookup@1", {"kv.lookup"}).has_value());
    auto opened = rt::runtime::open(
        rt::runtime_options{.database_     = {.path_ = ":memory:"},
                            .extensions_   = registry,
                            .capabilities_ = {std::make_shared<kv_lookup>(), std::make_shared<clock_capability>()}});
    REQUIRE(opened.has_value());
    host_.emplace(std::move(*opened));
    *slot_ = &*host_;
  }

  auto run(rt::run_effects effects = {}, rt::run_budget budget = {}) -> st::workflow_run {
    auto started = rt::start_script_run(
        *host_, rt::script_start{.source_         = R"lua(return workflow.complete(workflow.activity("look", "test.lookup@1",
  '{"keys":["a","z"]}')))lua",
                                 .name_           = "lookup",
                                 .engine_version_ = "lua-5.5-v5",
                                 .principal_      = "local",
                                 .budget_         = budget,
                                 .grants_         = {grant("clock"), grant("kv.lookup", R"({"keys":["a"]})")},
                                 .effects_        = effects});
    REQUIRE(started.has_value());
    auto settled = host_->run_until_settled(started->id_, std::chrono::seconds{20});
    REQUIRE(settled.has_value());
    REQUIRE(settled->run_.has_value());
    INFO(settled->run_->error_json_.value_or(""));
    CHECK(settled->run_->status_ == st::run_status::completed);
    return *settled->run_;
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

  auto refused(std::string_view sql) -> bool {
    char* message = nullptr;
    auto  failed  = sqlite3_exec(host_->database().native_handle(), std::string{sql}.c_str(), nullptr, nullptr, &message);
    sqlite3_free(message);
    return failed != SQLITE_OK;
  }
};

} // namespace

TEST_CASE("every capability call is recorded around the call, in order, in its record form", "[runtime][effects]") {
  harness test;
  auto    run = test.run();
  CHECK(run.result_json_.value_or("") == R"({"seen":["secret-a","key_not_allowed"],"clock":true})");

  auto calls = test.host_->effects().calls(run.id_).value();
  REQUIRE(calls.size() == 3U);
  CHECK(calls[0].capability_ == "kv.lookup");
  CHECK(calls[0].capability_version_ == 2U);
  CHECK(calls[0].implementation_ == "fake");
  CHECK(calls[0].rule_ == st::call_rule::once);
  CHECK(calls[0].position_ == 0U);
  CHECK(calls[0].state_ == st::call_state::finished);
  CHECK(calls[0].input_json_ == std::optional<std::string>{R"({"key":"a"})"});
  CHECK(calls[0].input_digest_ == centurion::engine::crypto::sha256_hex(R"({"key":"a"})"));
  // The record form, never the value the activity saw.
  CHECK(calls[0].output_json_ == std::optional<std::string>{R"({"value":"[redacted]"})"});
  CHECK_FALSE(calls[0].output_is_value_); // so a retry can't memoize from it
  CHECK(calls[0].finished_at_.has_value());

  CHECK(calls[1].position_ == 1U);
  CHECK(calls[1].state_ == st::call_state::failed);
  CHECK(calls[1].failure_json_.value_or("").contains(R"("code":"key_not_allowed")"));
  CHECK_FALSE(calls[1].output_json_.has_value());

  CHECK(calls[2].capability_ == "clock");
  CHECK(calls[2].rule_ == st::call_rule::run_again);
  CHECK(calls[2].position_ == 2U);
  CHECK(calls[2].output_is_value_); // the clock records its value as it is
  CHECK(calls[2].activity_id_ == calls[0].activity_id_);
  CHECK(calls[2].attempt_id_ == calls[0].attempt_id_);

  CHECK(test.host_->effects().calls(run.id_, calls[0].activity_id_).value().size() == 3U);
  CHECK(test.host_->effects().calls(run.id_, std::string(36, '0')).value().empty());
  CHECK(test.host_->effects().settings(run.id_).value() == st::effect_settings{});

  auto as_json = rt::effects_json(calls);
  CHECK(as_json.contains(R"("output":{"value":"[redacted]"})"));
  CHECK(as_json.contains(R"("state":"failed")"));
  CHECK_FALSE(as_json.contains("secret-a"));
}

TEST_CASE("a call's row names the implementation its capability picks for the input", "[runtime][effects]") {
  harness test;
  auto    run   = test.run();
  auto    calls = test.host_->effects().calls(run.id_).value();
  REQUIRE(calls.size() == 3U);
  CHECK(calls[0].implementation_ == "fake");
  CHECK(calls[1].implementation_ == "fake/strict"); // a failed call too: the row is written before the call
  CHECK(calls[2].implementation_ == "real");        // a capability that picks nothing keeps its descriptor's label
  CHECK(rt::effects_json(calls).contains(R"("implementation":"fake/strict")"));
}

TEST_CASE("a run that captures metadata records no payloads", "[runtime][effects]") {
  harness test;
  auto    run   = test.run(rt::run_effects{.capture_ = st::effect_capture::metadata});
  auto    calls = test.host_->effects().calls(run.id_).value();
  REQUIRE(calls.size() == 3U);
  for (auto const& call : calls) {
    CHECK(call.capture_ == st::payload_capture::metadata);
    CHECK_FALSE(call.input_json_.has_value());
    CHECK_FALSE(call.output_json_.has_value());
    CHECK(call.input_digest_.size() == 64U);
  }
  CHECK(calls[1].failure_json_.has_value());
  CHECK(test.host_->effects().settings(run.id_).value().capture_ == st::effect_capture::metadata);
}

TEST_CASE("a call whose payloads would pass the run's ceiling is recorded without them", "[runtime][effects]") {
  harness test;
  // The first input (11 bytes) fits; its output (22) doesn't, so that call loses both.
  auto run   = test.run({}, rt::run_budget{.effect_log_bytes_ = 25});
  auto calls = test.host_->effects().calls(run.id_).value();
  REQUIRE(calls.size() == 3U);
  CHECK(calls[0].state_ == st::call_state::finished);
  CHECK(calls[0].capture_ == st::payload_capture::ceiling);
  CHECK_FALSE(calls[0].input_json_.has_value());
  CHECK_FALSE(calls[0].output_json_.has_value());
  CHECK(calls[1].capture_ == st::payload_capture::full);
  CHECK(calls[1].input_json_ == std::optional<std::string>{R"({"key":"z"})"});
  CHECK(test.host_->effects().settings(run.id_).value().byte_ceiling_ == 25U);
}

TEST_CASE("retention prunes settled payloads and keeps the rows", "[runtime][effects]") {
  harness test;
  auto    kept   = test.run();
  auto    pruned = test.run(rt::run_effects{.retention_ = std::chrono::milliseconds{1}});

  auto const later = rt::utc_now() + std::chrono::hours{1};
  CHECK(test.host_->effects().prune(later).value() == 3U); // the pruned run's three calls; the kept run's stay
  auto calls = test.host_->effects().calls(pruned.id_).value();
  REQUIRE(calls.size() == 3U);
  for (auto const& call : calls) {
    CHECK_FALSE(call.input_json_.has_value());
    CHECK_FALSE(call.output_json_.has_value());
  }
  CHECK(calls[0].capture_ == st::payload_capture::pruned);
  CHECK(calls[1].failure_json_.has_value()); // a failure is metadata, and stays
  CHECK(test.host_->effects().calls(kept.id_).value()[0].output_json_.has_value());
  CHECK(test.host_->effects().prune(later).value() == 0U);
}

TEST_CASE("pruning counts the rows it dropped and logs how many runs and bytes, only when it dropped some",
          "[runtime][effects][telemetry]") {
  namespace telemetry = centurion::engine::telemetry;
  auto const recorded = std::make_shared<captured>();
  auto const pipeline = std::make_shared<telemetry::pipeline>(std::make_unique<capturing_exporter>(recorded));
  harness    test;
  auto       pruned = test.run(rt::run_effects{.retention_ = std::chrono::milliseconds{1}});
  telemetry::install(pipeline);
  auto const later = rt::utc_now() + std::chrono::hours{1};
  CHECK(test.host_->effects().prune(later).value() == 3U);
  CHECK(test.host_->effects().prune(later).value() == 0U); // nothing left to drop: nothing to report
  REQUIRE(pipeline->flush(std::chrono::seconds{5}));
  telemetry::install({});
  pipeline->shutdown();

  std::scoped_lock const lock{recorded->mutex_};
  auto const             counted = std::ranges::count_if(recorded->metrics_, [](auto const& point) {
    return point.name_ == "engine.effects.pruned" && point.value_ == 3.0 && point.attributes_.empty();
  });
  CHECK(counted == 1);
  REQUIRE(recorded->logs_.size() == 1U);
  auto const& record = recorded->logs_.front();
  CHECK(record.body_ == "effects pruned");
  auto const number = [&](std::string_view key) -> std::optional<std::int64_t> {
    for (auto const& attribute : record.attributes_) {
      if (attribute.key_ == key) {
        if (auto const* value = std::get_if<std::int64_t>(&attribute.value_)) {
          return *value;
        }
      }
    }
    return std::nullopt;
  };
  CHECK(number("rows") == 3);
  CHECK(number("runs") == 1);
  CHECK(number("bytes").value_or(0) > 0);
}

TEST_CASE("recorded calls settle once and are never deleted; run settings are fixed", "[runtime][effects]") {
  harness test;
  auto    run = test.run();
  CHECK(test.refused("UPDATE capability_calls SET capability = 'other'"));
  CHECK(test.refused("UPDATE capability_calls SET state = 'started', finished_at = NULL WHERE state = 'finished'"));
  CHECK(test.refused("UPDATE capability_calls SET output_json = '{}' WHERE state = 'finished'"));
  CHECK(test.refused("DELETE FROM capability_calls"));
  CHECK(test.refused("UPDATE run_effect_settings SET capture = 'metadata'"));
  CHECK(test.refused("UPDATE run_effect_settings SET bytes_recorded = 0"));
  CHECK(test.refused("DELETE FROM run_effect_settings"));
  CHECK(test.rows("SELECT count(*) FROM capability_calls") == std::vector<std::string>{"3"});

  // A finished call can't be finished again, and only a finished call of the same activity can be reused.
  auto calls = test.host_->effects().calls(run.id_).value();
  CHECK_FALSE(test.host_->effects().finish(calls[0].id_, "{}", rt::utc_now()).has_value());
  auto again = st::capability_call_start{.run_id_             = run.id_,
                                         .activity_id_        = calls[0].activity_id_,
                                         .attempt_id_         = calls[0].attempt_id_,
                                         .position_           = 9,
                                         .capability_         = "kv.lookup",
                                         .capability_version_ = 2,
                                         .implementation_     = "fake",
                                         .rule_               = st::call_rule::once,
                                         .input_json_         = R"({"key":"a"})",
                                         .input_digest_       = calls[0].input_digest_,
                                         .started_at_         = rt::utc_now()};
  CHECK_FALSE(test.host_->effects().memoize(again, calls[1].id_).has_value());
  auto memoized = test.host_->effects().memoize(again, calls[0].id_);
  REQUIRE(memoized.has_value());
  CHECK(memoized->state_ == st::call_state::memoized);
  CHECK(memoized->reuses_ == std::optional{calls[0].id_});
  CHECK_FALSE(memoized->input_json_.has_value());
  // The attempt already recorded that position.
  auto duplicate = test.host_->effects().memoize(again, calls[0].id_);
  REQUIRE_FALSE(duplicate.has_value());
  CHECK(duplicate.error().code() == st::error_code::conflict);
}

TEST_CASE("effect settings come from the start, and a request key covers them", "[runtime][effects]") {
  harness test;
  auto    start = [&](rt::run_effects effects) {
    return rt::start_script_run(*test.host_, rt::script_start{.source_      = "workflow.complete('{}')",
                                                              .name_        = "keyed",
                                                              .principal_   = "local",
                                                              .request_key_ = "same",
                                                              .effects_     = effects});
  };
  auto first = start({.capture_ = st::effect_capture::metadata, .retention_ = std::chrono::hours{24}});
  REQUIRE(first.has_value());
  auto settings = test.host_->effects().settings(first->id_).value();
  CHECK(settings.capture_ == st::effect_capture::metadata);
  CHECK(settings.retention_ == std::optional{std::chrono::milliseconds{std::chrono::hours{24}}});
  CHECK(start({.capture_ = st::effect_capture::metadata, .retention_ = std::chrono::hours{24}})->id_ == first->id_);
  auto other = start({});
  REQUIRE_FALSE(other.has_value());
  CHECK(other.error().code() == rt::error_code::conflict);

  CHECK(rt::parse_effects_json(R"({"capture":"metadata","retention_ms":5,"unclear":"fail","park_timeout_ms":7})")->unclear_ ==
        st::unclear_call::fail);
  CHECK_FALSE(rt::parse_effects_json(R"({"capture":"some"})").has_value());
  CHECK_FALSE(rt::parse_effects_json(R"({"retention_ms":0})").has_value());
  CHECK_FALSE(rt::parse_effects_json(R"({"other":1})").has_value());
  CHECK_FALSE(rt::parse_effects_json("[]").has_value());
}

TEST_CASE("a child run holds its parent's effect settings", "[runtime][effects][children]") {
  harness    test;
  auto const parents_settings = rt::run_effects{.capture_ = st::effect_capture::metadata, .unclear_ = st::unclear_call::fail};
  auto       parent           = rt::start_script_run(
      *test.host_,
      rt::script_start{.source_ = "workflow.complete('{}')", .name_ = "p", .principal_ = "local", .effects_ = parents_settings});
  REQUIRE(parent.has_value());
  auto const child = [&](std::optional<st::effect_settings> effects, std::string key) {
    auto const id = test.host_->new_identifier();
    return test.host_->workflows().create_run(st::new_workflow_run{.id_                    = id,
                                                                   .definition_id_         = parent->definition_id_,
                                                                   .parent_run_id_         = parent->id_,
                                                                   .root_run_id_           = std::nullopt,
                                                                   .continued_from_run_id_ = std::nullopt,
                                                                   .history_generation_    = 0,
                                                                   .parent_command_key_    = std::move(key),
                                                                   .input_json_            = "{}",
                                                                   .policy_snapshot_json_  = "{}",
                                                                   .budget_snapshot_json_  = "{}",
                                                                   .auto_resume_           = true,
                                                                   .event_id_              = test.host_->new_identifier(),
                                                                   .correlation_id_        = id,
                                                                   .started_payload_json_  = "{}",
                                                                   .created_at_            = rt::utc_now(),
                                                                   .grants_                = std::nullopt,
                                                                   .effects_               = std::move(effects)});
  };
  auto const expected  = st::effect_settings{.capture_ = st::effect_capture::metadata, .unclear_ = st::unclear_call::fail};
  auto       inherited = child(std::nullopt, "inherited");
  REQUIRE(inherited.has_value());
  CHECK(test.host_->effects().settings(inherited->id_).value() == expected);
  CHECK(child(expected, "same").has_value());
  auto other = child(st::effect_settings{}, "other");
  REQUIRE_FALSE(other.has_value());
  CHECK(other.error().code() == st::error_code::invalid_data);
}
