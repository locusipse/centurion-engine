/**
 * @file
 * @brief Implements durable activity-worker execution for `centurion.engine.activity`.
 *
 * The worker claims scheduled activities from `centurion.engine.store`, invokes their asynchronous handlers through
 * `centurion.engine.async`, and commits fenced completion or failure results for workflow replay.
 * @see centurion.engine.activity
 * @see centurion.engine.store
 */
module centurion.engine.activity;

import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.store;
import centurion.engine.telemetry;
import std;

namespace centurion::engine::activity {
namespace {

constexpr log::logger activity_log{"engine.activity"};

auto store_failure(std::string_view context, const store::error& failure) -> std::runtime_error {
  return std::runtime_error(std::format("{}: {}", context, failure.message()));
}

auto protobuf_error_code(std::string_view error_class) -> std::string_view {
  if (error_class == "invalid_argument") {
    return "ERROR_CODE_INVALID_ARGUMENT";
  }
  if (error_class == "not_found") {
    return "ERROR_CODE_NOT_FOUND";
  }
  if (error_class == "conflict") {
    return "ERROR_CODE_CONFLICT";
  }
  if (error_class == "failed_precondition") {
    return "ERROR_CODE_FAILED_PRECONDITION";
  }
  if (error_class == "resource_exhausted") {
    return "ERROR_CODE_RESOURCE_EXHAUSTED";
  }
  if (error_class == "unavailable") {
    return "ERROR_CODE_UNAVAILABLE";
  }
  if (error_class == "cancelled") {
    return "ERROR_CODE_CANCELLED";
  }
  return "ERROR_CODE_INTERNAL";
}

auto protobuf_timestamp(store::timestamp value) -> std::string {
  const auto day  = std::chrono::floor<std::chrono::days>(value);
  const auto date = std::chrono::year_month_day(day);
  const auto time = std::chrono::hh_mm_ss(value - day);
  return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z", static_cast<int>(date.year()),
                     static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()), time.hours().count(),
                     time.minutes().count(), time.seconds().count(), time.subseconds().count());
}

auto completed_payload(const store::activity_claim& claim, std::string_view result_json) -> std::string {
  return std::format(R"json({{"schema_version":1,"activity_id":"{}","attempt_id":"{}","lease_generation":{},"result":{}}})json",
                     claim.activity_.id_, claim.attempt_.id_, claim.activity_.lease_generation_, result_json);
}

auto failed_payload(const store::activity_claim& claim, const execution_result& result, std::optional<store::timestamp> retry_at)
    -> std::string {
  auto payload = std::format(
      R"json({{"schema_version":1,"activity_id":"{}","attempt_id":"{}","error":{{"code":"{}","message":"activity attempt failed","retryable":{}}}}})json",
      claim.activity_.id_, claim.attempt_.id_, protobuf_error_code(result.error_class_), retry_at ? "true" : "false");
  if (!retry_at) {
    return payload;
  }
  payload.pop_back();
  payload += std::format(R"json(,"retry_at":"{}"}})json", protobuf_timestamp(*retry_at));
  return payload;
}

auto internal_failure(std::string error_class, std::string message) -> execution_result {
  return execution_result{
      .status_        = execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = std::move(error_class),
      .error_message_ = std::move(message),
      .error_json_    = R"json({"code":"internal","retryable":false})json",
      .retry_after_   = std::nullopt,
  };
}

auto validate_result(execution_result result) -> execution_result {
  if (result.status_ == execution_status::succeeded && result.result_json_ && !result.error_json_ &&
      !result.result_json_->empty()) {
    return result;
  }
  if (result.status_ == execution_status::failed && !result.result_json_ && result.error_json_ && !result.error_class_.empty()) {
    return result;
  }
  if (result.status_ == execution_status::abandoned) {
    return result;
  }
  return internal_failure("invalid_handler_result", "activity handler returned an invalid result");
}

class execution_completion {
  std::stop_source*                   _source;
  std::shared_ptr<std::atomic_size_t> _active;
  std::function<void()>               _cleanup;

public:
  execution_completion(std::stop_source& source, std::shared_ptr<std::atomic_size_t> active,
                       std::function<void()> cleanup) noexcept
      : _source(std::addressof(source)), _active(std::move(active)), _cleanup(std::move(cleanup)) {
  }

  ~execution_completion() {
    _source->request_stop();
    _cleanup();
    _active->fetch_sub(1, std::memory_order_acq_rel);
  }
};

/** @brief What an attempt's own published records prove about its external effect. */
struct attempt_effect_knowledge {
  bool admitted_effect_{}; /**< An intent committed, so an effect was admitted and may have run. */
  bool proven_outcome_{};  /**< Terminal evidence already proves what the effect did. */
};

/**
 * Read what this attempt durably published about its own effect. A read failure yields the empty
 * knowledge, which keeps the worker on its pre-existing behavior rather than inventing a claim.
 */
auto read_attempt_effects(store::activity_repository& repository, std::string_view attempt_id) -> attempt_effect_knowledge {
  auto records = repository.attempt_effect_records(attempt_id);
  if (!records) {
    return {};
  }
  attempt_effect_knowledge knowledge{};
  for (const auto& record : *records) {
    if (record.kind_ == store::effect_record_kind::intent && record.disposition_ == store::effect_record_disposition::admitted) {
      knowledge.admitted_effect_ = true;
    }
    if (record.terminal_) {
      knowledge.proven_outcome_ = true;
    }
  }
  return knowledge;
}

/**
 * Document how an attempt ended when the worker is losing the right to commit its result.
 *
 * This is the worker's half of the evidence rule. A worker whose fence moved under it may
 * still be holding the only knowledge of an effect that really happened, so it reports that before
 * unwinding. The store decides the record's disposition: under a live fence the report is admitted
 * and lets recovery accept a proven outcome, and under an obsolete one it commits as documentary,
 * which documents the effect without reviving the run's eligibility.
 *
 * Terminality is claimed only for a handler that actually reached success. A handler that was
 * interrupted mid-effect proves nothing about that effect, and recording its interruption as a
 * terminal outcome would manufacture exactly the false proof the evidence model exists to prevent.
 */
auto document_late_outcome(store::activity_repository& repository, const store::activity_claim& claim,
                           const execution_result& result, std::string record_id, store::timestamp observed_at) -> void {
  const auto knowledge = read_attempt_effects(repository, claim.attempt_.id_);
  // Nothing was admitted, so there is no effect to document, and the store would refuse the record
  // anyway: evidence cannot document an effect that was never admitted.
  if (!knowledge.admitted_effect_ || knowledge.proven_outcome_) {
    return;
  }
  const auto succeeded = result.status_ == execution_status::succeeded && result.result_json_.has_value();
  // Terminal evidence content *is* the activity result. `accept_reconciled_outcome` stores
  // this content verbatim as `activities.result_json`, so a workflow resuming from a reconciled
  // acceptance must observe exactly what it would have observed from a live `complete`. Wrapping the
  // result in an envelope here would make the durable result depend on whether the host was drained
  // or allowed to finish, which is a replay-determinism break. The non-terminal branch proves
  // nothing about the effect and is diagnostic, so it keeps its self-describing shape.
  const auto content   = succeeded ? *result.result_json_
                                   : std::format(R"json({{"schema_version":1,"outcome":"interrupted","error_class":"{}"}})json",
                                                 result.error_class_.empty() ? std::string_view("cancelled")
                                                                             : std::string_view(result.error_class_));
  auto       published = repository.publish_effect_record(store::publish_effect_record_request{
      .id_                               = std::move(record_id),
      .activity_id_                      = claim.activity_.id_,
      .attempt_id_                       = claim.attempt_.id_,
      .operation_key_                    = "centurion.engine.activity/attempt-outcome",
      .kind_                             = store::effect_record_kind::evidence,
      .content_json_                     = content,
      .content_sha256_                   = crypto::sha256_hex(content),
      .expected_cancellation_generation_ = claim.activity_.cancellation_generation_,
      .expected_lease_generation_        = claim.activity_.lease_generation_,
      .terminal_                         = succeeded,
      .process_identity_                 = std::nullopt,
      .staged_object_key_                = std::nullopt,
      .published_at_                     = observed_at,
  });
  if (!published) {
    // Recovery then decides by the effect class alone, as for an attempt that left no evidence.
    activity_log.warn("late outcome evidence not recorded", {{"run_id", claim.activity_.run_id_},
                                                             {"activity_id", claim.activity_.id_},
                                                             {"attempt_id", claim.attempt_.id_},
                                                             {"succeeded", succeeded},
                                                             {"error_code", store::code_name(published.error().code())},
                                                             log::field::local("error", published.error().message())});
  }
}

// Counts an attempt whose lease is no longer this worker's: its renewal was refused because the lease expired, or a
// recovery took the activity over and moved the lease's generation. A renewal that failed in the database (a busy
// database) or a release that failed is not counted: the lease may still be the worker's, and it either renews on the
// next beat or runs out. Labelled by the activity's contract.
auto count_lease_lost(store::activity_repository& repository, const store::activity_claim& claim) -> void {
  if (!telemetry::installed()) {
    return;
  }
  auto contract = claim.activity_.activity_type_;
  if (claim.activity_.contract_id_) {
    if (auto found = repository.find_contract(*claim.activity_.contract_id_); found && *found) {
      contract = (**found).identity_.qualified_name_;
    }
  }
  telemetry::emit(telemetry::metric_point{
      .name_       = "engine.activity.lease_lost",
      .unit_       = "{lease}",
      .instrument_ = telemetry::instrument::counter,
      .value_      = 1.0,
      .attributes_ = {telemetry::attribute{
          .key_ = "contract", .value_ = telemetry::bounded_label("engine.activity.lease_lost", "contract", contract)}},
      .time_       = std::chrono::system_clock::now()});
}

auto expected_control_fence(store::activity_repository& repository, const store::activity_claim& claim,
                            const store::error& failure) -> bool {
  if (failure.code() != store::error_code::conflict)
    return false;
  auto current = repository.find(claim.activity_.id_);
  if (!current || !*current)
    return false;
  return (**current).status_ == store::activity_status::cancelled ||
         (**current).cancellation_generation_ != claim.activity_.cancellation_generation_;
}

// Whether @p claim stopped being this worker's to settle, asked after the store refused it: its lease ran out, as after
// the host was suspended, or the activity was taken back, claimed again or settled by another.
auto lease_lost(store::activity_repository& repository, const store::activity_claim& claim, const store::error& failure,
                store::timestamp now) -> bool {
  if (failure.code() != store::error_code::conflict && failure.code() != store::error_code::invalid_state)
    return false;
  auto current = repository.find(claim.activity_.id_);
  if (!current || !*current)
    return false;
  auto const& held = **current;
  return held.status_ != store::activity_status::running || held.lease_owner_ != claim.attempt_.worker_id_ ||
         held.lease_generation_ != claim.activity_.lease_generation_ || !held.lease_expires_at_ || *held.lease_expires_at_ <= now;
}

// Says that an attempt is dropped because its lease is lost. It commits nothing; recovery decides what follows by the
// activity's effect class.
auto note_lost_attempt(store::activity_repository& repository, const store::activity_claim& claim, std::string_view step)
    -> void {
  count_lease_lost(repository, claim);
  activity_log.warn("attempt dropped: its lease was lost", {{"run_id", claim.activity_.run_id_},
                                                            {"activity_id", claim.activity_.id_},
                                                            {"attempt_id", claim.attempt_.id_},
                                                            {"step", step}});
}

} // namespace

// Returns an empty string when the claimed activity and the registration describe the same frozen
// contract, and otherwise the redacted reason the two cannot be the same implementation. Nothing is
// dispatched on a mismatch, so an old run is never resolved against a contract it did not record.
auto activity_worker::resolve_contract(const activity_registration& registration, const store::activity& claimed) const
    -> std::expected<std::string, error> {
  if (!claimed.contract_id_ && !registration.contract_) {
    return std::string{};
  }
  if (!claimed.contract_id_) {
    return std::format("activity {} recorded no implementation contract and cannot adopt registered contract {}",
                       claimed.activity_type_, registration.contract_->qualified_name_);
  }
  if (!registration.contract_) {
    return std::format("activity {} recorded implementation contract {} but its registration declares none",
                       claimed.activity_type_, *claimed.contract_id_);
  }
  auto recorded = _repository->find_contract(*claimed.contract_id_);
  if (!recorded) {
    return std::unexpected(error(error_code::store, std::string(recorded.error().message())));
  }
  if (!*recorded) {
    return std::format("activity {} references contract {}, which is absent from this database", claimed.activity_type_,
                       *claimed.contract_id_);
  }
  if ((**recorded).identity_ != *registration.contract_) {
    return std::format("activity {} recorded contract {} does not match the registered implementation contract",
                       claimed.activity_type_, (**recorded).identity_.qualified_name_);
  }
  return std::string{};
}

/// @cond internal
struct activity_worker::execution_state {
  store::activity_claim                claim_;
  std::optional<activity_registration> registration_;
  std::string                          refusal_class_;
  std::string                          refusal_message_;
  std::string                          refusal_json_; // the failure's error JSON, when the refusal names more than its class
  std::stop_source                     heartbeat_stop_;
  std::stop_source                     control_stop_;
  std::shared_ptr<std::atomic_size_t>  active_;
  // When this attempt times out, whether that ends the activity (its `timeout_at`) rather than only the
  // attempt (`attempt_timeout_ms`), the handler's own stop, and which of the handler and the timeout settled it.
  std::optional<store::timestamp>   deadline_{};
  bool                              deadline_ends_activity_{};
  std::stop_source                  attempt_stop_{};
  std::shared_ptr<std::atomic_bool> settled_{std::make_shared<std::atomic_bool>(false)};
  // Set by the heartbeat when it found the lease lost and stopped the handler.
  std::stop_source lost_{};
};
/// @endcond

/// @cond internal
struct activity_worker::runtime_state {
  std::shared_ptr<std::atomic_size_t>                                  active_{std::make_shared<std::atomic_size_t>(0)};
  std::mutex                                                           mutex_;
  std::unordered_multimap<std::string, std::weak_ptr<execution_state>> executions_;
};
/// @endcond

auto activity_registry::register_activity(activity_registration registration) -> std::expected<void, error> {
  if (registration.activity_type_.empty() || !registration.handler_) {
    return std::unexpected(error(error_code::invalid_registration, "activity registration requires a type and handler"));
  }
  const auto       type = registration.activity_type_;
  std::unique_lock lock(_mutex);
  if (!_registrations.emplace(type, std::move(registration)).second) {
    return std::unexpected(error(error_code::duplicate_type, std::format("activity type {} is already registered", type)));
  }
  return {};
}

auto activity_registry::find(std::string_view activity_type) const -> std::optional<activity_registration> {
  std::shared_lock lock(_mutex);
  const auto       found = _registrations.find(std::string(activity_type));
  if (found == _registrations.end()) {
    return std::nullopt;
  }
  return found->second;
}

auto activity_registry::size() const -> std::size_t {
  std::shared_lock lock(_mutex);
  return _registrations.size();
}

auto activity_registry::served() const -> std::vector<store::served_activity> {
  std::shared_lock                    lock(_mutex);
  std::vector<store::served_activity> pairs;
  pairs.reserve(_registrations.size());
  for (auto const& [type, registration] : _registrations) {
    auto limit = registration.max_running_;
    if (registration.capacity_) {
      auto const capacity = registration.capacity_();
      if (capacity == 0U) {
        continue; // nothing can take it now: leave its activities pending
      }
      limit = limit ? std::min(*limit, capacity) : capacity;
    }
    pairs.push_back(store::served_activity{.activity_type_ = type, .effect_ = registration.effect_, .max_running_ = limit});
  }
  std::ranges::sort(pairs, {}, &store::served_activity::activity_type_);
  return pairs;
}

activity_worker::activity_worker(store::activity_repository& repository, activity_registry& registry, worker_config configuration,
                                 clock_source clock, identifier_source identifiers)
    : _repository(std::addressof(repository)), _registry(std::addressof(registry)), _configuration(std::move(configuration)),
      _clock(std::move(clock)), _identifiers(std::move(identifiers)), _runtime(std::make_shared<runtime_state>()) {
}

auto activity_worker::create(store::activity_repository& repository, activity_registry& registry, worker_config configuration,
                             clock_source clock, identifier_source identifiers) -> std::expected<activity_worker, error> {
  if (configuration.worker_id_.empty() || configuration.heartbeat_interval_ <= std::chrono::milliseconds::zero() ||
      configuration.lease_duration_ <= configuration.heartbeat_interval_ || !clock || !identifiers) {
    return std::unexpected(
        error(error_code::invalid_configuration,
              "activity worker requires an identity, clock, ID source, and lease longer than heartbeat interval"));
  }
  return activity_worker(repository, registry, std::move(configuration), std::move(clock), std::move(identifiers));
}

auto activity_worker::report_full() -> std::expected<void, error> {
  if (auto marked = _repository->mark_pool_worker_full(_configuration.worker_id_); !marked) {
    return std::unexpected(error(error_code::store, std::string(marked.error().message())));
  }
  return {};
}

auto activity_worker::dispatch_one(async::task_scope& scope) -> std::expected<bool, error> {
  const auto now     = _clock();
  auto       claimed = _repository->claim_next(store::claim_activity_request{
      .worker_id_                  = _configuration.worker_id_,
      .attempt_id_                 = _identifiers(),
      .now_                        = now,
      .lease_expires_at_           = now + _configuration.lease_duration_,
      .result_bytes_reservation_   = _configuration.result_bytes_reservation_,
      .evidence_bytes_reservation_ = _configuration.evidence_bytes_reservation_,
      .served_                     = _registry->served(),
      .resolvable_contracts_ =
          _configuration.resolvable_contracts_ ? _configuration.resolvable_contracts_() : std::vector<std::string>{},
  });
  if (!claimed) {
    return std::unexpected(error(error_code::store, std::string(claimed.error().message())));
  }
  if (!*claimed) {
    return false;
  }

  auto registration = _registry->find((**claimed).activity_.activity_type_);
  if (registration && registration->effect_ != (**claimed).activity_.effect_) {
    registration.reset();
  }
  std::string refusal_class;
  std::string refusal_message;
  if (registration) {
    auto resolved = resolve_contract(*registration, (**claimed).activity_);
    if (!resolved) {
      return std::unexpected(std::move(resolved.error()));
    }
    if (!resolved->empty()) {
      registration.reset();
      refusal_class   = "unavailable_contract";
      refusal_message = std::move(*resolved);
    }
  }
  // The run's budget can't admit this attempt: fail it without running it, naming the ceiling.
  std::string refusal_json;
  if (auto const& budget = (**claimed).refusal_) {
    registration.reset();
    refusal_class   = budget->code_;
    refusal_message = budget->ceiling_ == "run_deadline" ? std::string("the run's deadline has passed")
                      : budget->ceiling_ == "pool_capacity"
                          ? std::format("the call asks more of a pool than its capacity of {}", budget->limit_)
                          : std::format("the run's {} of {} is used up", budget->ceiling_, budget->limit_);
    refusal_json    = std::format(R"json({{"ceiling":"{}","code":"{}","limit":{},"message":"{}","retryable":false}})json",
                                  budget->ceiling_, budget->code_, budget->limit_, refusal_message);
  }
  // An attempt past its call's `max_attempts` isn't run. Only a lost attempt gets here, since the worker
  // never schedules a retry past it: its lease expired, and recovery handed the activity back.
  if (registration && refusal_json.empty()) {
    if (auto policy = store::parse_call_policy((**claimed).activity_.retry_policy_json_);
        policy && (**claimed).activity_.attempt_count_ > policy->max_attempts_) {
      registration.reset();
      refusal_class   = "attempts_exhausted";
      refusal_message = std::format("the call's {} attempts are used up", policy->max_attempts_);
      refusal_json    = std::format(R"json({{"code":"attempts_exhausted","limit":{},"message":"{}","retryable":false}})json",
                                    policy->max_attempts_, refusal_message);
    }
  }
  // A contract's required capabilities are grants the run must hold. One it doesn't hold fails the attempt,
  // not retryable, and the handler never runs, whether it is native or a proxy for a remote worker.
  if (registration && refusal_json.empty()) {
    auto missing = _repository->missing_grants((**claimed).activity_.id_);
    if (!missing) {
      return std::unexpected(error(error_code::store, std::string(missing.error().message())));
    }
    if (!missing->empty()) {
      registration.reset();
      auto names = std::string{};
      for (auto const& name : *missing) {
        names += names.empty() ? name : std::format(", {}", name);
      }
      refusal_class   = "capability_not_granted";
      refusal_message = std::format("the run holds no grant for {}", names);
      json::writer out;
      out.begin_object().key("capabilities").begin_array();
      for (auto const& name : *missing) {
        out.value(name);
      }
      out.end_array();
      out.key("code").value("capability_not_granted").key("message").value(refusal_message).key("retryable").value(false);
      out.end_object();
      refusal_json = out.finish().value_or(R"json({"code":"capability_not_granted","retryable":false})json");
    }
  }
  // The attempt's deadline, the earlier of its call's attempt timeout and the activity's own.
  std::optional<store::timestamp> deadline;
  bool                            ends_activity = false;
  if (registration) {
    if (auto policy = store::parse_call_policy((**claimed).activity_.retry_policy_json_); policy && policy->attempt_timeout_)
      deadline = _clock() + *policy->attempt_timeout_;
    if (auto const& until = (**claimed).activity_.timeout_at_; until && (!deadline || *until <= *deadline)) {
      deadline      = *until;
      ends_activity = true;
    }
  }
  auto state = std::make_shared<execution_state>(execution_state{
      .claim_                  = std::move(**claimed),
      .registration_           = std::move(registration),
      .refusal_class_          = std::move(refusal_class),
      .refusal_message_        = std::move(refusal_message),
      .refusal_json_           = std::move(refusal_json),
      .heartbeat_stop_         = {},
      .control_stop_           = {},
      .active_                 = _runtime->active_,
      .deadline_               = deadline,
      .deadline_ends_activity_ = ends_activity,
  });
  {
    std::scoped_lock lock(_runtime->mutex_);
    _runtime->executions_.emplace(state->claim_.activity_.run_id_, state);
  }
  state->active_->fetch_add(1, std::memory_order_acq_rel);
  if (!scope.spawn(heartbeat(state))) {
    std::scoped_lock lock(_runtime->mutex_);
    std::erase_if(_runtime->executions_, [state](const auto& entry) {
      const auto execution = entry.second.lock();
      return !execution || execution == state;
    });
    state->active_->fetch_sub(1, std::memory_order_acq_rel);
    return std::unexpected(error(error_code::scope_stopped, "activity scope stopped before heartbeat dispatch"));
  }
  if (!scope.spawn(execute(state))) {
    state->heartbeat_stop_.request_stop();
    std::scoped_lock lock(_runtime->mutex_);
    std::erase_if(_runtime->executions_, [state](const auto& entry) {
      const auto execution = entry.second.lock();
      return !execution || execution == state;
    });
    state->active_->fetch_sub(1, std::memory_order_acq_rel);
    return std::unexpected(error(error_code::scope_stopped, "activity scope stopped before execution dispatch"));
  }
  return true;
}

auto activity_worker::execute(std::shared_ptr<execution_state> state) -> async::task<void> {
  execution_completion completion(state->heartbeat_stop_, state->active_, [runtime = _runtime, state] {
    std::scoped_lock lock(runtime->mutex_);
    std::erase_if(runtime->executions_, [state](const auto& entry) {
      const auto execution = entry.second.lock();
      return !execution || execution == state;
    });
  });
  const auto           cancellation = co_await async::current_stop_token();
  std::stop_callback   linked_stop(cancellation, [state] { state->control_stop_.request_stop(); });
  std::stop_callback   attempt_stop(state->control_stop_.get_token(), [state] { state->attempt_stop_.request_stop(); });
  execution_result     result;
  if (!state->registration_) {
    result = state->refusal_class_.empty()
                 ? internal_failure("unregistered_activity", "activity type is not registered with its durable effect contract")
                 : internal_failure(state->refusal_class_, state->refusal_message_);
    if (!state->refusal_json_.empty()) {
      result.error_json_ = state->refusal_json_;
    }
  } else {
    // A handler that publishes its intent before any effect leaves a non-repeatable attempt
    // undispatched; the intent's commit records the dispatch. Every other handler is dispatched now.
    const auto effect        = state->registration_->effect_;
    const auto gated         = state->registration_->intent_before_effect_ && effect != store::activity_effect::pure &&
                               effect != store::activity_effect::idempotent;
    const auto dispatch_time = _clock();
    auto       dispatched    = gated ? std::expected<void, store::error>{}
                                     : _repository->record_dispatch(store::activity_dispatch{
                                           .activity_id_      = state->claim_.activity_.id_,
                                           .attempt_id_       = state->claim_.attempt_.id_,
                                           .worker_id_        = state->claim_.attempt_.worker_id_,
                                           .lease_generation_ = state->claim_.activity_.lease_generation_,
                                           .state_            = store::dispatch_state::dispatched,
                                           .observed_at_      = dispatch_time,
                                       });
    if (!dispatched) {
      if (expected_control_fence(*_repository, state->claim_, dispatched.error()))
        co_return;
      if (lease_lost(*_repository, state->claim_, dispatched.error(), _clock())) {
        note_lost_attempt(*_repository, state->claim_, "dispatch");
        co_return;
      }
      throw store_failure("record activity dispatch", dispatched.error());
    }
    try {
      result = co_await state->registration_->handler_(
          activity_context{.claim_ = state->claim_, .cancellation_ = state->attempt_stop_.get_token()});
      result = validate_result(std::move(result));
    } catch (const std::exception& failure) {
      result = internal_failure("handler_exception", failure.what());
    } catch (...) {
      result = internal_failure("handler_exception", "activity handler threw a non-standard exception");
    }
  }

  // The attempt timed out while the handler ran, and the timeout recorded it. Keep what the handler knew.
  if (state->settled_->exchange(true)) {
    if (state->registration_)
      document_late_outcome(*_repository, state->claim_, result, _identifiers(), _clock());
    co_return;
  }
  // The heartbeat found the lease lost and stopped the handler. Keep what it knew, and commit nothing.
  if (state->lost_.stop_requested()) {
    if (state->registration_)
      document_late_outcome(*_repository, state->claim_, result, _identifiers(), _clock());
    co_return;
  }
  // The handler gave the attempt up. Release the lease unsettled, so recovery decides by the effect class.
  if (result.status_ == execution_status::abandoned && !cancellation.stop_requested() && !state->control_stop_.stop_requested()) {
    if (auto released = _repository->release_lease(store::activity_heartbeat{
            .activity_id_      = state->claim_.activity_.id_,
            .attempt_id_       = state->claim_.attempt_.id_,
            .worker_id_        = state->claim_.attempt_.worker_id_,
            .lease_generation_ = state->claim_.activity_.lease_generation_,
            .now_              = _clock(),
            .lease_expires_at_ = _clock(),
        });
        !released) {
      activity_log.warn("activity lease not released", {{"run_id", state->claim_.activity_.run_id_},
                                                        {"activity_id", state->claim_.activity_.id_},
                                                        {"attempt_id", state->claim_.attempt_.id_},
                                                        {"reason", "abandoned"},
                                                        {"error_code", store::code_name(released.error().code())},
                                                        log::field::local("error", released.error().message())});
    }
    co_return;
  }
  if (cancellation.stop_requested() || state->control_stop_.stop_requested()) {
    // The worker is losing the right to commit this result, but it may hold the only knowledge of
    // an effect that really ran. Record that before unwinding so an uncertain surviving effect
    // stays visible to reconciliation instead of vanishing with the process.
    if (state->registration_) {
      document_late_outcome(*_repository, state->claim_, result, _identifiers(), _clock());
    }
    // The scheduler is stopping, not the run: the handler has returned, so nothing of this attempt runs any
    // more. End its lease now, so the next scheduler's recovery treats it as it would an expired one, at
    // once rather than when the lease runs out. A cancelled run needs no release: cancellation fences it.
    if (cancellation.stop_requested()) {
      if (auto released = _repository->release_lease(store::activity_heartbeat{
              .activity_id_      = state->claim_.activity_.id_,
              .attempt_id_       = state->claim_.attempt_.id_,
              .worker_id_        = state->claim_.attempt_.worker_id_,
              .lease_generation_ = state->claim_.activity_.lease_generation_,
              .now_              = _clock(),
              .lease_expires_at_ = _clock(),
          });
          !released) {
        activity_log.warn("activity lease not released", {{"run_id", state->claim_.activity_.run_id_},
                                                          {"activity_id", state->claim_.activity_.id_},
                                                          {"attempt_id", state->claim_.attempt_.id_},
                                                          {"reason", "interrupted"},
                                                          {"error_code", store::code_name(released.error().code())},
                                                          log::field::local("error", released.error().message())});
      }
    }
    co_return;
  }

  // The store admits only bounded usage. A result, or the worker's one-byte "0" evidence, over the reservation
  // this attempt was claimed with would be refused by the store, so it is this activity's classified
  // failure, not a store error that stops the worker.
  if (const auto& reservation = state->claim_.reservation_;
      result.status_ == execution_status::succeeded && reservation &&
      (result.result_json_->size() > reservation->result_bytes_reserved_ || reservation->evidence_bytes_reserved_ < 1U)) {
    const auto message = std::format("the result is {} bytes; the attempt reserved {}", result.result_json_->size(),
                                     reservation->result_bytes_reserved_);
    result             = execution_result{
        .status_        = execution_status::failed,
        .result_json_   = std::nullopt,
        .error_class_   = "result_exceeds_reservation",
        .error_message_ = message,
        .error_json_ =
            std::format(R"json({{"code":"result_exceeds_reservation","message":"{}","retryable":false}})json", message),
        .retry_after_ = std::nullopt,
    };
  }

  const auto finished_at = _clock();
  if (result.status_ == execution_status::succeeded) {
    auto completed = _repository->complete(store::complete_activity_request{
        .activity_id_        = state->claim_.activity_.id_,
        .attempt_id_         = state->claim_.attempt_.id_,
        .worker_id_          = state->claim_.attempt_.worker_id_,
        .lease_generation_   = state->claim_.activity_.lease_generation_,
        .result_json_        = *result.result_json_,
        .evidence_json_      = "0",
        .event_id_           = _identifiers(),
        .correlation_id_     = state->claim_.activity_.run_id_,
        .event_payload_json_ = completed_payload(state->claim_, *result.result_json_),
        .completed_at_       = finished_at,
    });
    if (!completed) {
      if (expected_control_fence(*_repository, state->claim_, completed.error()))
        co_return;
      if (lease_lost(*_repository, state->claim_, completed.error(), _clock())) {
        note_lost_attempt(*_repository, state->claim_, "complete");
        if (state->registration_)
          document_late_outcome(*_repository, state->claim_, result, _identifiers(), _clock());
        co_return;
      }
      throw store_failure("complete activity", completed.error());
    }
    co_return;
  }

  // A handler that already admitted an effect and then failed leaves an outcome nobody observed.
  // Recording that as a terminal failure would assert proof the runtime does not have and would
  // hide a surviving effect, so the classified failure is kept and the activity is parked instead.
  const auto knowledge =
      state->registration_ ? read_attempt_effects(*_repository, state->claim_.attempt_.id_) : attempt_effect_knowledge{};
  record_failure(*state, result, knowledge.admitted_effect_ && !knowledge.proven_outcome_, finished_at);
}

auto activity_worker::record_failure(execution_state& execution, const execution_result& result, bool unresolved,
                                     store::timestamp finished_at) -> void {
  auto* const state = std::addressof(execution);
  // An unadmitted outcome parks the activity only where repeating the effect is unsafe.
  // `pure` and `idempotent` carry a frozen contract that repetition is safe, and `recover_expired`
  // already hands an expired attempt of those classes straight back to a worker on this same durable
  // shape. Withholding the retry timer here purely because the worker returned instead of dying
  // would make the fate of identical evidence depend on how the host stopped. The store re-derives
  // this from the activity row and is authoritative; this only decides whether a timer is offered.
  const auto repetition_is_safe = state->claim_.activity_.effect_ == store::activity_effect::pure ||
                                  state->claim_.activity_.effect_ == store::activity_effect::idempotent;
  const auto parked             = result.park_ || (unresolved && !repetition_is_safe);
  const auto delay              = parked ? std::nullopt : retry_delay(state->claim_.activity_, result);
  const auto retry_at           = delay ? std::optional<store::timestamp>(finished_at + *delay) : std::nullopt;
  auto       failed             = _repository->fail(store::fail_activity_request{
      .activity_id_        = state->claim_.activity_.id_,
      .attempt_id_         = state->claim_.attempt_.id_,
      .worker_id_          = state->claim_.attempt_.worker_id_,
      .lease_generation_   = state->claim_.activity_.lease_generation_,
      .error_class_        = result.error_class_,
      .error_message_      = result.error_message_,
      .error_json_         = *result.error_json_,
      .timer_id_           = retry_at ? std::optional<std::string>(_identifiers()) : std::nullopt,
      .retry_at_           = retry_at,
      .event_id_           = _identifiers(),
      .correlation_id_     = state->claim_.activity_.run_id_,
      .event_payload_json_ = failed_payload(state->claim_, result, retry_at),
      .failed_at_          = finished_at,
      .unresolved_         = unresolved,
      .park_               = result.park_,
      .park_expires_at_    = result.park_ && result.park_timeout_
                                 ? std::optional<store::timestamp>(finished_at + *result.park_timeout_)
                                 : std::nullopt,
  });
  if (!failed) {
    if (expected_control_fence(*_repository, state->claim_, failed.error()))
      return;
    if (lease_lost(*_repository, state->claim_, failed.error(), _clock())) {
      note_lost_attempt(*_repository, state->claim_, "fail");
      if (state->registration_)
        document_late_outcome(*_repository, state->claim_, result, _identifiers(), _clock());
      return;
    }
    throw store_failure("fail activity", failed.error());
  }
}

auto activity_worker::time_out(const std::shared_ptr<execution_state>& state) -> void {
  if (state->settled_->exchange(true))
    return; // the handler finished first
  state->attempt_stop_.request_stop();
  const auto whole  = state->deadline_ends_activity_;
  const auto code   = whole ? std::string_view{"activity_timed_out"} : std::string_view{"attempt_timed_out"};
  auto       result = execution_result{
      .status_        = execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = std::string{code},
      .error_message_ = whole ? "the activity's timeout passed" : "the attempt's timeout passed",
      .error_json_ =
          std::format(R"json({{"code":"{}","message":"{}","retryable":{}}})json", code,
                      whole ? "the activity's timeout passed" : "the attempt's timeout passed", whole ? "false" : "true"),
      .retry_after_ = std::nullopt,
  };
  // The handler was interrupted, so what it did is unknown: an effect that isn't safe to repeat is left for
  // reconciliation, as the store decides for any unresolved failure.
  const auto effect = state->claim_.activity_.effect_;
  record_failure(*state, result, effect != store::activity_effect::pure && effect != store::activity_effect::idempotent,
                 _clock());
}

auto retry_delay(const store::activity& activity, const execution_result& result) -> std::optional<std::chrono::milliseconds> {
  auto const policy = store::parse_call_policy(activity.retry_policy_json_);
  if (!policy)
    return result.retry_after_; // the legacy document: the handler decides
  // The handler says whether a failure is transient; the call says how often and how fast to try again.
  auto retryable = result.retry_after_.has_value();
  if (result.error_json_) {
    if (auto parsed = json::document::parse(*result.error_json_)) {
      if (auto flag = parsed->root().at_key("retryable"))
        retryable = retryable || flag->get<bool>().value_or(false);
      if (auto code = parsed->root().at_key("code")) {
        if (auto text = code->get<std::string_view>(); text && std::ranges::binary_search(policy->non_retryable_, *text))
          return std::nullopt;
      }
    }
  }
  if (!retryable || activity.attempt_count_ >= policy->max_attempts_)
    return std::nullopt;
  auto const exponent = static_cast<double>(std::max<std::uint64_t>(activity.attempt_count_, 1U) - 1U);
  auto const cap      = static_cast<double>(policy->max_.count());
  auto       delay    = std::min(cap, static_cast<double>(policy->initial_.count()) * std::pow(policy->backoff_, exponent));
  if (policy->jitter_ && delay > 0.0) {
    thread_local std::mt19937_64 random{std::random_device{}()};
    delay = std::uniform_real_distribution<double>(delay / 2.0, delay)(random);
  }
  auto const drawn = std::chrono::milliseconds{static_cast<std::int64_t>(delay)};
  return result.retry_after_ ? std::max(drawn, *result.retry_after_) : drawn;
}

auto activity_worker::active() const noexcept -> std::size_t {
  return _runtime->active_->load(std::memory_order_acquire);
}

auto activity_worker::request_stop_run(std::string_view run_id) noexcept -> std::size_t {
  std::vector<std::shared_ptr<execution_state>> executions;
  {
    std::scoped_lock lock(_runtime->mutex_);
    const auto [first, last] = _runtime->executions_.equal_range(std::string(run_id));
    for (auto iterator = first; iterator != last; ++iterator)
      if (auto execution = iterator->second.lock())
        executions.push_back(std::move(execution));
    std::erase_if(_runtime->executions_, [](const auto& entry) { return entry.second.expired(); });
  }
  std::size_t stopped = 0;
  for (const auto& execution : executions) {
    stopped += execution->control_stop_.request_stop() ? 1U : 0U;
    execution->heartbeat_stop_.request_stop();
  }
  return stopped;
}

auto activity_worker::heartbeat(std::shared_ptr<execution_state> state) -> async::task<void> {
  const auto         parent_token = co_await async::current_stop_token();
  std::stop_callback linked_stop(parent_token, [&state] { state->heartbeat_stop_.request_stop(); });
  while (true) {
    auto interval = _configuration.heartbeat_interval_;
    if (state->deadline_) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(*state->deadline_ - _clock());
      if (left <= std::chrono::milliseconds::zero()) {
        time_out(state);
        co_return;
      }
      interval = std::min(interval, left);
    }
    const auto wait = co_await async::sleep_for(interval, state->heartbeat_stop_.get_token());
    if (wait == async::wait_status::cancelled) {
      co_return;
    }
    if (state->deadline_ && _clock() >= *state->deadline_) {
      time_out(state);
      co_return;
    }
    const auto now     = _clock();
    auto       renewed = _repository->heartbeat(store::activity_heartbeat{
        .activity_id_      = state->claim_.activity_.id_,
        .attempt_id_       = state->claim_.attempt_.id_,
        .worker_id_        = state->claim_.attempt_.worker_id_,
        .lease_generation_ = state->claim_.activity_.lease_generation_,
        .now_              = now,
        .lease_expires_at_ = now + _configuration.lease_duration_,
    });
    if (!renewed) {
      if (expected_control_fence(*_repository, state->claim_, renewed.error()))
        co_return;
      if (lease_lost(*_repository, state->claim_, renewed.error(), _clock())) {
        note_lost_attempt(*_repository, state->claim_, "heartbeat");
        state->lost_.request_stop();
        state->attempt_stop_.request_stop();
        co_return;
      }
      throw store_failure("heartbeat activity", renewed.error());
    }
  }
}

} // namespace centurion::engine::activity
