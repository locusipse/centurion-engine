/**
 * @file
 * @brief Defines the public durable activity-worker contract.
 *
 * This module connects typed activity handlers to the store-backed claim, heartbeat, cancellation, and completion
 * lifecycle consumed by workflow execution; `centurion.engine.scheduler` decides when the worker dispatches.
 * @see centurion.engine.store
 * @see centurion.engine.workflow
 */
export module centurion.engine.activity;

import centurion.engine.async;
import centurion.engine.error;
import centurion.engine.store;
import std;

namespace centurion::engine::activity {

/** @brief Stable failure classifications for activity runtime setup and dispatch. */
export enum class error_code {
  invalid_configuration, /**< Worker timing, identity, clock, or ID source is invalid. */
  duplicate_type,        /**< An activity type is already registered. */
  invalid_registration,  /**< A registry entry lacks a type or handler. */
  store,                 /**< Durable claim or projection access failed. */
  scope_stopped,         /**< The target structured scope stopped accepting work. */
};

/** @brief Classified activity runtime error. */
export using error = centurion::engine::error::basic_error<error_code>;

/** @brief Terminal disposition returned by one activity handler attempt. */
export enum class execution_status {
  succeeded, /**< Persist a successful result. */
  failed,    /**< Persist a classified failure with an optional retry. */
  /**
   * The handler lost the attempt and doesn't know what happened, such as a remote worker whose connection dropped.
   * Nothing is settled: the worker releases the attempt's lease, and the next pass's recovery applies the
   * effect-class rules as for an expired lease. The other fields are ignored.
   */
  abandoned,
};

/** @brief Handler result consumed by the durable activity worker. */
export struct execution_result {
  execution_status                         status_;        /**< Successful or failed disposition. */
  std::optional<std::string>               result_json_;   /**< Canonical success result JSON. */
  std::string                              error_class_;   /**< Stable failure class. */
  std::string                              error_message_; /**< Redacted failure diagnostic. */
  std::optional<std::string>               error_json_;    /**< Canonical structured failure JSON. */
  std::optional<std::chrono::milliseconds> retry_after_;   /**< Relative durable retry delay. */
  /// A failed attempt whose effect's outcome is unclear and must not be repeated blindly: the activity waits in
  /// `reconciliation_required` whatever its effect class. A Lua activity sets it for a once call it can't settle.
  bool park_{};
  /// With `park_`, how long the park waits for the run's owner before it fails with `effect_outcome_unknown`; none
  /// waits for ever.
  std::optional<std::chrono::milliseconds> park_timeout_{};
};

/// The delay before an activity's failed attempt is retried, or nothing if it isn't. Under the legacy
/// policy document it is the handler's `retry_after_`. Under a `schema_version: 2` policy the failure must be
/// retryable (the handler set `retry_after_`, or its `error_json` says `"retryable": true`), its code must not be
/// one the call names `non_retryable`, and an attempt must be left; the delay is then the call's backoff for this
/// attempt, drawn with jitter if the call asks, and never shorter than the handler's `retry_after_`.
/// @param activity The activity, as claimed for the failed attempt: `attempt_count_` counts that attempt.
/// @param result The failed attempt's result.
/// @return The delay, or nothing to fail the activity.
export [[nodiscard]] auto retry_delay(const store::activity& activity, const execution_result& result)
    -> std::optional<std::chrono::milliseconds>;

/** @brief Immutable execution context passed to a registered activity handler. */
export struct activity_context {
  store::activity_claim claim_;        /**< Claimed activity and fenced attempt. */
  std::stop_token       cancellation_; /**< Per-run authoritative cancellation request. */
};

/** @brief Coroutine handler for one registered activity type. */
export using activity_handler = std::function<async::task<execution_result>(activity_context)>;

/**
 * @brief Registry entry defining one executable activity type.
 *
 * `contract_` is the frozen implementation contract this handler implements. A registration that
 * carries one may only execute activities pinned to exactly that contract, and a registration
 * without one may only execute activities that pinned no contract, so an extension implementation
 * can never take over a legacy activity's meaning and a legacy handler can never take over an
 * extension contract's.
 */
export struct activity_registration {
  std::string                                      activity_type_; /**< Stable activity type name. */
  store::activity_effect                           effect_;        /**< Effect contract required by the handler. */
  activity_handler                                 handler_;       /**< Coroutine implementation. */
  std::optional<store::activity_contract_identity> contract_{};    /**< Frozen contract this handler implements. */
  /** Most attempts of this type this process runs at once; a claim waits for a free slot. Empty is unlimited. */
  std::optional<std::size_t> max_running_{};
  /**
   * The handler starts no effect before `extension::evidence_publisher::publish_intent` returns an admitted
   * record, and none when it can't publish one. For a non-repeatable effect the worker then leaves
   * the attempt `not_dispatched` and the intent's commit records the dispatch, so a crash or failure before the
   * intent is retried rather than parked. The engine can't check the promise: a handler that declares it and
   * starts an effect before its intent commits can have that effect repeated.
   */
  bool intent_before_effect_{};
  /**
   * How many attempts the handler can take now, read each time the worker lists what it serves. At 0
   * the type isn't served, so its activities stay pending; above 0 it caps `max_running_`. Empty is always served.
   * A proxy for remote workers sets it to what they ask for and hold. Must not block or throw.
   */
  std::function<std::size_t()> capacity_{};
};

/** @brief In-process registry of typed activity coroutine implementations. */
export class activity_registry {
  mutable std::shared_mutex                              _mutex;
  std::unordered_map<std::string, activity_registration> _registrations;

public:
  /** @brief Construct an empty activity registry. */
  activity_registry() = default;

  /**
   * @brief Add one immutable activity registration.
   * @param registration Type, effect contract, and coroutine implementation.
   * @return Success or a duplicate/invalid registration error.
   */
  auto register_activity(activity_registration registration) -> std::expected<void, error>;

  /**
   * @brief Copy one registration for a claimed activity type.
   * @param activity_type Stable activity type name.
   * @return Registration copy, empty when the type is unknown.
   */
  [[nodiscard]] auto find(std::string_view activity_type) const -> std::optional<activity_registration>;

  /**
   * @brief Return the number of registered activity types.
   * @return Registry size.
   */
  [[nodiscard]] auto size() const -> std::size_t;

  /**
   * @brief List what this registry can run: each type with the effect class its registration declares.
   *
   * A worker claims only these, so an activity no registration serves stays pending for a
   * process that serves it instead of being claimed and failed. A registration whose `capacity_` is 0 is left
   * out, and one above 0 caps the type's `max_running_`.
   * @return The pairs, in type order.
   */
  [[nodiscard]] auto served() const -> std::vector<store::served_activity>;
};

/** @brief Timing and identity policy for one durable activity worker. */
export struct worker_config {
  std::string                worker_id_;                    /**< Stable worker identity stored in leases. */
  std::chrono::milliseconds  lease_duration_;               /**< Lease duration from claim or heartbeat time. */
  std::chrono::milliseconds  heartbeat_interval_;           /**< Delay between lease renewals. */
  std::optional<std::size_t> result_bytes_reservation_{};   /**< Bounded result capacity requested for each attempt. */
  std::optional<std::size_t> evidence_bytes_reservation_{}; /**< Bounded evidence capacity requested for each attempt. */
  std::function<std::vector<std::string>()>
      resolvable_contracts_{}; /**< Contract rows this host can resolve; unset resolves none, so no pinned activity is claimed. */
};

/** @brief UTC wall-clock source used only for durable timestamps. */
export using clock_source = std::function<store::timestamp()>;

/** @brief UUIDv7 source used for attempts, events, and retry timers. */
export using identifier_source = std::function<std::string()>;

/** @brief Coroutine dispatcher joining the registry, durable store, and worker scope. */
export class activity_worker {
  struct execution_state;
  struct runtime_state;

  store::activity_repository*    _repository;
  activity_registry*             _registry;
  worker_config                  _configuration;
  clock_source                   _clock;
  identifier_source              _identifiers;
  std::shared_ptr<runtime_state> _runtime;

  activity_worker(store::activity_repository& repository, activity_registry& registry, worker_config configuration,
                  clock_source clock, identifier_source identifiers);

  auto resolve_contract(const activity_registration& registration, const store::activity& claimed) const
      -> std::expected<std::string, error>;
  auto execute(std::shared_ptr<execution_state> state) -> async::task<void>;
  auto heartbeat(std::shared_ptr<execution_state> state) -> async::task<void>;
  auto record_failure(execution_state& execution, const execution_result& result, bool unresolved, store::timestamp finished_at)
      -> void;
  auto time_out(const std::shared_ptr<execution_state>& state) -> void;

public:
  /** @brief Activity workers cannot be copied. */
  activity_worker(const activity_worker&) = delete;

  /** @brief Activity workers cannot be copy-assigned. */
  auto operator=(const activity_worker&) -> activity_worker& = delete;

  /**
   * @brief Move a configured worker.
   * @param other Worker whose runtime ownership transfers.
   */
  activity_worker(activity_worker&& other) noexcept = default;

  /**
   * @brief Replace this worker with another configured worker.
   * @param other Worker whose runtime ownership transfers.
   * @return This worker after replacement.
   */
  auto operator=(activity_worker&& other) noexcept -> activity_worker& = default;

  /**
   * @brief Validate configuration and construct an activity worker.
   * @param repository Durable activity repository owned by the caller.
   * @param registry Activity implementations owned by the caller.
   * @param configuration Worker identity and lease timing policy.
   * @param clock UTC timestamp source.
   * @param identifiers UUIDv7 source.
   * @return Configured worker or an invalid-configuration error.
   */
  [[nodiscard]] static auto create(store::activity_repository& repository, activity_registry& registry,
                                   worker_config configuration, clock_source clock, identifier_source identifiers)
      -> std::expected<activity_worker, error>;

  /**
   * @brief Claim at most one activity and spawn its execution plus heartbeat children.
   * @param scope Structured owner that must outlive the dispatched children.
   * @return `true` when an activity was claimed, `false` when idle, or a dispatch error.
   */
  auto dispatch_one(async::task_scope& scope) -> std::expected<bool, error>;

  /**
   * @brief Say that this worker takes nothing now, so that a pool's queue doesn't wait for it. Its owner calls this
   *        when the worker runs as many activities as it may; the next `dispatch_one` says again what it serves.
   * @return Success, or a store error.
   */
  auto withdraw_offer() -> std::expected<void, error>;

  /**
   * @brief Request cooperative stop for live activities owned by one run.
   * @param run_id Durable owning run identifier.
   * @return Number of matching executions that received the request.
   */
  auto request_stop_run(std::string_view run_id) noexcept -> std::size_t;

  /**
   * @brief Return the number of claimed activities whose execution child is active.
   * @return Current logical activity concurrency.
   */
  [[nodiscard]] auto active() const noexcept -> std::size_t;
};

} // namespace centurion::engine::activity
