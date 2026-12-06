/// @file
/// @brief Implements the capability registry and the grant check.
module centurion.engine.capability;

import std;
import centurion.engine.async;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::engine::capability {

auto valid_name(std::string_view name) -> bool {
  return !name.empty() && name.size() <= 64U && std::ranges::all_of(name, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
  });
}

auto registry::add(std::shared_ptr<capability> implementation) -> std::expected<void, std::string> {
  if (!implementation) {
    return std::unexpected(std::string{"a capability can't be null"});
  }
  auto const& described = implementation->descriptor();
  if (!valid_name(described.name_)) {
    return std::unexpected(
        std::format("capability '{}': a name is 1 to 64 characters of a-z, 0-9, '_' and '.'", described.name_));
  }
  if (described.version_ == 0U) {
    return std::unexpected(std::format("capability '{}': its version must be greater than zero", described.name_));
  }
  if (described.implementation_.empty()) {
    return std::unexpected(std::format("capability '{}': it must name its implementation", described.name_));
  }
  if (!_by_name.try_emplace(described.name_, std::move(implementation)).second) {
    return std::unexpected(std::format("capability '{}' is registered twice", described.name_));
  }
  return {};
}

auto registry::find(std::string_view name) const -> std::shared_ptr<capability> {
  auto const found = _by_name.find(name);
  return found == _by_name.end() ? nullptr : found->second;
}

auto registry::names() const -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& [name, ignored] : _by_name) {
    out.push_back(name);
  }
  return out;
}

auto call(registry const& capabilities, std::span<const store::capability_grant> grants, std::string name,
          capability_context context, json::value input) -> async::task<call_outcome> {
  auto const granted = std::ranges::find(grants, name, &store::capability_grant::capability_);
  if (granted == grants.end()) {
    co_return std::unexpected(capability_failure{
        .code_ = "capability_not_granted", .message_ = std::format("the run holds no grant for {}", name), .retryable_ = false});
  }
  auto implementation = capabilities.find(name);
  if (!implementation) {
    co_return std::unexpected(capability_failure{.code_      = "capability_unavailable",
                                                 .message_   = std::format("no capability {} is registered here", name),
                                                 .retryable_ = false});
  }
  // The limits stay alive in this frame for as long as the capability uses them.
  auto limits = json::document::parse(granted->limits_json_);
  if (!limits) {
    co_return std::unexpected(capability_failure{.code_      = "invalid_grant",
                                                 .message_   = std::format("the grant of {} has limits that aren't JSON", name),
                                                 .retryable_ = false});
  }
  co_return co_await implementation->call(std::move(context), input, limits->root());
}

} // namespace centurion::engine::capability
