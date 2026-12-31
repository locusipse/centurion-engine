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
                             clock_source clock, value_memory* memory)
    : _capabilities(&capabilities), _effects(&effects), _scope(std::move(scope)), _clock(std::move(clock)), _memory(memory) {
}

auto attempt_calls::next_position() const noexcept -> std::uint64_t {
  return _next_position;
}

auto attempt_calls::scope() const noexcept -> attempt_scope const& {
  return _scope;
}

namespace {

// The refusals every call meets before the effect log: the grant, the registration, the limits and the input.
struct admitted_call {
  std::shared_ptr<capability>    implementation_;
  store::capability_grant const* grant_;
  json::document                 limits_;
  std::string                    input_json_;
};

auto admit(registry const& capabilities, std::vector<store::capability_grant> const& grants, std::string const& name,
           json::value input) -> std::expected<admitted_call, capability_failure> {
  auto const granted = std::ranges::find(grants, name, &store::capability_grant::capability_);
  if (granted == grants.end()) {
    return std::unexpected(capability_failure{
        .code_ = "capability_not_granted", .message_ = std::format("the run holds no grant for {}", name), .retryable_ = false});
  }
  auto implementation = capabilities.find(name);
  if (!implementation) {
    return std::unexpected(capability_failure{.code_      = "capability_unavailable",
                                              .message_   = std::format("no capability {} is registered here", name),
                                              .retryable_ = false});
  }
  auto limits = json::document::parse(granted->limits_json_);
  if (!limits) {
    return std::unexpected(capability_failure{.code_      = "invalid_grant",
                                              .message_   = std::format("the grant of {} has limits that aren't JSON", name),
                                              .retryable_ = false});
  }
  auto input_json = json::minify(input);
  if (!input_json) {
    return std::unexpected(capability_failure{
        .code_ = "invalid_input", .message_ = std::format("the input to {} isn't JSON", name), .retryable_ = false});
  }
  return admitted_call{.implementation_ = std::move(implementation),
                       .grant_          = std::addressof(*granted),
                       .limits_         = std::move(*limits),
                       .input_json_     = std::move(*input_json)};
}

auto log_unavailable(std::string_view name, std::string_view why) -> capability_failure {
  return capability_failure{.code_    = "effect_log_unavailable",
                            .message_ = std::format("the call to {} wasn't made: its record couldn't be written: {}", name, why),
                            .retryable_ = true};
}

auto value_outcome(std::string_view value_json) -> call_outcome {
  auto value    = json::document::parse(value_json);
  auto recorded = json::document::parse(value_json);
  if (!value || !recorded) {
    return std::unexpected(
        capability_failure{.code_ = "invalid_output", .message_ = "a recorded value isn't JSON", .retryable_ = false});
  }
  return capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
}

} // namespace

value_memory::value_memory(std::size_t limit) : _limit(limit) {
}

auto value_memory::remember(std::int64_t call_id, std::string value_json) -> void {
  std::scoped_lock lock(_mutex);
  if (value_json.size() > _limit || _values.contains(call_id)) {
    return;
  }
  _bytes += value_json.size();
  _values.emplace(call_id, std::move(value_json));
  _order.push_back(call_id);
  while (_bytes > _limit && !_order.empty()) {
    auto const oldest = _order.front();
    _order.pop_front();
    if (auto found = _values.find(oldest); found != _values.end()) {
      _bytes -= found->second.size();
      _values.erase(found);
    }
  }
}

auto value_memory::recall(std::int64_t call_id) const -> std::optional<std::string> {
  std::scoped_lock lock(_mutex);
  if (auto found = _values.find(call_id); found != _values.end()) {
    return found->second;
  }
  return std::nullopt;
}

auto attempt_calls::load_earlier() -> async::task<std::optional<capability_failure>> {
  if (_earlier && _settings) {
    co_return std::nullopt;
  }
  auto earlier = co_await on_store(_scope.store_executor_,
                                   [this] { return _effects->earlier_calls(_scope.activity_id_, _scope.attempt_id_); });
  if (!earlier) {
    co_return log_unavailable("this capability", earlier.error().message());
  }
  auto settings = co_await on_store(_scope.store_executor_, [this] { return _effects->settings(_scope.run_id_); });
  if (!settings) {
    co_return log_unavailable("this capability", settings.error().message());
  }
  _earlier  = std::move(*earlier);
  _settings = *settings;
  co_return std::nullopt;
}

auto attempt_calls::settings() -> async::task<std::optional<store::effect_settings>> {
  if (auto failed = co_await load_earlier(); failed) {
    co_return std::nullopt;
  }
  co_return _settings;
}

auto attempt_calls::call(std::string name, json::value input, call_options options) -> async::task<call_outcome> {
  auto admitted = admit(*_capabilities, _scope.grants_, name, input);
  if (!admitted) {
    co_return std::unexpected(std::move(admitted.error()));
  }
  if (auto failed = co_await load_earlier(); failed) {
    co_return std::unexpected(std::move(*failed));
  }
  auto const& descriptor = admitted->implementation_->descriptor();
  auto const  position   = _next_position;
  auto const  digest     = crypto::sha256_hex(admitted->input_json_);
  auto const  once       = options.rule_.value_or(descriptor.default_) == call_default::once;
  auto const  request    = store::capability_call_start{
      .run_id_             = _scope.run_id_,
      .activity_id_        = _scope.activity_id_,
      .attempt_id_         = _scope.attempt_id_,
      .position_           = position,
      .capability_         = name,
      .capability_version_ = descriptor.version_,
      .implementation_     = admitted->implementation_->implementation_of(input),
      .rule_               = once             ? store::call_rule::once
                             : options.fresh_ ? store::call_rule::fresh
                                              : store::call_rule::run_again,
      .input_json_         = admitted->input_json_,
      .input_digest_       = digest,
      .started_at_         = _clock(),
  };

  // What earlier attempts did at this position, with this input.
  auto const same_call = [&](store::capability_call const& row) {
    return row.position_ == position && row.capability_ == name && row.input_digest_ == digest;
  };
  auto const original = [&](store::capability_call const& row) -> store::capability_call const* {
    if (row.state_ != store::call_state::memoized) {
      return std::addressof(row);
    }
    auto const found = std::ranges::find(*_earlier, row.reuses_, &store::capability_call::id_);
    return found == _earlier->end() ? nullptr : std::addressof(*found);
  };
  store::capability_call const* finished = nullptr;
  bool                          started  = false;
  for (auto const& row : *_earlier) {
    if (!same_call(row)) {
      continue;
    }
    if (row.state_ == store::call_state::finished || row.state_ == store::call_state::memoized) {
      if (auto const* first = original(row); first != nullptr && first->state_ == store::call_state::finished) {
        finished = first;
      }
    } else if (row.state_ == store::call_state::started) {
      started = true;
    }
  }
  auto const unclear = [&] {
    return capability_failure{
        .code_      = "outcome_unclear",
        .message_   = std::format("an earlier attempt started {} at call {} and recorded no result", name, position),
        .retryable_ = false,
        .unclear_   = options.unclear_.value_or(_settings->unclear_),
    };
  };

  // Rule 1: a finished call is reused, unless the call is fresh.
  if (finished != nullptr && !options.fresh_) {
    auto value = _memory != nullptr ? _memory->recall(finished->id_) : std::nullopt;
    if (!value && finished->output_is_value_ && finished->output_json_) {
      value = finished->output_json_;
    }
    if (value) {
      auto const reuses = finished->id_;
      auto       memoized =
          co_await on_store(_scope.store_executor_, [this, &request, reuses] { return _effects->memoize(request, reuses); });
      if (!memoized) {
        co_return std::unexpected(log_unavailable(name, memoized.error().message()));
      }
      ++_next_position;
      co_return value_outcome(*value);
    }
    // Its value is gone: a run-again call runs again; a once call is never repeated blindly.
    if (once && !options.checked_) {
      co_return std::unexpected(unclear());
    }
  } else if (finished == nullptr && started && once && !options.checked_) {
    // Rule 4: a once call an earlier attempt started and never settled.
    co_return std::unexpected(unclear());
  }

  // An attempt that was told to stop starts nothing more. This says nothing of a call already under way.
  if (_scope.cancellation_.stop_requested()) {
    co_return std::unexpected(capability_failure{.code_      = "attempt_stopped",
                                                 .message_   = std::format("the attempt was stopped: {} was not called", name),
                                                 .retryable_ = true});
  }

  // Rules 2 and 3, and a first call: call the capability.
  auto opened = co_await on_store(_scope.store_executor_, [this, &request] { return _effects->start(request); });
  if (!opened) {
    co_return std::unexpected(log_unavailable(name, opened.error().message()));
  }
  ++_next_position;
  auto outcome = co_await admitted->implementation_->call(capability_context{.run_id_        = _scope.run_id_,
                                                                             .root_run_id_   = _scope.root_run_id_,
                                                                             .caller_        = _scope.caller_,
                                                                             .granted_by_    = _scope.granted_by_,
                                                                             .activity_id_   = _scope.activity_id_,
                                                                             .activity_type_ = _scope.activity_type_,
                                                                             .attempt_id_    = _scope.attempt_id_,
                                                                             .position_      = position,
                                                                             .cancellation_  = _scope.cancellation_,
                                                                             .deadline_      = _scope.deadline_},
                                                          input, admitted->limits_.root());
  if (outcome) {
    auto       recorded = json::minify(outcome->recorded_.root()).value_or("null");
    auto       value    = json::minify(outcome->value_.root());
    auto const is_value = value && *value == recorded;
    auto const id       = opened->id_;
    auto const at       = _clock();
    // If the end can't be written, the call still happened; a retry sees it as unfinished.
    auto settled = co_await on_store(
        _scope.store_executor_, [this, id, &recorded, at, is_value] { return _effects->finish(id, recorded, at, is_value); });
    auto const kept = settled && settled->output_is_value_ && settled->output_json_.has_value();
    if (settled && !kept && _memory != nullptr && value) {
      _memory->remember(id, std::move(*value));
    }
  } else {
    auto       failure = failure_json(outcome.error());
    auto const id      = opened->id_;
    auto const at      = _clock();
    (void)co_await on_store(_scope.store_executor_, [this, id, &failure, at] { return _effects->fail(id, failure, at); });
  }
  co_return outcome;
}

auto attempt_calls::record_checked(std::string name, json::value input, json::value value) -> async::task<call_outcome> {
  auto admitted = admit(*_capabilities, _scope.grants_, name, input);
  if (!admitted) {
    co_return std::unexpected(std::move(admitted.error()));
  }
  auto value_json = json::minify(value);
  if (!value_json) {
    co_return std::unexpected(capability_failure{
        .code_ = "invalid_input", .message_ = std::format("the checked value of {} isn't JSON", name), .retryable_ = false});
  }
  auto const& descriptor = admitted->implementation_->descriptor();
  auto const  request    = store::capability_call_start{
      .run_id_             = _scope.run_id_,
      .activity_id_        = _scope.activity_id_,
      .attempt_id_         = _scope.attempt_id_,
      .position_           = _next_position,
      .capability_         = name,
      .capability_version_ = descriptor.version_,
      .implementation_     = admitted->implementation_->implementation_of(input),
      .rule_               = store::call_rule::once,
      .input_json_         = admitted->input_json_,
      .input_digest_       = crypto::sha256_hex(admitted->input_json_),
      .started_at_         = _clock(),
  };
  auto opened = co_await on_store(_scope.store_executor_, [this, &request] { return _effects->start(request); });
  if (!opened) {
    co_return std::unexpected(log_unavailable(name, opened.error().message()));
  }
  ++_next_position;
  auto const id      = opened->id_;
  auto const at      = _clock();
  auto       settled = co_await on_store(_scope.store_executor_,
                                         [this, id, &value_json, at] { return _effects->finish(id, *value_json, at, true); });
  if (settled && !(settled->output_is_value_ && settled->output_json_) && _memory != nullptr) {
    _memory->remember(id, *value_json);
  }
  co_return value_outcome(*value_json);
}

} // namespace centurion::engine::capability
