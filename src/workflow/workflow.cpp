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
import std;

namespace centurion::engine::workflow {
namespace {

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

auto validate_result(evaluation_result result) -> evaluation_result {
  // Refused here rather than trusted from the evaluator. `centurion.engine.lua` already bounds the label at
  // acquisition, but this layer is what commits it to durable history and what renders it into a log
  // line, and it accepts evaluators it did not write. A label that reached the journal unchecked
  // would be an injection into `payload_json_` that no downstream reader could undo.
  if (!liveness_labels_valid(result.liveness_decisions_) || !liveness_labels_valid(result.replayed_liveness_)) {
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
         command.timeout_at_ == recorded.timeout_at_ && command.contract_id_ == recorded.contract_id_;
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
    if (event.event_type_ != "interaction.requested")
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
                                                                     : std::nullopt;
    if (!kind)
      continue;
    if (!event.command_key_)
      return std::unexpected(store::error(store::error_code::invalid_data, "durable command history event has no command key"));
    order.push_back({.kind_ = *kind, .command_key_ = *event.command_key_});
  }
  return order;
}

auto replay_matches(const evaluation_result& result, std::span<const store::activity> activities,
                    std::span<const store::interaction> interactions, std::span<const store::workflow_event> history,
                    std::span<const liveness_decision> journal) -> bool {
  // Checked first, and checked for *exact* equality rather than prefix containment. A replayed hold
  // decision must be reconstructed from history, never re-resolved: a script that acquires a hold on
  // one evaluation and a different one on the next, or that stops acquiring at all, has diverged from
  // the history committed for it, and the run fails as nondeterministic rather than proceeding on a
  // divergent path (scenario 2921).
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

} // namespace

/// @cond internal
struct workflow_worker::execution_state {
  store::workflow_definition          definition_;
  store::workflow_run                 run_;
  std::vector<store::workflow_event>  history_;
  std::vector<store::activity>        activities_;
  std::vector<store::interaction>     interactions_;
  std::vector<liveness_decision>      liveness_journal_;
  evaluator_registration              registration_;
  std::shared_ptr<std::atomic_size_t> active_;
  std::stop_source                    control_stop_;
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
                                 store::interaction_repository* interactions)
    : _repository(std::addressof(repository)), _activities(std::addressof(activities)), _interactions(interactions),
      _registry(std::addressof(registry)), _clock(std::move(clock)), _identifiers(std::move(identifiers)),
      _runtime(std::make_shared<runtime_state>()) {
}

auto workflow_worker::create(store::workflow_repository& repository, store::activity_repository& activities,
                             evaluator_registry& registry, clock_source clock, identifier_source identifiers,
                             store::interaction_repository* interactions) -> std::expected<workflow_worker, error> {
  if (!clock || !identifiers) {
    return std::unexpected(error(error_code::invalid_configuration, "workflow worker requires a clock and ID source"));
  }
  return workflow_worker(repository, activities, registry, std::move(clock), std::move(identifiers), interactions);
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
    auto claimed = _repository->transition_run(store::run_transition{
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
        .created_at_         = _clock(),
    });
    if (!claimed) {
      if (claimed.error().code() == store::error_code::conflict) {
        continue;
      }
      return std::unexpected(error(error_code::store, std::string(claimed.error().message())));
    }
    auto state = std::make_shared<execution_state>(execution_state{
        .definition_       = std::move(**definition),
        .run_              = std::move(*claimed),
        .history_          = std::move(*history),
        .activities_       = std::move(*activities),
        .interactions_     = std::move(interactions),
        .liveness_journal_ = std::move(*journal),
        .registration_     = std::move(*registration),
        .active_           = _runtime->active_,
        .control_stop_     = {},
    });
    {
      std::scoped_lock lock(_runtime->mutex_);
      _runtime->executions_[state->run_.id_] = state;
    }
    state->active_->fetch_add(1, std::memory_order_acq_rel);
    if (!scope.spawn(execute(state))) {
      std::scoped_lock lock(_runtime->mutex_);
      _runtime->executions_.erase(state->run_.id_);
      state->active_->fetch_sub(1, std::memory_order_acq_rel);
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
    if (result.error().code() == store::error_code::conflict) {
      // Racing admitter committed the transition first; conflict is not an
      // error — return false so the caller can silently skip this run.
      return false;
    }
    return std::unexpected(error(error_code::store, std::string(result.error().message())));
  }
  centurion::engine::log::info("supervisor admitted pending run {} (sequence {})", snapshot.id_, result->last_event_sequence_);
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
        .definition_       = state->definition_,
        .run_              = state->run_,
        .history_          = state->history_,
        .activities_       = state->activities_,
        .interactions_     = state->interactions_,
        .cancellation_     = state->control_stop_.get_token(),
        .liveness_journal_ = state->liveness_journal_,
    });
    result = validate_result(std::move(result));
  } catch (const std::exception&) {
    result = internal_failure();
  } catch (...) {
    result = internal_failure();
  }
  if (cancellation.stop_requested() || state->control_stop_.stop_requested()) {
    co_return;
  }
  const auto expected_control_race = [this, &state](const store::error& failure) {
    if (failure.code() != store::error_code::conflict && failure.code() != store::error_code::invalid_state)
      return false;
    auto current = _repository->run(state->run_.id_);
    if (!current || !*current)
      return false;
    const auto& run = **current;
    return run.control_intent_.has_value() || run.control_generation_ != state->run_.control_generation_ ||
           run.cancellation_generation_ != state->run_.cancellation_generation_;
  };

  if (!replay_matches(result, state->activities_, state->interactions_, state->history_, state->liveness_journal_)) {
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
    centurion::engine::log::debug("Journaled {} liveness hold decision(s) for run {}", result.liveness_decisions_.size(),
                                  state->run_.id_);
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

  const auto completed    = result.status_ == evaluation_status::completed;
  auto       transitioned = _repository->transition_run(store::run_transition{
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

workflow_supervisor::workflow_supervisor(workflow_worker& worker, supervisor_config configuration, async::executor& executor)
    : _worker(std::addressof(worker)), _configuration(configuration), _work_scope(std::make_unique<async::task_scope>(executor)) {
}

auto workflow_supervisor::create(workflow_worker& worker, supervisor_config configuration, async::executor& executor)
    -> std::expected<workflow_supervisor, error> {
  if (configuration.max_concurrency_ == 0 || configuration.poll_interval_ <= std::chrono::milliseconds::zero()) {
    return std::unexpected(
        error(error_code::invalid_configuration, "workflow supervisor requires positive concurrency and polling intervals"));
  }
  return workflow_supervisor(worker, configuration, executor);
}

auto workflow_supervisor::run() -> async::task<std::expected<void, error>> {
  if (_started) {
    co_return std::unexpected(error(error_code::invalid_configuration, "workflow supervisor can only run once"));
  }
  _started                 = true;
  const auto cancellation  = co_await async::current_stop_token();
  const auto stop_children = [this]() -> async::task<std::optional<error>> {
    _work_scope->request_stop();
    std::stop_source drain_wait;
    while (_work_scope->active() != 0U) {
      // Yield behind queued child cancellation without advancing deterministic time.
      co_await async::sleep_for(std::chrono::milliseconds::zero(), drain_wait.get_token());
    }
    auto result = _work_scope->snapshot();
    if (!result.failures_.empty()) {
      co_return error(error_code::store, "a workflow evaluator child terminated with an observed exception");
    }
    co_return std::nullopt;
  };

  while (!cancellation.stop_requested()) {
    if (!_work_scope->snapshot().failures_.empty()) {
      auto child_error = co_await stop_children();
      co_return std::unexpected(std::move(*child_error));
    }
    // Subscribe to the notifier BEFORE the admit/dispatch store scan so that
    // any commit that races the scan fires the wake callback and ensures the
    // hint is not missed between the end of the scan and the start of the
    // sleep.  Notifier callbacks wake this sleep by calling request_stop() on
    // wake_source; the sleep's built-in stop callback then resumes the
    // coroutine through the executor.  Shutdown safety is ensured by the
    // registration destructor (which waits for in-flight invocations to
    // complete when wake_reg is destroyed at the end of this block) followed
    // by executor shutdown (which joins _work_scope before destroying the
    // executor); the notifier quiesce helps by preventing new publishes but
    // is not the primary safety mechanism.
    {
      auto                 wake_source = std::make_shared<std::stop_source>();
      std::stop_callback   linked_cancel(cancellation, [ws = wake_source] { ws->request_stop(); });
      notify::registration wake_reg;
      if (_configuration.notifier_) {
        wake_reg = _configuration.notifier_->subscribe([ws = wake_source](auto /*run_id*/, auto /*seq*/) { ws->request_stop(); });
      }
      // Admit and dispatch while the subscription is live so no hint is missed.
      if (_configuration.control_reconcile_) {
        auto reconciled = _configuration.control_reconcile_();
        if (!reconciled) {
          co_await stop_children();
          co_return std::unexpected(error(error_code::store, std::move(reconciled.error())));
        }
      }
      auto admitted = _worker->admit_pending();
      if (!admitted) {
        co_await stop_children();
        co_return std::unexpected(std::move(admitted.error()));
      }
      while (_worker->active() < _configuration.max_concurrency_) {
        auto dispatched = _worker->dispatch_one(*_work_scope);
        if (!dispatched) {
          co_await stop_children();
          co_return std::unexpected(std::move(dispatched.error()));
        }
        if (!*dispatched) {
          break;
        }
      }
      co_await async::sleep_for(_configuration.poll_interval_, wake_source->get_token());
      // wake_reg and linked_cancel destruct here, unregistering both callbacks.
    }
  }
  if (auto child_error = co_await stop_children()) {
    co_return std::unexpected(std::move(*child_error));
  }
  co_return std::expected<void, error>{};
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
  auto evaluated_definition = std::move(**definition);
  if (source) {
    evaluated_definition.source_ = std::move(*source);
  }
  evaluation_result result;
  try {
    result = co_await registration->handler_(evaluation_context{
        .definition_       = evaluated_definition,
        .run_              = **run,
        .history_          = *history,
        .activities_       = *recorded_activities,
        .interactions_     = recorded_interactions,
        .cancellation_     = {},
        .liveness_journal_ = *journal,
    });
    result = validate_result(std::move(result));
  } catch (...) {
    result = internal_failure();
  }
  auto const commands = result.replayed_commands_.size() + result.replayed_interactions_.size();
  auto const report   = [&](replay_verdict verdict, std::string detail) {
    return replay_report{.verdict_ = verdict, .status_ = result.status_, .detail_ = std::move(detail), .commands_ = commands};
  };
  if (!replay_matches(result, *recorded_activities, recorded_interactions, *history, *journal)) {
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
