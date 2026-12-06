// Verifies the capability registry and the grant check (ADR-0030): a call needs the run's grant, reaches the
// capability with that grant's limits, and a substitute answers under the same name.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.store;
import std;

namespace {

namespace cap   = centurion::engine::capability;
namespace json  = centurion::engine::json;
namespace store = centurion::engine::store;

// A key-value lookup whose grant limits which keys it may read, as {"keys": [...]}.
class lookup final : public cap::capability {
  cap::capability_descriptor _descriptor;

public:
  int calls_{};

  explicit lookup(std::string implementation = "real")
      : _descriptor{.name_                 = "kv.lookup",
                    .version_              = 1,
                    .input_schema_digest_  = "in",
                    .output_schema_digest_ = "out",
                    .limits_schema_digest_ = "limits",
                    .default_              = cap::call_default::run_again,
                    .implementation_       = std::move(implementation)} {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context context, json::value input, json::value limits)
      -> centurion::engine::async::task<cap::call_outcome> override {
    ++calls_;
    auto const key     = input.at_key("key").value().get<std::string_view>().value();
    auto       allowed = false;
    if (auto keys = limits.at_key("keys"); keys) {
      for (auto const& one : keys->get_array().value()) {
        allowed = allowed || one.get<std::string_view>().value() == key;
      }
    }
    if (!allowed) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "outside_grant", .message_ = "key not granted", .retryable_ = false});
    }
    auto value    = std::format(R"({{"value":"{}:{}","position":{}}})", _descriptor.implementation_, key, context.position_);
    auto recorded = std::format(R"({{"value":"<redacted>","position":{}}})", context.position_);
    co_return cap::capability_result{.value_    = json::document::parse(value).value(),
                                     .recorded_ = json::document::parse(recorded).value()};
  }
};

auto run(cap::registry const& capabilities, std::vector<store::capability_grant> const& grants, std::string name,
         std::string_view input_json) -> std::pair<cap::call_outcome, std::string> {
  auto input = json::document::parse(input_json);
  REQUIRE(input.has_value());
  centurion::engine::async::manual_executor executor;
  centurion::engine::async::task_scope      scope(executor);
  std::optional<cap::call_outcome>          outcome;
  auto                                      consume = [&]() -> centurion::engine::async::task<void> {
    outcome = co_await cap::call(capabilities, grants, std::move(name),
                                 cap::capability_context{.run_id_       = "run",
                                                         .activity_id_  = "activity",
                                                         .attempt_id_   = "attempt",
                                                         .position_     = 2,
                                                         .cancellation_ = {},
                                                         .deadline_     = std::nullopt},
                                 input->root());
  };
  REQUIRE(scope.spawn(consume()));
  CHECK(scope.join().failures_.empty());
  REQUIRE(outcome.has_value());
  auto recorded = std::string{};
  if (*outcome) {
    recorded = json::minify((**outcome).recorded_.root()).value();
  }
  return {std::move(*outcome), std::move(recorded)};
}

auto value_of(cap::call_outcome const& outcome) -> std::string {
  REQUIRE(outcome.has_value());
  return json::minify(outcome->value_.root()).value();
}

} // namespace

TEST_CASE("capability names are short dotted lowercase words (ADR-0030)", "[capability]") {
  CHECK(cap::valid_name("process.exec"));
  CHECK(cap::valid_name("impulsor.host.codex"));
  CHECK_FALSE(cap::valid_name(""));
  CHECK_FALSE(cap::valid_name("Process"));
  CHECK_FALSE(cap::valid_name("fs/read"));
  CHECK_FALSE(cap::valid_name(std::string(65, 'a')));
}

TEST_CASE("the registry holds one capability per name (ADR-0030)", "[capability]") {
  cap::registry capabilities;
  REQUIRE(capabilities.add(std::make_shared<lookup>()).has_value());
  CHECK(capabilities.find("kv.lookup") != nullptr);
  CHECK(capabilities.find("kv.other") == nullptr);
  CHECK(capabilities.names() == std::vector<std::string>{"kv.lookup"});
  auto twice = capabilities.add(std::make_shared<lookup>());
  REQUIRE_FALSE(twice.has_value());
  CHECK(twice.error().find("registered twice") != std::string::npos);
  CHECK_FALSE(capabilities.add(nullptr).has_value());
}

TEST_CASE("a call needs the run's grant, and gets the grant's limits (ADR-0030 §2)", "[capability][grant]") {
  cap::registry capabilities;
  auto          implementation = std::make_shared<lookup>();
  REQUIRE(capabilities.add(implementation).has_value());
  auto const grants = std::vector<store::capability_grant>{{.capability_ = "kv.lookup", .limits_json_ = R"({"keys":["a"]})"}};

  auto [granted, recorded] = run(capabilities, grants, "kv.lookup", R"({"key":"a"})");
  CHECK(value_of(granted) == R"({"value":"real:a","position":2})");
  CHECK(recorded == R"({"value":"<redacted>","position":2})");

  auto [outside, ignored] = run(capabilities, grants, "kv.lookup", R"({"key":"b"})");
  REQUIRE_FALSE(outside.has_value());
  CHECK(outside.error().code_ == "outside_grant");

  auto [ungranted, unused] = run(capabilities, {}, "kv.lookup", R"({"key":"a"})");
  REQUIRE_FALSE(ungranted.has_value());
  CHECK(ungranted.error().code_ == "capability_not_granted");
  CHECK_FALSE(ungranted.error().retryable_);
  CHECK(implementation->calls_ == 2); // the ungranted call never reached it

  auto [unknown, none] = run(capabilities, {{.capability_ = "kv.missing"}}, "kv.missing", "{}");
  REQUIRE_FALSE(unknown.has_value());
  CHECK(unknown.error().code_ == "capability_unavailable");
}

TEST_CASE("a substitute answers under the same name and says so (ADR-0030 §3)", "[capability][substitute]") {
  cap::registry capabilities;
  REQUIRE(capabilities.add(std::make_shared<lookup>("replay")).has_value());
  CHECK(capabilities.find("kv.lookup")->descriptor().implementation_ == "replay");
  auto [answered, recorded] =
      run(capabilities, {{.capability_ = "kv.lookup", .limits_json_ = R"({"keys":["a"]})"}}, "kv.lookup", R"({"key":"a"})");
  CHECK(value_of(answered) == R"({"value":"replay:a","position":2})");
}
