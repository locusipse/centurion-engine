/**
 * @file
 * @brief Defines the public durable activity-worker contract.
 *
 * This module connects typed activity handlers to the store-backed claim, heartbeat, cancellation, and completion
 * lifecycle consumed by workflow execution and daemon supervision.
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
};

/** @brief Handler result consumed by the durable activity worker. */
export struct execution_result {
  execution_status                         status_;        /**< Successful or failed disposition. */
  std::optional<std::string>               result_json_;   /**< Canonical success result JSON. */
  std::string                              error_class_;   /**< Stable failure class. */
  std::string                              error_message_; /**< Redacted failure diagnostic. */
  std::optional<std::string>               error_json_;    /**< Canonical structured failure JSON. */
  std::optional<std::chrono::milliseconds> retry_after_;   /**< Relative durable retry delay. */
};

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
};

/** @brief Timing and identity policy for one durable activity worker. */
export struct worker_config {
  std::string                worker_id_;                    /**< Stable worker identity stored in leases. */
  std::chrono::milliseconds  lease_duration_;               /**< Lease duration from claim or heartbeat time. */
  std::chrono::milliseconds  heartbeat_interval_;           /**< Delay between lease renewals. */
  std::optional<std::size_t> result_bytes_reservation_{};   /**< Bounded result capacity requested for each attempt. */
  std::optional<std::size_t> evidence_bytes_reservation_{}; /**< Bounded evidence capacity requested for each attempt. */
  std::function<std::vector<std::string>()>
      resolvable_contracts_{}; /**< Contract rows this host can resolve; unset claims every contract. */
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

/** @brief Polling and admission policy for continuous activity supervision. */
export struct supervisor_config {
  std::size_t               max_concurrency_; /**< Maximum simultaneously executing logical activities. */
  std::chrono::milliseconds poll_interval_;   /**< Delay between durable work scans. */
  /**
   * Invoked after every successful recovery scan, with that scan's summary.
   *
   * Recovery parks work whose external effect it cannot classify, and something has to look at
   * what the durable evidence proves about it. That reader lives above this module -- reconciling
   * extension evidence is `centurion.engine.extension`'s job, and this module must not depend on it -- so
   * the supervisor exposes the seam rather than the policy. A hook that throws is a programming
   * error in the host, not a durable failure, so failures belong inside the hook.
   */
  std::function<void(store::activity_recovery)> after_recovery_{};
};

/** @brief Continuous durable timer, recovery, and activity dispatch supervisor. */
export class activity_supervisor {
  store::activity_repository*        _repository;
  activity_worker*                   _worker;
  supervisor_config                  _configuration;
  clock_source                       _clock;
  std::unique_ptr<async::task_scope> _work_scope;
  bool                               _started{};

  activity_supervisor(store::activity_repository& repository, activity_worker& worker, supervisor_config configuration,
                      clock_source clock, async::executor& executor);

public:
  /** @brief Activity supervisors cannot be copied. */
  activity_supervisor(const activity_supervisor&) = delete;

  /** @brief Activity supervisors cannot be copy-assigned. */
  auto operator=(const activity_supervisor&) -> activity_supervisor& = delete;

  /**
   * @brief Move a supervisor before its run coroutine starts.
   * @param other Supervisor whose ownership transfers.
   */
  activity_supervisor(activity_supervisor&& other) noexcept = default;

  /**
   * @brief Replace this supervisor before either run coroutine starts.
   * @param other Supervisor whose ownership transfers.
   * @return This supervisor after replacement.
   */
  auto operator=(activity_supervisor&& other) noexcept -> activity_supervisor& = default;

  /**
   * @brief Validate policy and create a continuous activity supervisor.
   * @param repository Durable activity and timer repository.
   * @param worker Configured worker used for claims and child dispatch.
   * @param configuration Concurrency bound and durable scan interval.
   * @param clock UTC timestamp source shared with recovery and timers.
   * @param executor Serialized executor owning the supervisor's private work scope.
   * @return Configured supervisor or an invalid-configuration error.
   */
  [[nodiscard]] static auto create(store::activity_repository& repository, activity_worker& worker,
                                   supervisor_config configuration, clock_source clock, async::executor& executor)
      -> std::expected<activity_supervisor, error>;

  /**
   * @brief Poll, recover, and dispatch until the owning task requests cancellation.
   * @return Successful shutdown or a classified durable/child failure.
   */
  auto run() -> async::task<std::expected<void, error>>;
};

} // namespace centurion::engine::activity
