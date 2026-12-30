/**
 * @file
 * @brief Implements deterministic workflow replay and worker execution.
 *
 * Workers load durable history from `centurion.engine.store`, invoke the selected evaluator, validate emitted commands, and
 * atomically append decisions while using `centurion.engine.notify` only to wake observers.
 * @see centurion.engine.workflow
 * @see centurion.engine.store
 */
module centurion.engine.workflow;

import centurion.engine.async;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.notify;
import centurion.engine.store;
import centurion.engine.telemetry;
import std;

namespace centurion::engine::workflow {
namespace {

constexpr centurion::engine::log::logger workflow_log{"engine.workflow"};

// The workflow worker's logger for records about @p run: they carry the run's span.
auto run_log(const store::workflow_run& run) -> centurion::engine::log::logger {
  return workflow_log.in(telemetry::run_trace(run.root_run_id_, run.id_));
}

auto store_failure(std::string_view context, const store::error& failure) -> std::runtime_error {
  return std::runtime_error(std::format("{}: {}", context, failure.message()));
}

auto liveness_payload(std::span<const liveness_decision> decisions) -> std::string {
  // Emitted by concatenation rather than through a JSON writer, and that is safe for exactly one
  // reason: `validate_result` has already refused any label containing a byte outside
  // `is_permitted_liveness_byte`, which excludes the quote, the backslash, every control byte and
  // all of non-ASCII. Nothing here can need escaping, and the schema's `json_valid(payload_json)`
  // check is the independent confirmation.
  std::string payload = R"json({"decisions":[)json";
  for (std::size_t index = 0; index < decisions.size(); ++index) {
    if (index != 0U) {
      payload += ',';
    }
    payload += std::format(R"json({{"acquire":{},"label":"{}"}})json", decisions[index].acquire_ ? "true" : "false",
                           decisions[index].label_);
  }
  payload += R"json(],"schema_version":1})json";
  return payload;
}

auto liveness_labels_valid(std::span<const liveness_decision> decisions) -> bool {
  return std::ranges::all_of(decisions,
                             [](const liveness_decision& decision) { return is_valid_liveness_label(decision.label_); });
}

auto internal_failure() -> evaluation_result {
  return evaluation_result{
      .status_            = evaluation_status::failed,
      .result_json_       = std::nullopt,
      .error_json_        = R"json({"code":"internal","message":"workflow evaluator failed","retryable":false})json",
      .replayed_commands_ = {},
      .activity_          = std::nullopt,
  };
}

auto lowercase_sha256(std::string_view digest) noexcept -> bool {
  return digest.size() == 64U &&
         std::ranges::all_of(digest, [](char value) { return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f'); });
}

auto valid_item_key(std::string_view key) noexcept -> bool {
  return !key.empty() && key.size() <= 128U && std::ranges::all_of(key, is_permitted_liveness_byte);
}

auto item_requests(const child_group_command& command) -> std::vector<store::child_item_request> {
  std::vector<store::child_item_request> items;
  items.reserve(command.items_.size());
  for (auto const& item : command.items_) {
    items.push_back(store::child_item_request{.item_key_      = item.item_key_,
                                              .workflow_ref_  = item.workflow_ref_,
                                              .definition_id_ = std::nullopt,
                                              .input_json_    = item.input_json_,
                                              .refusal_json_  = std::nullopt,
                                              .grant_names_   = item.grant_names_});
  }
  return items;
}

// A new group as the store will record it: a command key, 1 to 10,000 items with unique, well-formed keys and
// non-empty references, a concurrency of 1 to 256, and the digest its items produce. An evaluator this layer
// didn't write can't commit a group whose digest a replay would never reproduce.
auto valid_children(const child_group_command& command) -> bool {
  if (command.command_key_.empty() || command.items_.empty() || command.items_.size() > 10'000U || command.concurrency_ == 0U ||
      command.concurrency_ > 256U || !lowercase_sha256(command.group_digest_))
    return false;
  std::set<std::string_view> keys;
  for (auto const& item : command.items_) {
    if (!valid_item_key(item.item_key_) || item.workflow_ref_.empty() || item.workflow_ref_.size() > 256U ||
        item.input_json_.empty() || !keys.insert(item.item_key_).second)
      return false;
  }
  auto const items = item_requests(command);
  return store::child_group_digest(items) == command.group_digest_;
}

auto valid_detached(const detached_start_command& command) -> bool {
  return !command.command_key_.empty() && !command.workflow_ref_.empty() && command.workflow_ref_.size() <= 256U &&
         !command.input_json_.empty() && lowercase_sha256(command.input_sha256_);
}

auto validate_result(evaluation_result result) -> evaluation_result {
  // Refused here rather than trusted from the evaluator. `centurion.engine.lua` already bounds the label at
  // acquisition, but this layer is what commits it to durable history and what renders it into a log
  // line, and it accepts evaluators it did not write. A label that reached the journal unchecked
  // would be an injection into `payload_json_` that no downstream reader could undo.
  if (!liveness_labels_valid(result.liveness_decisions_) || !liveness_labels_valid(result.replayed_liveness_)) {
    return internal_failure();
  }
  if (result.signal_) {
    auto const& command = *result.signal_;
    if (result.status_ == evaluation_status::receive_signal && !result.timer_ && !result.result_json_ && !result.error_json_ &&
        !result.activity_ && !result.interaction_ && !result.children_ && !result.detached_start_ &&
        !command.command_key_.empty() && command.command_key_.size() <= 256U && !command.name_.empty() &&
        command.name_.size() <= 128U &&
        (!command.timeout_ms_ || (*command.timeout_ms_ >= 0 && *command.timeout_ms_ <= 2'592'000'000)))
      return result;
    return internal_failure();
  }
  if (result.status_ == evaluation_status::receive_signal)
    return internal_failure();
  if (result.timer_) {
    if (result.status_ == evaluation_status::sleep && !result.result_json_ && !result.error_json_ && !result.activity_ &&
        !result.interaction_ && !result.children_ && !result.detached_start_ && !result.timer_->command_key_.empty() &&
        result.timer_->command_key_.size() <= 256U && result.timer_->requested_ms_ >= 0)
      return result;
    return internal_failure();
  }
  if (result.status_ == evaluation_status::sleep)
    return internal_failure();
  if (result.children_ || result.detached_start_) {
    if (!result.result_json_ && !result.error_json_ && !result.activity_ && !result.interaction_ &&
        ((result.status_ == evaluation_status::start_children && result.children_ && !result.detached_start_ &&
          valid_children(*result.children_)) ||
         (result.status_ == evaluation_status::start_detached && result.detached_start_ && !result.children_ &&
          valid_detached(*result.detached_start_))))
      return result;
    return internal_failure();
  }
  if (result.status_ == evaluation_status::completed && result.result_json_ && !result.result_json_->empty() &&
      !result.error_json_ && !result.activity_ && !result.interaction_) {
    return result;
  }
  if (result.status_ == evaluation_status::failed && result.error_json_ && !result.error_json_->empty() && !result.result_json_ &&
      !result.activity_ && !result.interaction_) {
    return result;
  }
  if (result.status_ == evaluation_status::schedule_activity && result.activity_ && !result.result_json_ && !result.error_json_ &&
      !result.activity_->command_key_.empty() && !result.activity_->activity_type_.empty() &&
      !result.activity_->input_json_.empty() && result.activity_->input_sha256_.size() == 64U &&
      std::ranges::all_of(result.activity_->input_sha256_,
                          [](char value) { return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f'); }) &&
      !result.activity_->reconciliation_policy_json_.empty() && !result.activity_->late_result_policy_json_.empty() &&
      !result.activity_->retry_policy_json_.empty()) {
    return result;
  }
  if (result.status_ == evaluation_status::request_interaction && result.interaction_ && !result.result_json_ &&
      !result.error_json_ && !result.activity_ && !result.interaction_->command_key_.empty() &&
      result.interaction_->interaction_version_ == 1U && !result.interaction_->prompt_.empty() &&
      !result.interaction_->spec_json_.empty() && result.interaction_->spec_sha256_.size() == 64U) {
    return result;
  }
  if (result.status_ == evaluation_status::waiting_interaction && !result.interaction_ && !result.result_json_ &&
      !result.error_json_ && !result.activity_) {
    return result;
  }
  return internal_failure();
}

auto command_matches(const activity_command& command, const store::activity& recorded) -> bool {
  return command.command_key_ == recorded.command_key_ && command.activity_type_ == recorded.activity_type_ &&
         command.effect_ == recorded.effect_ && command.idempotency_key_ == recorded.idempotency_key_ &&
         command.reconciliation_policy_json_ == recorded.reconciliation_policy_json_ &&
         command.late_result_policy_json_ == recorded.late_result_policy_json_ && command.input_json_ == recorded.input_json_ &&
         command.input_sha256_ == recorded.input_sha256_ && command.retry_policy_json_ == recorded.retry_policy_json_ &&
         // A v7 call's deadline is derived from its policy when scheduled, so only a command that sets one
         // compares it; the policy document itself is compared above.
         (!command.timeout_at_ || command.timeout_at_ == recorded.timeout_at_) && command.contract_id_ == recorded.contract_id_;
}

auto load_activities(std::span<const store::workflow_event> history, store::activity_repository& repository)
    -> std::expected<std::vector<store::activity>, store::error> {
  std::vector<store::activity> activities;
  for (const auto& event : history) {
    if (event.event_type_ != "activity.scheduled") {
      continue;
    }
    if (!event.activity_id_) {
      return std::unexpected(
          store::error(store::error_code::invalid_data, "activity.scheduled history event has no durable activity identity"));
    }
    auto recorded = repository.find(*event.activity_id_);
    if (!recorded) {
      return std::unexpected(std::move(recorded.error()));
    }
    if (!*recorded) {
      return std::unexpected(
          store::error(store::error_code::not_found, "activity.scheduled history references a missing activity"));
    }
    activities.push_back(std::move(**recorded));
  }
  return activities;
}

auto load_interactions(std::span<const store::workflow_event> history, store::interaction_repository& repository)
    -> std::expected<std::vector<store::interaction>, store::error> {
  std::vector<store::interaction> interactions;
  for (const auto& event : history) {
    // The question of a held start is the host's, asked before the script ran.
    if (event.event_type_ != "interaction.requested" || event.command_key_ == store::held_start_command_key)
      continue;
    if (!event.interaction_id_)
      return std::unexpected(store::error(store::error_code::invalid_data,
                                          "interaction.requested history event has no durable interaction identity"));
    auto recorded = repository.get(*event.interaction_id_);
    if (!recorded)
      return std::unexpected(std::move(recorded.error()));
    if (!*recorded)
      return std::unexpected(
          store::error(store::error_code::not_found, "interaction.requested history references a missing interaction"));
    interactions.push_back(std::move(**recorded));
  }
  return interactions;
}

struct recorded_children {
  std::vector<recorded_child_group>    groups_;
  std::vector<recorded_detached_start> starts_;
  std::vector<recorded_timer>          timers_;
  std::vector<recorded_signal>         signals_;
};

// One integer member of a timer event's payload.
auto timer_integer(const json::document& payload, std::string_view key) -> std::optional<std::int64_t> {
  auto field = payload.at_key(key);
  if (!field)
    return std::nullopt;
  auto value = field->get<std::int64_t>();
  if (!value)
    return std::nullopt;
  return *value;
}

auto optional_string(const json::document& payload, std::string_view key)
    -> std::expected<std::optional<std::string>, store::error> {
  auto field = payload.at_key(key);
  if (!field || field->type() == json::value_type::null)
    return std::optional<std::string>{};
  auto text = field->get<std::string_view>();
  if (!text)
    return std::unexpected(store::error(store::error_code::invalid_data, std::format("child.started {} is not a string", key)));
  return std::optional{std::string(*text)};
}

// The child groups and detached starts a run's history records, in order, with what each group's outcome includes.
auto load_children(std::span<const store::workflow_event> history, const store::workflow_repository& workflows)
    -> std::expected<recorded_children, store::error> {
  recorded_children recorded;
  for (const auto& event : history) {
    if (event.event_type_ == "children.requested") {
      if (!event.command_key_)
        return std::unexpected(store::error(store::error_code::invalid_data, "children.requested has no command key"));
      auto group = workflows.child_group(event.run_id_, *event.command_key_);
      if (!group)
        return std::unexpected(std::move(group.error()));
      if (!*group)
        return std::unexpected(store::error(store::error_code::not_found, "children.requested references a missing group"));
      auto settled = workflows.settled_children(event.run_id_, *event.command_key_);
      if (!settled)
        return std::unexpected(std::move(settled.error()));
      recorded.groups_.push_back(recorded_child_group{.group_ = std::move(**group), .settled_ = std::move(*settled)});
    } else if (event.event_type_ == "child.started") {
      auto payload = json::document::parse(event.payload_json_);
      if (!payload || !event.command_key_)
        return std::unexpected(store::error(store::error_code::invalid_data, "child.started payload is malformed"));
      auto workflow = optional_string(*payload, "workflow");
      auto digest   = optional_string(*payload, "input_sha256");
      auto run_id   = optional_string(*payload, "run_id");
      if (!workflow || !digest || !run_id || !*workflow || !*digest)
        return std::unexpected(store::error(store::error_code::invalid_data, "child.started payload is malformed"));
      std::optional<std::string> refusal;
      if (auto field = payload->at_key("refusal"); field && field->type() != json::value_type::null) {
        auto text = json::minify(*field);
        if (!text)
          return std::unexpected(store::error(store::error_code::invalid_data, "child.started refusal is malformed"));
        refusal = std::move(*text);
      }
      recorded.starts_.push_back(recorded_detached_start{.command_key_  = *event.command_key_,
                                                         .workflow_ref_ = std::move(**workflow),
                                                         .input_sha256_ = std::move(**digest),
                                                         .run_id_       = std::move(*run_id),
                                                         .refusal_json_ = std::move(refusal)});
    } else if (event.event_type_ == "timer.scheduled") {
      auto payload = json::document::parse(event.payload_json_);
      if (!payload || !event.command_key_)
        return std::unexpected(store::error(store::error_code::invalid_data, "timer.scheduled payload is malformed"));
      auto kind = optional_string(*payload, "kind");
      if (!kind || !*kind || (**kind != "sleep" && **kind != "until"))
        return std::unexpected(store::error(store::error_code::invalid_data, "timer.scheduled kind is malformed"));
      const auto timer_kind = **kind == "sleep" ? store::timer_kind::sleep : store::timer_kind::until;
      auto       requested  = timer_integer(*payload, timer_kind == store::timer_kind::sleep ? "duration_ms" : "until_ms");
      if (!requested)
        return std::unexpected(store::error(store::error_code::invalid_data, "timer.scheduled time is malformed"));
      recorded.timers_.push_back(recorded_timer{
          .command_key_ = *event.command_key_, .kind_ = timer_kind, .requested_ms_ = *requested, .fired_at_ = std::nullopt});
    } else if (event.event_type_ == "timer.fired") {
      auto payload = json::document::parse(event.payload_json_);
      if (!payload || !event.command_key_)
        return std::unexpected(store::error(store::error_code::invalid_data, "timer.fired payload is malformed"));
      auto fired_at = timer_integer(*payload, "fired_at");
      auto timer    = std::ranges::find(recorded.timers_, *event.command_key_, &recorded_timer::command_key_);
      if (!fired_at || timer == recorded.timers_.end())
        return std::unexpected(store::error(store::error_code::invalid_data, "timer.fired names no scheduled timer"));
      timer->fired_at_ = *fired_at;
    } else if (event.event_type_ == "signal.requested") {
      auto payload = json::document::parse(event.payload_json_);
      if (!payload || !event.command_key_)
        return std::unexpected(store::error(store::error_code::invalid_data, "signal.requested payload is malformed"));
      auto name = optional_string(*payload, "name");
      if (!name || !*name)
        return std::unexpected(store::error(store::error_code::invalid_data, "signal.requested name is malformed"));
      std::optional<std::int64_t> timeout;
      if (auto field = payload->at_key("timeout_ms"); field && field->type() != json::value_type::null) {
        timeout = timer_integer(*payload, "timeout_ms");
        if (!timeout)
          return std::unexpected(store::error(store::error_code::invalid_data, "signal.requested timeout is malformed"));
      }
      recorded.signals_.push_back(recorded_signal{.command_key_  = *event.command_key_,
                                                  .name_         = std::move(**name),
                                                  .timeout_ms_   = timeout,
                                                  .payload_json_ = std::nullopt});
    } else if (event.event_type_ == "signal.received" || event.event_type_ == "signal.timed_out") {
      auto receive = event.command_key_
                         ? std::ranges::find(recorded.signals_, *event.command_key_, &recorded_signal::command_key_)
                         : recorded.signals_.end();
      if (receive == recorded.signals_.end() || receive->settled_)
        return std::unexpected(
            store::error(store::error_code::invalid_data, std::format("{} names no open receive", event.event_type_)));
      if (event.event_type_ == "signal.received") {
        auto payload = json::document::parse(event.payload_json_);
        if (!payload)
          return std::unexpected(store::error(store::error_code::invalid_data, "signal.received payload is malformed"));
        auto field = payload->at_key("payload");
        if (!field)
          return std::unexpected(store::error(store::error_code::invalid_data, "signal.received has no payload"));
        auto text = json::minify(*field);
        if (!text)
          return std::unexpected(store::error(store::error_code::invalid_data, "signal.received payload is malformed"));
        receive->payload_json_ = std::move(*text);
      }
      receive->settled_ = true;
    }
  }
  return recorded;
}

auto children_match(const evaluation_result& result, const recorded_children& recorded) -> bool {
  if (result.replayed_children_.size() != recorded.groups_.size() || result.replayed_starts_.size() != recorded.starts_.size())
    return false;
  for (std::size_t index = 0; index < recorded.groups_.size(); ++index) {
    auto const& command = result.replayed_children_[index];
    auto const& group   = recorded.groups_[index].group_;
    if (command.command_key_ != group.command_key_ || command.group_digest_ != group.group_digest_ ||
        command.on_failure_ != group.on_failure_ || command.concurrency_ != group.concurrency_)
      return false;
  }
  if (result.replayed_timers_.size() != recorded.timers_.size())
    return false;
  for (std::size_t index = 0; index < recorded.timers_.size(); ++index) {
    auto const& command = result.replayed_timers_[index];
    auto const& timer   = recorded.timers_[index];
    if (command.command_key_ != timer.command_key_ || command.kind_ != timer.kind_ ||
        command.requested_ms_ != timer.requested_ms_)
      return false;
  }
  if (result.replayed_signals_.size() != recorded.signals_.size())
    return false;
  for (std::size_t index = 0; index < recorded.signals_.size(); ++index) {
    auto const& command = result.replayed_signals_[index];
    auto const& receive = recorded.signals_[index];
    if (command.command_key_ != receive.command_key_ || command.name_ != receive.name_ ||
        command.timeout_ms_ != receive.timeout_ms_)
      return false;
  }
  for (std::size_t index = 0; index < recorded.starts_.size(); ++index) {
    auto const& command = result.replayed_starts_[index];
    auto const& start   = recorded.starts_[index];
    if (command.command_key_ != start.command_key_ || command.workflow_ref_ != start.workflow_ref_ ||
        command.input_sha256_ != start.input_sha256_)
      return false;
  }
  return true;
}

auto interaction_matches(const interaction_command& command, const store::interaction& recorded) -> bool {
  return command.command_key_ == recorded.command_key_ && command.interaction_version_ == recorded.interaction_version_ &&
         command.type_ == recorded.type_ && command.prompt_ == recorded.prompt_ &&
         command.options_json_ == recorded.options_json_ && command.spec_json_ == recorded.spec_json_ &&
         command.spec_sha256_ == recorded.spec_sha256_ && command.expires_at_ == recorded.expires_at_;
}

auto expected_command_order(std::span<const store::workflow_event> history)
    -> std::expected<std::vector<replayed_command>, store::error> {
  std::vector<replayed_command> order;
  for (const auto& event : history) {
    const auto kind = event.event_type_ == "activity.scheduled"      ? std::optional{command_kind::activity}
                      : event.event_type_ == "interaction.requested" ? std::optional{command_kind::interaction}
                      : event.event_type_ == "children.requested"    ? std::optional{command_kind::children}
                      : event.event_type_ == "child.started"         ? std::optional{command_kind::detached}
                      : event.event_type_ == "timer.scheduled"       ? std::optional{command_kind::timer}
                      : event.event_type_ == "signal.requested"      ? std::optional{command_kind::signal}
                                                                     : std::nullopt;
    if (!kind || (*kind == command_kind::interaction && event.command_key_ == store::held_start_command_key))
      continue;
    if (!event.command_key_)
      return std::unexpected(store::error(store::error_code::invalid_data, "durable command history event has no command key"));
    order.push_back({.kind_ = *kind, .command_key_ = *event.command_key_});
  }
  return order;
}

// Turns a completion whose result breaks the output contract of the run's bundle into a failure, which names the
// field. A run of no bundle, or of a bundle without a manifest, is held to nothing.
auto hold_to_contract(const store::workflow_repository& workflows, std::string_view definition_id, evaluation_result& result)
    -> std::expected<void, store::error> {
  if (result.status_ != evaluation_status::completed || !result.result_json_)
    return {};
  auto manifest = workflows.definition_manifest(definition_id);
  if (!manifest)
    return std::unexpected(std::move(manifest.error()));
  if (!*manifest)
    return {};
  auto broken = check_result(**manifest, *result.result_json_);
  if (!broken)
    return {};
  json::writer out;
  out.begin_object();
  out.key("code").value("output_contract");
  out.key("message").value(std::format("the result breaks the bundle's output contract: {}", *broken));
  out.key("retryable").value(false);
  out.end_object();
  result.status_     = evaluation_status::failed;
  result.error_json_ = out.finish().value_or(R"json({"code":"output_contract","retryable":false})json");
  result.result_json_.reset();
  return {};
}

auto replay_matches(const evaluation_result& result, std::span<const store::activity> activities,
                    std::span<const store::interaction> interactions, std::span<const store::workflow_event> history,
                    std::span<const liveness_decision> journal, const recorded_children& children) -> bool {
  if (!children_match(result, children))
    return false;
  // Checked first, and checked for *exact* equality rather than prefix containment. A replayed hold
  // decision must be reconstructed from history, never re-resolved: a script that acquires a hold on
  // one evaluation and a different one on the next, or that stops acquiring at all, has diverged from
  // the history committed for it, and the run fails as nondeterministic rather than proceeding on a
  // divergent path.
  if (journal.size() != result.replayed_liveness_.size()) {
    return false;
  }
  for (std::size_t index = 0; index < journal.size(); ++index) {
    if (journal[index] != result.replayed_liveness_[index]) {
      return false;
    }
  }
  if (activities.size() != result.replayed_commands_.size()) {
    return false;
  }
  for (std::size_t index = 0; index < activities.size(); ++index) {
    if (!command_matches(result.replayed_commands_[index], activities[index])) {
      return false;
    }
  }
  if (interactions.size() != result.replayed_interactions_.size())
    return false;
  for (std::size_t index = 0; index < interactions.size(); ++index)
    if (!interaction_matches(result.replayed_interactions_[index], interactions[index]))
      return false;
  auto expected_order = expected_command_order(history);
  if (!expected_order)
    return false;
  const auto has_interactions = std::ranges::any_of(
      *expected_order, [](const replayed_command& command) { return command.kind_ == command_kind::interaction; });
  if (has_interactions || !result.command_order_.empty()) {
    if (expected_order->size() != result.command_order_.size())
      return false;
    for (std::size_t index = 0; index < expected_order->size(); ++index)
      if ((*expected_order)[index].kind_ != result.command_order_[index].kind_ ||
          (*expected_order)[index].command_key_ != result.command_order_[index].command_key_)
        return false;
  }
  return true;
}

class execution_completion {
  std::shared_ptr<std::atomic_size_t> _active;
  std::function<void()>               _cleanup;

public:
  execution_completion(std::shared_ptr<std::atomic_size_t> active, std::function<void()> cleanup)
      : _active(std::move(active)), _cleanup(std::move(cleanup)) {
  }

  ~execution_completion() {
    _cleanup();
    _active->fetch_sub(1, std::memory_order_acq_rel);
  }
};

// Whether a claim or admission lost to a commit made since its snapshot was read: an optimistic-sequence
// conflict, or a pause or cancel recorded in between, which the store refuses as `invalid_state`. Either
// way the run is skipped; the next pass's run-control reconciliation settles a controlled run.
auto lost_scan_race(store::workflow_repository& repository, std::string_view run_id, const store::error& failure) -> bool {
  if (failure.code() == store::error_code::conflict)
    return true;
  if (failure.code() != store::error_code::invalid_state)
    return false;
  auto current = repository.run(run_id);
  return current && *current && (**current).control_intent_.has_value();
}

// Hand back a claimed run whose evaluation the scheduler's stop interrupted, or never let start, by the
// transitions startup recovery writes, with reason `scheduler_stopped`: suspended, then runnable if it may resume on
// its own. Fenced on the claim's sequence; a refusal means the run moved or a control intent arrived, and whoever
// moved it owns it. Never fails the stop: on a store error the run stays `running` until the next recovery.
auto return_interrupted_run(store::workflow_repository& repository, const store::workflow_run& claimed,
                            const identifier_source& identifiers, const clock_source& clock,
                            std::string_view reason = "scheduler_stopped") -> bool {
  const auto transition = [&](const store::workflow_run& run, store::run_status target, std::string_view event_type,
                              std::optional<std::string> error_json) {
    return repository.transition_run(store::run_transition{
        .run_id_             = run.id_,
        .expected_status_    = run.status_,
        .expected_sequence_  = run.last_event_sequence_,
        .target_status_      = target,
        .result_json_        = std::nullopt,
        .error_json_         = std::move(error_json),
        .event_id_           = identifiers(),
        .event_type_         = std::string{event_type},
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run.root_run_id_,
        .payload_json_       = std::format(R"json({{"reason":"{}","schema_version":1}})json", reason),
        .created_at_         = clock(),
    });
  };
  const auto refused = [&](std::string_view step, const store::error& failure) {
    if (failure.code() == store::error_code::conflict || failure.code() == store::error_code::invalid_state) {
      run_log(claimed).info("run left as it is: it moved since it was read", {{"run_id", claimed.id_},
                                                                              {"step", step},
                                                                              {"reason", reason},
                                                                              {"error_code", store::code_name(failure.code())},
                                                                              log::field::local("error", failure.message())});
      return;
    }
    run_log(claimed).warn("run not handed back", {{"run_id", claimed.id_},
                                                  {"step", step},
                                                  {"reason", reason},
                                                  {"error_code", store::code_name(failure.code())},
                                                  log::field::local("error", failure.message())});
  };
  auto suspended = transition(
      claimed, store::run_status::suspended, "workflow.suspended",
      std::format(R"json({{"class":"{}","message":"workflow evaluation was interrupted","schema_version":1}})json", reason));
  if (!suspended) {
    refused("suspend", suspended.error());
    return false;
  }
  if (!suspended->auto_resume_)
    return true;
  if (auto resumed = transition(*suspended, store::run_status::runnable, "workflow.resumed", std::nullopt); !resumed)
    refused("resume", resumed.error());
  return true;
}

// The names of the Lua activities the run's own bundle has.
auto bundle_activity_names(store::workflow_repository& workflows, std::string_view run_id)
    -> std::expected<std::vector<std::string>, store::error> {
  auto declared = workflows.bundle_activities(run_id);
  if (!declared) {
    return std::unexpected(std::move(declared.error()));
  }
  std::vector<std::string> names;
  for (auto& activity : *declared) {
    names.push_back(std::move(activity.name_));
  }
  return names;
}

// The names of the slots a run can call.
auto callable_slots(store::workflow_repository& workflows, std::string_view run_id)
    -> std::expected<std::vector<std::string>, store::error> {
  auto usable = workflows.usable_slots(run_id);
  if (!usable) {
    return std::unexpected(std::move(usable.error()));
  }
  auto names = std::vector<std::string>{};
  for (auto& slot : *usable) {
    names.push_back(std::move(slot.code_.name_));
  }
  return names;
}

} // namespace

/// @cond internal
struct workflow_worker::execution_state {
  store::workflow_definition          definition_;
  store::workflow_run                 run_;
  std::vector<store::workflow_event>  history_;
  std::vector<store::activity>        activities_;
  std::vector<store::interaction>     interactions_;
  std::vector<liveness_decision>      liveness_journal_;
  recorded_children                   children_;
  std::vector<std::string>            slots_;
  std::vector<std::string>            bundle_activities_;
  evaluator_registration              registration_;
  std::shared_ptr<std::atomic_size_t> active_;
  std::stop_source                    control_stop_;
  store::timestamp                    lease_expires_at_{}; // Read and renewed on the scheduler's thread.
};
/// @endcond

/// @cond internal
struct workflow_worker::runtime_state {
  std::shared_ptr<std::atomic_size_t>                             active_{std::make_shared<std::atomic_size_t>(0)};
  std::mutex                                                      mutex_;
  std::unordered_map<std::string, std::weak_ptr<execution_state>> executions_;
};
/// @endcond

auto parse_liveness_journal(std::span<const store::workflow_event> history)
    -> std::expected<std::vector<liveness_decision>, error> {
  const auto malformed = [](std::string_view detail) { return std::unexpected(error(error_code::store, std::string(detail))); };
  std::vector<liveness_decision> journal;
  for (const auto& event : history) {
    if (event.event_type_ != liveness_journal_event_type) {
      continue;
    }
    auto document = centurion::engine::json::document::parse(event.payload_json_);
    if (!document) {
      return malformed("liveness journal event payload is not JSON");
    }
    auto decisions =
        document->at_pointer("/decisions").and_then([](centurion::engine::json::value value) { return value.get_array(); });
    if (!decisions) {
      return malformed("liveness journal event has no decision array");
    }
    for (const auto element : *decisions) {
      auto object = element.get_object();
      if (!object) {
        return malformed("liveness journal decision is not an object");
      }
      std::optional<std::string> label;
      std::optional<bool>        acquire;
      for (const auto member : *object) {
        if (member.key_ == "label") {
          if (auto text = member.value_.get<std::string_view>(); text) {
            label.emplace(*text);
          }
        } else if (member.key_ == "acquire") {
          if (auto flag = member.value_.get<bool>(); flag) {
            acquire = *flag;
          }
        }
      }
      // A label that fails validation is refused rather than dropped. The journal is what recovery
      // derives holds from, so an unreadable decision must stop the scan, not quietly become one
      // fewer reason to stay alive.
      if (!label || !acquire || !is_valid_liveness_label(*label)) {
        return malformed("liveness journal decision is malformed");
      }
      journal.push_back(liveness_decision{.label_ = std::move(*label), .acquire_ = *acquire});
    }
  }
  return journal;
}

auto evaluator_registry::register_evaluator(evaluator_registration registration) -> std::expected<void, error> {
  if (registration.engine_version_.empty() || !registration.handler_) {
    return std::unexpected(
        error(error_code::invalid_registration, "workflow evaluator registration requires an engine version and handler"));
  }
  const auto       version = registration.engine_version_;
  std::unique_lock lock(_mutex);
  if (!_registrations.emplace(version, std::move(registration)).second) {
    return std::unexpected(
        error(error_code::duplicate_engine, std::format("workflow engine version {} is already registered", version)));
  }
  return {};
}

auto evaluator_registry::find(std::string_view engine_version) const -> std::optional<evaluator_registration> {
  std::shared_lock lock(_mutex);
  const auto       found = _registrations.find(std::string(engine_version));
  if (found == _registrations.end()) {
    return std::nullopt;
  }
  return found->second;
}

auto evaluator_registry::size() const -> std::size_t {
  std::shared_lock lock(_mutex);
  return _registrations.size();
}

workflow_worker::workflow_worker(store::workflow_repository& repository, store::activity_repository& activities,
                                 evaluator_registry& registry, clock_source clock, identifier_source identifiers,
                                 store::interaction_repository* interactions, workflow_worker_options options)
    : _repository(std::addressof(repository)), _activities(std::addressof(activities)), _interactions(interactions),
      _registry(std::addressof(registry)), _clock(std::move(clock)), _identifiers(std::move(identifiers)),
      _options(std::move(options)), _runtime(std::make_shared<runtime_state>()) {
}

auto workflow_worker::create(store::workflow_repository& repository, store::activity_repository& activities,
                             evaluator_registry& registry, clock_source clock, identifier_source identifiers,
                             store::interaction_repository* interactions, workflow_worker_options options)
    -> std::expected<workflow_worker, error> {
  if (!clock || !identifiers) {
    return std::unexpected(error(error_code::invalid_configuration, "workflow worker requires a clock and ID source"));
  }
  if (options.worker_id_.empty() || options.evaluation_lease_ <= std::chrono::milliseconds::zero()) {
    return std::unexpected(
        error(error_code::invalid_configuration, "workflow worker requires an identity and a positive evaluation lease"));
  }
  return workflow_worker(repository, activities, registry, std::move(clock), std::move(identifiers), interactions,
                         std::move(options));
}

auto workflow_worker::dispatch_one(async::task_scope& scope) -> std::expected<bool, error> {
  auto candidates = _repository->runnable_runs();
  if (!candidates) {
    return std::unexpected(error(error_code::store, std::string(candidates.error().message())));
  }
  for (auto& candidate : *candidates) {
    auto definition = _repository->definition(candidate.definition_id_);
    if (!definition) {
      return std::unexpected(error(error_code::store, std::string(definition.error().message())));
    }
    if (!*definition) {
      return std::unexpected(error(error_code::store, "runnable workflow definition is missing"));
    }
    auto registration = _registry->find((**definition).engine_version_);
    if (!registration) {
      continue;
    }
    auto history = _repository->events(candidate.id_);
    if (!history) {
      return std::unexpected(error(error_code::store, std::string(history.error().message())));
    }
    auto activities = load_activities(*history, *_activities);
    if (!activities) {
      return std::unexpected(error(error_code::store, std::string(activities.error().message())));
    }
    std::vector<store::interaction> interactions;
    if (_interactions) {
      auto loaded = load_interactions(*history, *_interactions);
      if (!loaded)
        return std::unexpected(error(error_code::store, std::string(loaded.error().message())));
      interactions = std::move(*loaded);
    } else if (std::ranges::any_of(
                   *history, [](const store::workflow_event& event) { return event.event_type_ == "interaction.requested"; })) {
      return std::unexpected(
          error(error_code::invalid_configuration, "interaction-capable workflow history requires an interaction repository"));
    }
    auto journal = parse_liveness_journal(*history);
    if (!journal) {
      return std::unexpected(std::move(journal.error()));
    }
    auto children = load_children(*history, *_repository);
    if (!children) {
      return std::unexpected(error(error_code::store, std::string(children.error().message())));
    }
    auto slots = callable_slots(*_repository, candidate.id_);
    if (!slots) {
      return std::unexpected(error(error_code::store, std::string(slots.error().message())));
    }
    auto own_activities = bundle_activity_names(*_repository, candidate.id_);
    if (!own_activities) {
      return std::unexpected(error(error_code::store, std::string(own_activities.error().message())));
    }
    const auto claimed_at = _clock();
    auto       claimed    = _repository->transition_run(store::run_transition{
        .run_id_             = candidate.id_,
        .expected_status_    = store::run_status::runnable,
        .expected_sequence_  = candidate.last_event_sequence_,
        .target_status_      = store::run_status::running,
        .result_json_        = std::nullopt,
        .error_json_         = std::nullopt,
        .event_id_           = _identifiers(),
        .event_type_         = "workflow.running",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = candidate.root_run_id_,
        .payload_json_       = R"json({"reason":"evaluator_dispatch","schema_version":1})json",
        .created_at_         = claimed_at,
        .evaluation_lease_ =
            store::evaluation_lease{.owner_ = _options.worker_id_, .expires_at_ = claimed_at + _options.evaluation_lease_},
    });
    if (!claimed) {
      if (lost_scan_race(*_repository, candidate.id_, claimed.error())) {
        continue;
      }
      return std::unexpected(error(error_code::store, std::string(claimed.error().message())));
    }
    auto state               = std::make_shared<execution_state>(execution_state{
        .definition_        = std::move(**definition),
        .run_               = std::move(*claimed),
        .history_           = std::move(*history),
        .activities_        = std::move(*activities),
        .interactions_      = std::move(interactions),
        .liveness_journal_  = std::move(*journal),
        .children_          = std::move(*children),
        .slots_             = std::move(*slots),
        .bundle_activities_ = std::move(*own_activities),
        .registration_      = std::move(*registration),
        .active_            = _runtime->active_,
        .control_stop_      = {},
    });
    state->lease_expires_at_ = claimed_at + _options.evaluation_lease_;
    {
      std::scoped_lock lock(_runtime->mutex_);
      _runtime->executions_[state->run_.id_] = state;
    }
    state->active_->fetch_add(1, std::memory_order_acq_rel);
    if (!scope.spawn(execute(state))) {
      {
        std::scoped_lock lock(_runtime->mutex_);
        _runtime->executions_.erase(state->run_.id_);
      }
      state->active_->fetch_sub(1, std::memory_order_acq_rel);
      static_cast<void>(return_interrupted_run(*_repository, state->run_, _identifiers, _clock));
      return std::unexpected(error(error_code::scope_stopped, "workflow scope stopped before evaluator dispatch"));
    }
    return true;
  }
  return false;
}

auto workflow_worker::admit_one(const store::workflow_run& snapshot) -> std::expected<bool, error> {
  auto result = _repository->transition_run(store::run_transition{
      .run_id_             = snapshot.id_,
      .expected_status_    = store::run_status::pending,
      .expected_sequence_  = snapshot.last_event_sequence_,
      .target_status_      = store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = _identifiers(),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = snapshot.root_run_id_,
      .payload_json_       = R"json({"reason":"continuous_admission","schema_version":1})json",
      .created_at_         = _clock(),
  });
  if (!result) {
    if (lost_scan_race(*_repository, snapshot.id_, result.error())) {
      // A racing admitter, or a pause or cancel, committed first; that is not an
      // error — return false so the caller can silently skip this run.
      return false;
    }
    return std::unexpected(error(error_code::store, std::string(result.error().message())));
  }
  run_log(snapshot).info("pending run admitted", {{"run_id", snapshot.id_}, {"sequence", result->last_event_sequence_}});
  return true;
}

auto workflow_worker::admit_pending() -> std::expected<std::size_t, error> {
  auto runs = _repository->non_terminal_runs();
  if (!runs) {
    return std::unexpected(error(error_code::store, std::string(runs.error().message())));
  }
  std::size_t admitted = 0;
  for (auto& run : *runs) {
    if (run.status_ != store::run_status::pending) {
      continue;
    }
    auto result = admit_one(run);
    if (!result) {
      return std::unexpected(std::move(result.error()));
    }
    if (*result) {
      ++admitted;
    }
  }
  return admitted;
}

auto workflow_worker::execute(std::shared_ptr<execution_state> state) -> async::task<void> {
  const auto           run_id = state->run_.id_;
  execution_completion completion(state->active_, [runtime = _runtime, run_id] {
    std::scoped_lock lock(runtime->mutex_);
    runtime->executions_.erase(run_id);
  });
  const auto           cancellation = co_await async::current_stop_token();
  std::stop_callback   linked_stop(cancellation, [state] { state->control_stop_.request_stop(); });
  evaluation_result    result;
  try {
    result = co_await state->registration_.handler_(evaluation_context{
        .definition_        = state->definition_,
        .run_               = state->run_,
        .history_           = state->history_,
        .activities_        = state->activities_,
        .interactions_      = state->interactions_,
        .cancellation_      = state->control_stop_.get_token(),
        .liveness_journal_  = state->liveness_journal_,
        .child_groups_      = state->children_.groups_,
        .detached_starts_   = state->children_.starts_,
        .timers_            = state->children_.timers_,
        .signals_           = state->children_.signals_,
        .slots_             = state->slots_,
        .bundle_activities_ = state->bundle_activities_,
    });
    result = validate_result(std::move(result));
  } catch (const std::exception&) {
    // The run fails with `internal_error` in its history; the exception's text is not logged, as it may carry the
    // workflow's data.
    run_log(state->run_).error("workflow evaluation threw", {{"run_id", state->run_.id_}, {"exception", "standard"}});
    result = internal_failure();
  } catch (...) {
    run_log(state->run_).error("workflow evaluation threw", {{"run_id", state->run_.id_}, {"exception", "non_standard"}});
    result = internal_failure();
  }
  if (cancellation.stop_requested() || state->control_stop_.stop_requested()) {
    // The scheduler is stopping (not only this run's pause or cancel, which run control settles): hand the run back.
    if (cancellation.stop_requested())
      static_cast<void>(return_interrupted_run(*_repository, state->run_, _identifiers, _clock));
    co_return;
  }
  // Whether a commit's fence failed because this evaluation lost its run: to run control (a pause or a
  // cancel), or to recovery, which suspends a run it finds `running` and may resume it for another worker to claim.
  // Either way the result is dropped, not thrown: it committed nothing, and whoever holds the run evaluates it again.
  const auto expected_control_race = [this, &state](const store::error& failure) {
    if (failure.code() != store::error_code::conflict && failure.code() != store::error_code::invalid_state)
      return false;
    auto current = _repository->run(state->run_.id_);
    if (!current || !*current)
      return false;
    const auto& run        = **current;
    const auto  controlled = run.control_intent_.has_value() || run.control_generation_ != state->run_.control_generation_ ||
                             run.cancellation_generation_ != state->run_.cancellation_generation_;
    const auto  recovered  = run.status_ != store::run_status::running || run.resume_count_ != state->run_.resume_count_ ||
                             run.suspended_at_ != state->run_.suspended_at_;
    if (recovered && !controlled)
      run_log(run).warn("evaluation dropped: the run was taken back while evaluated here", {{"run_id", run.id_}});
    return controlled || recovered;
  };

  if (!replay_matches(result, state->activities_, state->interactions_, state->history_, state->liveness_journal_,
                      state->children_)) {
    auto nondeterministic = _repository->transition_run(store::run_transition{
        .run_id_            = state->run_.id_,
        .expected_status_   = store::run_status::running,
        .expected_sequence_ = state->run_.last_event_sequence_,
        .target_status_     = store::run_status::nondeterministic,
        .result_json_       = std::nullopt,
        .error_json_  = R"json({"code":"nondeterministic","message":"workflow command history mismatch","retryable":false})json",
        .event_id_    = _identifiers(),
        .event_type_  = "workflow.nondeterministic",
        .command_key_ = std::nullopt,
        .activity_id_ = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = state->run_.root_run_id_,
        .payload_json_       = R"json({"reason":"command_history_mismatch","schema_version":1})json",
        .record_replay_      = true,
        .created_at_         = _clock(),
    });
    if (!nondeterministic) {
      if (expected_control_race(nondeterministic.error()))
        co_return;
      throw store_failure("commit workflow nondeterminism", nondeterministic.error());
    }
    co_return;
  }

  // Committed *before* the outcome, and that order is the whole mechanism. Every outcome except
  // `waiting_interaction` suspends or terminates the run, so a decision recorded afterwards would
  // either never be recorded at all or would land after the suspension the hold exists to span. The
  // append moves `last_event_sequence`, so every optimistic expectation below is re-read from what
  // the append returned rather than from the stale snapshot this evaluation started with.
  if (!result.liveness_decisions_.empty()) {
    auto appended = _repository->append_run_event(store::run_event_append{
        .run_id_            = state->run_.id_,
        .expected_status_   = store::run_status::running,
        .expected_sequence_ = state->run_.last_event_sequence_,
        .event_id_          = _identifiers(),
        .event_type_        = std::string(liveness_journal_event_type),
        .correlation_id_    = state->run_.root_run_id_,
        .payload_json_      = liveness_payload(result.liveness_decisions_),
        .created_at_        = _clock(),
    });
    if (!appended) {
      if (expected_control_race(appended.error()))
        co_return;
      throw store_failure("commit workflow liveness decisions", appended.error());
    }
    state->run_ = std::move(*appended);
    run_log(state->run_)
        .debug("liveness decisions journaled", {{"run_id", state->run_.id_}, {"decisions", result.liveness_decisions_.size()}});
  }

  // A call that asks for a pool or slots it can't have fails the run, as a bad option does.
  if (result.status_ == evaluation_status::schedule_activity) {
    auto refusal = _activities->pool_refusal(state->run_.id_, result.activity_->retry_policy_json_);
    if (!refusal)
      throw store_failure("check a workflow activity's pools", refusal.error());
    if (*refusal) {
      json::writer out;
      out.begin_object();
      out.key("code").value("invalid_argument");
      out.key("message").value(std::format("workflow.activity: {}", **refusal));
      out.key("retryable").value(false);
      out.end_object();
      result.status_     = evaluation_status::failed;
      result.error_json_ = out.finish().value_or(R"json({"code":"invalid_argument","retryable":false})json");
      result.activity_.reset();
    }
  }

  if (result.status_ == evaluation_status::schedule_activity) {
    const auto activity_id = _identifiers();
    auto       scheduled   = _activities->schedule(store::schedule_activity_request{
        .id_                         = activity_id,
        .run_id_                     = state->run_.id_,
        .command_key_                = result.activity_->command_key_,
        .activity_type_              = result.activity_->activity_type_,
        .effect_                     = result.activity_->effect_,
        .idempotency_key_            = result.activity_->idempotency_key_,
        .reconciliation_policy_json_ = result.activity_->reconciliation_policy_json_,
        .late_result_policy_json_    = result.activity_->late_result_policy_json_,
        .input_json_                 = result.activity_->input_json_,
        .input_sha256_               = result.activity_->input_sha256_,
        .retry_policy_json_          = result.activity_->retry_policy_json_,
        .timeout_at_                 = result.activity_->timeout_at_,
        .expected_run_status_        = store::run_status::running,
        .expected_run_sequence_      = state->run_.last_event_sequence_,
        .event_id_                   = _identifiers(),
        .correlation_id_             = state->run_.root_run_id_,
        .event_payload_json_         = std::format(R"json({{"activity_id":"{}","schema_version":1}})json", activity_id),
        .created_at_                 = _clock(),
        .contract_id_                = result.activity_->contract_id_,
    });
    if (!scheduled) {
      if (expected_control_race(scheduled.error()))
        co_return;
      throw store_failure("schedule workflow activity command", scheduled.error());
    }
    co_return;
  }

  if (result.status_ == evaluation_status::request_interaction) {
    if (!_interactions)
      throw std::runtime_error("workflow interaction repository is not configured");
    const auto  interaction_id = _identifiers();
    const auto  requested_at   = _clock();
    const auto& command        = *result.interaction_;
    auto        admitted       = _interactions->admit(store::interaction_admission{
        .value_                       = {.id_                       = interaction_id,
                                         .run_id_                   = state->run_.id_,
                                         .command_key_              = command.command_key_,
                                         .activity_id_              = std::nullopt,
                                         .requester_ref_            = std::nullopt,
                                         .interaction_version_      = command.interaction_version_,
                                         .type_                     = command.type_,
                                         .status_                   = store::interaction_status::pending,
                                         .prompt_                   = command.prompt_,
                                         .options_json_             = command.options_json_,
                                         .spec_json_                = command.spec_json_,
                                         .spec_sha256_              = command.spec_sha256_,
                                         .response_json_            = std::nullopt,
                                         .response_sha256_          = std::nullopt,
                                         .requested_event_sequence_ = state->run_.last_event_sequence_ + 1U,
                                         .terminal_event_sequence_  = std::nullopt,
                                         .requested_at_             = requested_at,
                                         .resolved_at_              = std::nullopt,
                                         .expires_at_               = command.expires_at_},
        .expected_event_sequence_     = state->run_.last_event_sequence_,
        .expected_control_generation_ = state->run_.control_generation_,
        .event_id_                    = _identifiers(),
        .correlation_id_              = state->run_.root_run_id_,
    });
    if (!admitted) {
      if (expected_control_race(admitted.error()))
        co_return;
      throw store_failure("admit workflow interaction command", admitted.error());
    }
    co_return;
  }

  if (result.status_ == evaluation_status::waiting_interaction)
    co_return;

  if (result.status_ == evaluation_status::start_children) {
    auto const& command = *result.children_;
    auto        items   = item_requests(command);
    for (auto& item : items) {
      auto resolved        = resolve_child(state->run_, item.workflow_ref_, item.input_json_, item.grant_names_);
      item.definition_id_  = std::move(resolved.definition_id_);
      item.refusal_json_   = std::move(resolved.refusal_json_);
      item.run_input_json_ = std::move(resolved.input_json_);
    }
    auto requested = _repository->request_children(store::request_children_request{
        .run_id_            = state->run_.id_,
        .expected_sequence_ = state->run_.last_event_sequence_,
        .command_key_       = command.command_key_,
        .on_failure_        = command.on_failure_,
        .concurrency_       = command.concurrency_,
        .items_             = std::move(items),
        .event_id_          = _identifiers(),
        .correlation_id_    = state->run_.root_run_id_,
        .created_at_        = _clock(),
    });
    if (!requested) {
      if (expected_control_race(requested.error()))
        co_return;
      throw store_failure("record workflow child group", requested.error());
    }
    co_return;
  }

  if (result.status_ == evaluation_status::sleep) {
    // A duration runs from when the timer is recorded; an absolute time is taken as asked.
    auto const& command = *result.timer_;
    const auto  now     = _clock();
    const auto  fire_at = command.kind_ == store::timer_kind::sleep
                              ? now + std::chrono::milliseconds(command.requested_ms_)
                              : store::timestamp(std::chrono::milliseconds(command.requested_ms_));
    auto        slept   = _repository->request_timer(store::request_timer_request{
        .run_id_            = state->run_.id_,
        .expected_sequence_ = state->run_.last_event_sequence_,
        .command_key_       = command.command_key_,
        .kind_              = command.kind_,
        .requested_ms_      = command.requested_ms_,
        .fire_at_           = fire_at,
        .timer_id_          = _identifiers(),
        .event_id_          = _identifiers(),
        .correlation_id_    = state->run_.root_run_id_,
        .created_at_        = now,
    });
    if (!slept) {
      if (expected_control_race(slept.error()))
        co_return;
      throw store_failure("record a workflow timer", slept.error());
    }
    co_return;
  }

  if (result.status_ == evaluation_status::receive_signal) {
    // One transaction records the receive and takes a waiting signal, times out a poll, or waits.
    auto const& command  = *result.signal_;
    auto        received = _repository->request_signal(store::request_signal_request{
        .run_id_             = state->run_.id_,
        .expected_sequence_  = state->run_.last_event_sequence_,
        .command_key_        = command.command_key_,
        .name_               = command.name_,
        .timeout_ms_         = command.timeout_ms_,
        .requested_event_id_ = _identifiers(),
        .outcome_event_id_   = _identifiers(),
        .correlation_id_     = state->run_.root_run_id_,
        .created_at_         = _clock(),
    });
    if (!received) {
      if (expected_control_race(received.error()))
        co_return;
      throw store_failure("record a workflow receive", received.error());
    }
    co_return;
  }

  if (result.status_ == evaluation_status::start_detached) {
    auto const& command  = *result.detached_start_;
    auto        resolved = resolve_child(state->run_, command.workflow_ref_, command.input_json_, command.grant_names_);
    auto        started  = _repository->start_detached(store::start_detached_request{
        .run_id_            = state->run_.id_,
        .expected_sequence_ = state->run_.last_event_sequence_,
        .command_key_       = command.command_key_,
        .workflow_ref_      = command.workflow_ref_,
        .input_json_        = command.input_json_,
        .run_input_json_    = std::move(resolved.input_json_),
        .definition_id_     = std::move(resolved.definition_id_),
        .refusal_json_      = std::move(resolved.refusal_json_),
        .child_run_id_      = _identifiers(),
        .child_event_id_    = _identifiers(),
        .event_id_          = _identifiers(),
        .created_at_        = _clock(),
        .grant_names_       = command.grant_names_,
    });
    if (!started) {
      if (expected_control_race(started.error()))
        co_return;
      throw store_failure("start a detached workflow run", started.error());
    }
    co_return;
  }

  // A result that breaks the bundle's output contract fails the run, however it would have ended.
  if (auto broken = hold_to_contract(*_repository, state->run_.definition_id_, result); !broken)
    throw store_failure("check a workflow result against its bundle's contract", broken.error());

  const auto completed = result.status_ == evaluation_status::completed;
  // A run finishes only after its owned children: with any still live, the outcome is recorded as
  // `workflow.closing` and the run waits; the scheduler cancels those children and writes the outcome once they end.
  auto live = _repository->live_children(state->run_.id_);
  if (!live)
    throw store_failure("count a finishing run's live children", live.error());
  if (*live != 0U) {
    auto closed = _repository->close_run(store::close_run_request{
        .run_id_            = state->run_.id_,
        .expected_sequence_ = state->run_.last_event_sequence_,
        .completed_         = completed,
        .result_json_       = completed ? result.result_json_ : std::nullopt,
        .error_json_        = completed ? std::nullopt : result.error_json_,
        .event_id_          = _identifiers(),
        .created_at_        = _clock(),
    });
    if (!closed) {
      if (expected_control_race(closed.error()))
        co_return;
      throw store_failure("close a run with live children", closed.error());
    }
    co_return;
  }
  auto transitioned = _repository->transition_run(store::run_transition{
      .run_id_             = state->run_.id_,
      .expected_status_    = store::run_status::running,
      .expected_sequence_  = state->run_.last_event_sequence_,
      .target_status_      = completed ? store::run_status::completed : store::run_status::failed,
      .result_json_        = result.result_json_,
      .error_json_         = result.error_json_,
      .event_id_           = _identifiers(),
      .event_type_         = completed ? "workflow.completed" : "workflow.failed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = state->run_.root_run_id_,
      .payload_json_       = completed ? std::format(R"json({{"result":{},"schema_version":1}})json", *result.result_json_)
                                       : std::format(R"json({{"error":{},"schema_version":1}})json", *result.error_json_),
      .record_replay_      = true,
      .created_at_         = _clock(),
  });
  if (!transitioned) {
    if (expected_control_race(transitioned.error()))
      co_return;
    throw store_failure("commit workflow evaluation", transitioned.error());
  }
}

auto workflow_worker::resolve_child(const store::workflow_run& parent, std::string_view workflow_ref, std::string_view input_json,
                                    const std::optional<std::vector<std::string>>& grant_names) const -> child_resolution {
  auto const refused = [](std::string_view code, std::string_view message) {
    json::writer out;
    out.begin_object();
    out.key("code").value(code);
    out.key("message").value(message);
    out.key("schema_version").value(std::int64_t{1});
    out.end_object();
    return child_resolution{.definition_id_ = std::nullopt, .refusal_json_ = out.finish().value_or(std::string{"{}"})};
  };
  if (!_options.child_resolver_)
    return refused("not_configured", "this runtime starts no child workflows");
  try {
    auto resolved = _options.child_resolver_(parent, workflow_ref, input_json, grant_names);
    if (resolved.definition_id_.has_value() == resolved.refusal_json_.has_value())
      return refused("internal_error", "the child resolver returned neither a definition nor a refusal");
    if (resolved.refusal_json_ && !json::document::parse(*resolved.refusal_json_))
      return refused("internal_error", "the child resolver returned a refusal that isn't JSON");
    return resolved;
  } catch (...) {
    return refused("internal_error", "the child resolver failed");
  }
}

auto workflow_worker::active() const noexcept -> std::size_t {
  return _runtime->active_->load(std::memory_order_acquire);
}

auto workflow_worker::request_stop(std::string_view run_id) noexcept -> bool {
  std::shared_ptr<execution_state> execution;
  {
    std::scoped_lock lock(_runtime->mutex_);
    const auto       found = _runtime->executions_.find(std::string(run_id));
    if (found == _runtime->executions_.end())
      return false;
    execution = found->second.lock();
    if (!execution) {
      _runtime->executions_.erase(found);
      return false;
    }
  }
  return execution->control_stop_.request_stop();
}

auto workflow_worker::renew_evaluation_leases() -> std::expected<std::size_t, error> {
  std::vector<std::shared_ptr<execution_state>> live;
  {
    std::scoped_lock lock(_runtime->mutex_);
    for (auto const& [id, weak] : _runtime->executions_) {
      if (auto execution = weak.lock()) {
        live.push_back(std::move(execution));
      }
    }
  }
  auto const  now     = _clock();
  auto const  due     = _options.evaluation_lease_ / 3;
  std::size_t renewed = 0;
  for (auto const& execution : live) {
    if (execution->lease_expires_at_ - now > due) {
      continue;
    }
    auto const until = now + _options.evaluation_lease_;
    auto       done  = _repository->renew_evaluation_lease(execution->run_.id_, _options.worker_id_, now, until);
    if (!done) {
      return std::unexpected(error(error_code::store, std::string(done.error().message())));
    }
    if (*done) {
      execution->lease_expires_at_ = until;
      ++renewed;
    } else {
      // Expired or taken back: the evaluation's commit will find the run lost and drop its result. Stop renewing it.
      run_log(execution->run_)
          .warn("evaluation lease not renewed: it expired or was taken back",
                {{"run_id", execution->run_.id_}, {"worker_id", _options.worker_id_}});
      execution->lease_expires_at_ = store::timestamp::max();
    }
  }
  return renewed;
}

auto workflow_worker::recover_expired_evaluations() -> std::expected<std::size_t, error> {
  auto expired = _repository->expired_evaluations(_clock());
  if (!expired) {
    return std::unexpected(error(error_code::store, std::string(expired.error().message())));
  }
  std::size_t handed_back = 0;
  for (auto const& run : *expired) {
    {
      std::scoped_lock lock(_runtime->mutex_);
      if (auto found = _runtime->executions_.find(run.id_); found != _runtime->executions_.end() && !found->second.expired()) {
        continue;
      }
    }
    if (return_interrupted_run(*_repository, run, _identifiers, _clock, "evaluation_lease_expired")) {
      run_log(run).info("run handed back: its evaluation lease expired",
                        {{"run_id", run.id_}, {"worker_id", run.evaluation_owner_.value_or(std::string{})}});
      ++handed_back;
    }
  }
  return handed_back;
}

auto workflow_worker::next_lease_renewal() const -> std::optional<store::timestamp> {
  std::optional<store::timestamp> next;
  std::scoped_lock                lock(_runtime->mutex_);
  for (auto const& [id, weak] : _runtime->executions_) {
    if (auto execution = weak.lock()) {
      auto const due = execution->lease_expires_at_ - _options.evaluation_lease_ / 3;
      if (!next || due < *next) {
        next = due;
      }
    }
  }
  return next;
}

auto workflow_worker::evaluator_drained(std::string_view run_id) noexcept -> bool {
  std::scoped_lock lock(_runtime->mutex_);
  const auto       found = _runtime->executions_.find(std::string(run_id));
  if (found == _runtime->executions_.end())
    return true;
  if (!found->second.expired())
    return false;
  _runtime->executions_.erase(found);
  return true;
}

auto replay(store::workflow_repository& workflows, store::activity_repository& activities,
            store::interaction_repository* interactions, const evaluator_registry& registry, std::string_view run_id,
            std::optional<std::string> source) -> async::task<std::expected<replay_report, error>> {
  auto run = workflows.run(run_id);
  if (!run) {
    co_return std::unexpected(error(error_code::store, std::string(run.error().message())));
  }
  if (!*run) {
    co_return std::unexpected(error(error_code::store, std::format("workflow run {} does not exist", run_id)));
  }
  auto definition = workflows.definition((**run).definition_id_);
  if (!definition || !*definition) {
    co_return std::unexpected(error(error_code::store, "the run's workflow definition is missing"));
  }
  auto registration = registry.find((**definition).engine_version_);
  if (!registration) {
    co_return std::unexpected(error(error_code::invalid_configuration,
                                    std::format("no evaluator serves engine version {}", (**definition).engine_version_)));
  }
  auto history = workflows.events(run_id);
  if (!history) {
    co_return std::unexpected(error(error_code::store, std::string(history.error().message())));
  }
  // A run whose start was never admitted did not run: there is nothing to reproduce, and no evaluation is made.
  auto hold = workflows.start_hold_of(run_id);
  if (!hold) {
    co_return std::unexpected(error(error_code::store, std::string(hold.error().message())));
  }
  if (*hold && (**hold).state_ != store::start_hold_state::admitted) {
    co_return replay_report{.verdict_  = replay_verdict::consistent,
                            .status_   = evaluation_status::waiting_interaction,
                            .detail_   = "the run did not start: its start was not admitted",
                            .commands_ = 0};
  }
  auto recorded_activities = load_activities(*history, activities);
  if (!recorded_activities) {
    co_return std::unexpected(error(error_code::store, std::string(recorded_activities.error().message())));
  }
  std::vector<store::interaction> recorded_interactions;
  if (interactions != nullptr) {
    auto loaded = load_interactions(*history, *interactions);
    if (!loaded) {
      co_return std::unexpected(error(error_code::store, std::string(loaded.error().message())));
    }
    recorded_interactions = std::move(*loaded);
  }
  auto journal = parse_liveness_journal(*history);
  if (!journal) {
    co_return std::unexpected(error(error_code::store, std::string(journal.error().message())));
  }
  auto recorded_children = load_children(*history, workflows);
  if (!recorded_children) {
    co_return std::unexpected(error(error_code::store, std::string(recorded_children.error().message())));
  }
  auto slots = callable_slots(workflows, (**run).id_);
  if (!slots) {
    co_return std::unexpected(error(error_code::store, std::string(slots.error().message())));
  }
  auto own_activities = bundle_activity_names(workflows, (**run).id_);
  if (!own_activities) {
    co_return std::unexpected(error(error_code::store, std::string(own_activities.error().message())));
  }
  auto evaluated_definition = std::move(**definition);
  if (source) {
    evaluated_definition.source_ = std::move(*source);
  }
  evaluation_result result;
  try {
    result = co_await registration->handler_(evaluation_context{
        .definition_        = evaluated_definition,
        .run_               = **run,
        .history_           = *history,
        .activities_        = *recorded_activities,
        .interactions_      = recorded_interactions,
        .cancellation_      = {},
        .liveness_journal_  = *journal,
        .child_groups_      = recorded_children->groups_,
        .detached_starts_   = recorded_children->starts_,
        .timers_            = recorded_children->timers_,
        .signals_           = recorded_children->signals_,
        .slots_             = std::move(*slots),
        .bundle_activities_ = std::move(*own_activities),
    });
    result = validate_result(std::move(result));
  } catch (...) {
    result = internal_failure();
  }
  if (auto broken = hold_to_contract(workflows, (**run).definition_id_, result); !broken) {
    co_return std::unexpected(error(error_code::store, std::string(broken.error().message())));
  }
  auto const commands = result.replayed_commands_.size() + result.replayed_interactions_.size() +
                        result.replayed_children_.size() + result.replayed_starts_.size() + result.replayed_timers_.size() +
                        result.replayed_signals_.size();
  auto const report   = [&](replay_verdict verdict, std::string detail) {
    return replay_report{.verdict_ = verdict, .status_ = result.status_, .detail_ = std::move(detail), .commands_ = commands};
  };
  if (!replay_matches(result, *recorded_activities, recorded_interactions, *history, *journal, *recorded_children)) {
    co_return report(replay_verdict::diverged, "the source issues different commands than the recorded history");
  }
  switch ((**run).status_) {
  case store::run_status::completed:
    if (result.status_ != evaluation_status::completed || result.result_json_ != (**run).result_json_) {
      co_return report(replay_verdict::diverged, "the run completed, but the source does not reach the same result");
    }
    break;
  case store::run_status::failed:
    if (result.status_ != evaluation_status::failed) {
      co_return report(replay_verdict::diverged, "the run failed, but the source does not fail");
    }
    break;
  case store::run_status::nondeterministic:
    co_return report(replay_verdict::diverged, "the run was already marked nondeterministic");
  default:
    break;
  }
  co_return report(replay_verdict::consistent, std::format("reproduced {} recorded command(s)", commands));
}

} // namespace centurion::engine::workflow
