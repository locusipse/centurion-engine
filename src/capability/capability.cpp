/// @file
/// @brief Implements the capability registry and the grant check.
module centurion.engine.capability;

import std;
import centurion.engine.async;
import centurion.engine.crypto;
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

namespace {

// Runs @p work against the store on @p store, or here when it is null, and comes back to the caller's executor.
template <typename Work> auto on_store(async::executor* store, Work work) -> async::task<std::invoke_result_t<Work&>> {
  if (store == nullptr) {
    co_return work();
  }
  co_await async::resume_on(*store);
  auto result = work();
  co_await async::reschedule();
  co_return result;
}

} // namespace

auto failure_json(capability_failure const& failure) -> std::string {
  auto out = json::writer{};
  out.begin_object()
      .key("code")
      .value(std::string_view{failure.code_})
      .key("message")
      .value(std::string_view{failure.message_})
      .key("retryable")
      .value(failure.retryable_)
      .end_object();
  return out.finish().value_or(R"({"code":"internal","message":"","retryable":false})");
}

attempt_calls::attempt_calls(registry const& capabilities, store::effect_repository& effects, attempt_scope scope,
                             clock_source clock)
    : _capabilities(&capabilities), _effects(&effects), _scope(std::move(scope)), _clock(std::move(clock)) {
}

auto attempt_calls::next_position() const noexcept -> std::uint64_t {
  return _next_position;
}

auto attempt_calls::scope() const noexcept -> attempt_scope const& {
  return _scope;
}

auto attempt_calls::call(std::string name, json::value input) -> async::task<call_outcome> {
  auto const granted = std::ranges::find(_scope.grants_, name, &store::capability_grant::capability_);
  if (granted == _scope.grants_.end()) {
    co_return std::unexpected(capability_failure{
        .code_ = "capability_not_granted", .message_ = std::format("the run holds no grant for {}", name), .retryable_ = false});
  }
  auto implementation = _capabilities->find(name);
  if (!implementation) {
    co_return std::unexpected(capability_failure{.code_      = "capability_unavailable",
                                                 .message_   = std::format("no capability {} is registered here", name),
                                                 .retryable_ = false});
  }
  auto limits = json::document::parse(granted->limits_json_);
  if (!limits) {
    co_return std::unexpected(capability_failure{.code_      = "invalid_grant",
                                                 .message_   = std::format("the grant of {} has limits that aren't JSON", name),
                                                 .retryable_ = false});
  }
  auto input_json = json::minify(input);
  if (!input_json) {
    co_return std::unexpected(capability_failure{
        .code_ = "invalid_input", .message_ = std::format("the input to {} isn't JSON", name), .retryable_ = false});
  }
  auto const& descriptor = implementation->descriptor();
  auto const  position   = _next_position;
  auto const  request    = store::capability_call_start{
      .run_id_             = _scope.run_id_,
      .activity_id_        = _scope.activity_id_,
      .attempt_id_         = _scope.attempt_id_,
      .position_           = position,
      .capability_         = name,
      .capability_version_ = descriptor.version_,
      .implementation_     = descriptor.implementation_,
      .rule_               = descriptor.default_ == call_default::once ? store::call_rule::once : store::call_rule::run_again,
      .input_json_         = *input_json,
      .input_digest_       = crypto::sha256_hex(*input_json),
      .started_at_         = _clock(),
  };
  auto started = co_await on_store(_scope.store_executor_, [this, &request] { return _effects->start(request); });
  if (!started) {
    co_return std::unexpected(
        capability_failure{.code_      = "effect_log_unavailable",
                           .message_   = std::format("the call to {} wasn't made: its record couldn't be written: {}", name,
                                                     started.error().message()),
                           .retryable_ = true});
  }
  ++_next_position;
  auto outcome = co_await implementation->call(capability_context{.run_id_       = _scope.run_id_,
                                                                  .activity_id_  = _scope.activity_id_,
                                                                  .attempt_id_   = _scope.attempt_id_,
                                                                  .position_     = position,
                                                                  .cancellation_ = _scope.cancellation_,
                                                                  .deadline_     = _scope.deadline_},
                                               input, limits->root());
  if (outcome) {
    auto       recorded = json::minify(outcome->recorded_.root()).value_or("null");
    auto const value    = json::minify(outcome->value_.root());
    auto const is_value = value && *value == recorded;
    auto const id       = started->id_;
    auto const at       = _clock();
    // If the end can't be written, the call still happened; a retry sees it as unfinished (ADR-0031 §3).
    (void)co_await on_store(_scope.store_executor_,
                            [this, id, &recorded, at, is_value] { return _effects->finish(id, recorded, at, is_value); });
  } else {
    auto       failure = failure_json(outcome.error());
    auto const id      = started->id_;
    auto const at      = _clock();
    (void)co_await on_store(_scope.store_executor_, [this, id, &failure, at] { return _effects->fail(id, failure, at); });
  }
  co_return outcome;
}

} // namespace centurion::engine::capability
