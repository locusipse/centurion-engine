/// @file
/// @brief Reads the per-call retry policy documents `lua-5.5-v7` freezes (ADR-0020).
module centurion.engine.store;

import std;
import centurion.engine.json;

namespace centurion::engine::store {
namespace {

auto milliseconds(json::value const& root, std::string_view key) -> std::optional<std::chrono::milliseconds> {
  auto field = root.at_key(key);
  if (!field)
    return std::nullopt;
  auto number = field->get<std::int64_t>();
  if (!number || *number < 0)
    return std::nullopt;
  return std::chrono::milliseconds{*number};
}

} // namespace

auto parse_call_policy(std::string_view retry_policy_json) -> std::optional<call_policy> {
  auto parsed = json::document::parse(retry_policy_json);
  if (!parsed)
    return std::nullopt;
  auto const root    = parsed->root();
  auto const version = root.at_key("schema_version");
  if (!version || version->get<std::int64_t>().value_or(0) != 2)
    return std::nullopt;

  auto const attempts = root.at_key("max_attempts");
  auto const count    = attempts ? attempts->get<std::int64_t>() : std::unexpected(attempts.error());
  auto const initial  = milliseconds(root, "initial_ms");
  auto const cap      = milliseconds(root, "max_ms");
  auto const backoff  = root.at_key("backoff");
  auto const jitter   = root.at_key("jitter");
  if (!count || *count < 1 || *count > 100 || !initial || !cap || !backoff || !jitter)
    return std::nullopt;
  auto multiplier = backoff->get<double>();
  if (!multiplier) {
    auto whole = backoff->get<std::int64_t>();
    if (!whole)
      return std::nullopt;
    multiplier = static_cast<double>(*whole);
  }
  auto const spread = jitter->get<bool>();
  if (!spread || *multiplier < 1.0 || *multiplier > 10.0)
    return std::nullopt;

  std::vector<std::string> non_retryable;
  if (auto codes = root.at_key("non_retryable")) {
    auto list = codes->get_array();
    if (!list)
      return std::nullopt;
    for (auto const element : *list) {
      auto code = element.get<std::string_view>();
      if (!code)
        return std::nullopt;
      non_retryable.emplace_back(*code);
    }
  }
  return call_policy{
      .max_attempts_    = static_cast<std::uint32_t>(*count),
      .initial_         = *initial,
      .backoff_         = *multiplier,
      .max_             = *cap,
      .jitter_          = *spread,
      .non_retryable_   = std::move(non_retryable),
      .attempt_timeout_ = milliseconds(root, "attempt_timeout_ms"),
      .timeout_         = milliseconds(root, "timeout_ms"),
  };
}

} // namespace centurion::engine::store
