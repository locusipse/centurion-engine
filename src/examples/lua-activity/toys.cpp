/// @file
/// @brief Implements the `lua-activity` example's capabilities and registers its Lua activity.
module;

module centurion.engine.example.lua_activity.toys;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.example.support;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::engine::example::lua_activity {
namespace {

namespace cap = centurion::engine::capability;

auto describe(std::string name) -> cap::capability_descriptor {
  return cap::capability_descriptor{.name_                 = std::move(name),
                                    .version_              = 1,
                                    .input_schema_digest_  = "example",
                                    .output_schema_digest_ = "example",
                                    .limits_schema_digest_ = "example",
                                    .default_              = cap::call_default::run_again,
                                    .implementation_       = "toy"};
}

auto value_of(std::string const& text) -> cap::call_outcome {
  auto value    = json::document::parse(text);
  auto recorded = json::document::parse(text);
  return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
}

class clock_now final : public cap::capability {
  cap::capability_descriptor _descriptor = describe("clock.now");
  std::shared_ptr<counters>  _seen;

public:
  explicit clock_now(std::shared_ptr<counters> seen) : _seen(std::move(seen)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> async::task<cap::call_outcome> override {
    co_return value_of(std::format(R"({{"ms":{}}})", 1000 * ++_seen->clock_));
  }
};

class kv_get final : public cap::capability {
  cap::capability_descriptor _descriptor = describe("kv.get");
  std::shared_ptr<counters>  _seen;
  bool                       _busy_once;

public:
  kv_get(std::shared_ptr<counters> seen, bool busy_once) : _seen(std::move(seen)), _busy_once(busy_once) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value input, json::value limits) -> async::task<cap::call_outcome> override {
    auto const k = ++_seen->kv_;
    if (_busy_once && k == 2) {
      co_return std::unexpected(cap::capability_failure{.code_ = "busy", .message_ = "the store is busy", .retryable_ = true});
    }
    auto const key    = std::string(input.at_key("key").value().get<std::string_view>().value_or(""));
    auto const prefix = limits.at_key("prefix") ? std::string(limits.at_key("prefix")->get<std::string_view>().value_or("")) : "";
    if (!key.starts_with(prefix)) {
      co_return std::unexpected(cap::capability_failure{
          .code_ = "key_not_granted", .message_ = std::format("{} is outside the grant", key), .retryable_ = false});
    }
    static auto const albums =
        std::map<std::string, std::string>{{"album:7", "Beach"}, {"album:42", "Holidays"}, {"album:99", "Family"}};
    auto const found = albums.find(key);
    if (found == albums.end()) {
      co_return std::unexpected(cap::capability_failure{.code_ = "not_found", .message_ = key, .retryable_ = false});
    }
    co_return value_of(std::format(R"({{"value":"{}"}})", found->second));
  }
};

} // namespace

auto capabilities(std::shared_ptr<counters> seen, bool busy_once) -> std::vector<std::shared_ptr<capability::capability>> {
  return {std::make_shared<clock_now>(seen), std::make_shared<kv_get>(seen, busy_once)};
}

auto register_label(extension::registry& registry) -> std::expected<void, extension::error> {
  auto const directory = std::filesystem::path{EXAMPLE_DIR};
  auto       source    = support::read_text(directory / "label.lua");
  auto       format    = support::read_text(directory / "format.lua");
  if (!source || !format) {
    return std::unexpected(extension::error(extension::error_code::invalid_factory, "the example's Lua files can't be read"));
  }
  auto registered = registry.register_lua_activity(
      extension::activity_descriptor{.namespace_               = "example",
                                     .name_                    = "label",
                                     .contract_version_        = 1,
                                     .input_schema_digest_     = std::string(64, '0'),
                                     .result_schema_digest_    = std::string(64, '0'),
                                     .result_nullable_         = false,
                                     .effect_                  = store::activity_effect::idempotent,
                                     .required_capabilities_   = {},
                                     .max_concurrent_attempts_ = 2},
      extension::lua_activity_source{
          .surface_      = "lua-5.5-activity-v1",
          .source_       = std::move(*source),
          .modules_      = {store::definition_module{.name_ = "format", .source_sha256_ = {}, .source_ = std::move(*format)}},
          .memory_bytes_ = 0,
          .instructions_ = 0});
  if (!registered) {
    return registered;
  }
  return registry.authorize("example.label@1", {});
}

auto grants() -> std::vector<store::capability_grant> {
  return {store::capability_grant{.capability_ = "clock.now", .limits_json_ = "{}"},
          store::capability_grant{.capability_ = "kv.get", .limits_json_ = R"({"prefix":"album:"})"}};
}

auto workflow_file() -> std::filesystem::path {
  return std::filesystem::path{EXAMPLE_DIR} / "photos.lua";
}

} // namespace centurion::engine::example::lua_activity
