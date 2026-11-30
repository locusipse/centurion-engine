/// @file
/// @brief The store's exported types and repositories.
///
/// Moved from Centurion's `centurion.store` (b98cb4aa): the workflow and activity types and repositories (P2b).
/// Run control, interactions and bundles follow in P2c.
module;

#include <sqlite3.h>

export module centurion.engine.store:api;

export import centurion.engine.store.sqlite;

import std;

namespace centurion::engine::store {

export using sqlite::database;
export using sqlite::database_connection_factory;
export using sqlite::durability;
export using sqlite::error;
export using sqlite::error_code;
export using sqlite::migration_status;
export using sqlite::migrator;
export using sqlite::options;
export using sqlite::timestamp;

/** @brief How an immutable workflow definition entered the engine. */
export enum class workflow_origin {
  builtin,   /**< Shipped with a consumer as a built-in. */
  file,      /**< Loaded from an operator-owned file. */
  generated, /**< Proposed by a model and adopted after validation. */
  imported,  /**< Imported from another installation. */
};

/** @brief Durable lifecycle state of one workflow run. */
export enum class run_status {
  pending,          /**< Created but not yet eligible for evaluation. */
  runnable,         /**< Eligible for workflow evaluation. */
  running,          /**< Currently being evaluated. */
  waiting_activity, /**< Waiting for a durable activity result. */
  waiting_retry,    /**< Waiting for a durable retry timer. */
  waiting_user,     /**< Waiting for an operator response. */
  paused,           /**< Explicitly paused by an operator or policy. */
  suspended,        /**< Suspended after an infrastructure interruption. */
  completed,        /**< Successfully completed terminal state. */
  failed,           /**< Failed terminal state. */
  cancelled,        /**< Cancelled terminal state. */
  nondeterministic, /**< Replay disagreed with committed history. */
};

/** @brief Durable operator intent held independently from run execution status. */
export enum class run_control_intent {
  pause,  /**< Stop new admission and converge to a safe paused boundary. */
  cancel, /**< Fence owned work and converge the owned tree to cancellation. */
};

/** @brief Immutable workflow definition persisted for deterministic replay. */
export struct workflow_definition {
  std::string                id_;                    /**< Definition-version identifier. */
  std::string                name_;                  /**< Human-readable workflow name. */
  std::uint64_t              version_;               /**< Monotonic version within the name. */
  std::string                source_;                /**< Exact frozen Lua source. */
  std::string                source_sha256_;         /**< Lowercase hexadecimal source digest. */
  std::string                lua_version_;           /**< Compatible Lua runtime version. */
  std::string                engine_version_;        /**< Compatible engine replay version. */
  std::string                capabilities_json_;     /**< Declared host capabilities as JSON. */
  std::string                default_policy_json_;   /**< Definition-owned policy defaults as JSON. */
  workflow_origin            origin_;                /**< Definition provenance. */
  std::optional<std::string> created_by_session_id_; /**< Optional authoring session identifier. */
  timestamp                  created_at_;            /**< Definition creation time. */
};

/** @brief Bounded workflow-definition metadata safe for discovery pages. */
export struct workflow_definition_summary {
  std::string     id_;             /**< Definition-version identifier. */
  std::string     name_;           /**< Human-readable workflow name. */
  std::uint64_t   version_;        /**< Monotonic version within the name. */
  std::string     source_sha256_;  /**< Lowercase hexadecimal source digest. */
  std::string     lua_version_;    /**< Compatible Lua runtime version. */
  std::string     engine_version_; /**< Compatible engine replay version. */
  workflow_origin origin_;         /**< Definition provenance. */
  timestamp       created_at_;     /**< Definition creation time. */
};

/** @brief Bundle admission committed with the run and the request row it is fenced to. */
export struct new_bundle_admission {
  std::string bundle_id_; /**< Frozen host-installed bundle that admitted the run. */
  std::string principal_; /**< Principal the admitting request was made under; must equal the request scope. */
};

/**
 * @brief Idempotency key for one engine operation (ADR-0002).
 *
 * A retried operation with the same scope and key replays the recorded outcome; reusing the key for another
 * operation or another request digest is a conflict. A consumer maps its own request identity onto this, for
 * example an authenticated principal as the scope and its request id as the key.
 */
export struct request_identity {
  std::string scope_;            /**< Opaque scope, such as a principal; 1 to 512 bytes. */
  std::string key_;              /**< The caller's request key within the scope; 1 to 256 bytes. */
  std::string operation_digest_; /**< Lowercase hexadecimal SHA-256 of the canonical request. */
};

/** @brief Deterministic refusal recorded with its request, so a retry replays the same failure. */
export struct request_failure {
  std::string error_code_;    /**< Stable machine-readable code, such as `not_found`. */
  std::string error_message_; /**< Redacted human-readable message. */
};

/** @brief What `workflow_repository::reconcile_builtin` did. */
export enum class builtin_reconciliation {
  inserted,  /**< The definition was absent and is now stored. */
  unchanged, /**< An identical definition was already stored. */
};

/** @brief Non-suspending builder for the first event payload of a run created under a request identity. */
export using started_payload_factory = std::function<std::expected<std::string, error>(const workflow_definition& definition)>;

/** @brief Input for atomically creating a run and its first history event. */
export struct new_workflow_run {
  std::string                id_;                    /**< New run identifier. */
  std::string                definition_id_;         /**< Frozen definition-version identifier. */
  std::optional<std::string> parent_run_id_;         /**< Optional owning parent run. */
  std::optional<std::string> root_run_id_;           /**< Root run, or empty to derive it from lineage. */
  std::optional<std::string> continued_from_run_id_; /**< Optional preceding history generation. */
  std::uint64_t              history_generation_{};  /**< Generation within the root lineage. */
  std::optional<std::string> parent_command_key_;    /**< Parent command that created this run. */
  std::string                input_json_;            /**< Validated workflow input as JSON. */
  std::string                policy_snapshot_json_;  /**< Immutable effective policy as JSON. */
  std::string                budget_snapshot_json_;  /**< Immutable effective budgets as JSON. */
  bool                       auto_resume_{true};     /**< Whether startup recovery may resume the run. */
  std::string                event_id_;              /**< Identifier for the initial event. */
  std::string                correlation_id_;        /**< Cross-run correlation identifier. */
  std::string                started_payload_json_;  /**< Versioned initial event payload as JSON. */
  timestamp                  created_at_;            /**< Shared run and initial-event creation time. */
};

/** @brief Current durable projection of one workflow run. */
export struct workflow_run {
  std::string                       id_;                      /**< Run identifier. */
  std::string                       definition_id_;           /**< Frozen definition-version identifier. */
  std::optional<std::string>        parent_run_id_;           /**< Optional parent run. */
  std::string                       root_run_id_;             /**< Root run in this execution tree. */
  std::optional<std::string>        continued_from_run_id_;   /**< Optional preceding history generation. */
  std::uint64_t                     history_generation_;      /**< Generation within the root lineage. */
  std::optional<std::string>        parent_command_key_;      /**< Parent command that created this run. */
  run_status                        status_;                  /**< Current durable lifecycle state. */
  std::string                       input_json_;              /**< Validated workflow input as JSON. */
  std::optional<std::string>        result_json_;             /**< Terminal success result as JSON. */
  std::optional<std::string>        error_json_;              /**< Terminal or suspension error as JSON. */
  std::string                       policy_snapshot_json_;    /**< Immutable effective policy as JSON. */
  std::string                       budget_snapshot_json_;    /**< Immutable effective budgets as JSON. */
  bool                              auto_resume_;             /**< Whether startup recovery may resume the run. */
  std::optional<run_control_intent> control_intent_;          /**< Current durable operator intent. */
  std::uint64_t                     control_generation_;      /**< Monotonic accepted-control generation. */
  std::optional<std::string>        control_origin_run_id_;   /**< Directly controlled root that propagated intent. */
  std::optional<timestamp>          control_requested_at_;    /**< Current control acceptance time. */
  std::uint64_t                     cancellation_generation_; /**< Authoritative cancellation fence. */
  std::uint64_t                     replay_count_;            /**< Completed deterministic replay evaluations. */
  std::uint64_t                     resume_count_;            /**< Completed interruption recoveries. */
  std::uint64_t                     last_event_sequence_;     /**< Latest committed history sequence. */
  std::optional<timestamp>          started_at_;              /**< First transition to running. */
  std::optional<timestamp>          suspended_at_;            /**< Most recent suspension time. */
  std::optional<timestamp>          completed_at_;            /**< Terminal transition time. */
  timestamp                         created_at_;              /**< Run creation time. */
  timestamp                         updated_at_;              /**< Latest projection update time. */
};

/** @brief One immutable event in a workflow run's ordered history. */
export struct workflow_event {
  std::string                id_;                 /**< Event identifier. */
  std::string                run_id_;             /**< Owning run identifier. */
  std::uint64_t              sequence_;           /**< Strictly increasing per-run sequence. */
  std::string                event_type_;         /**< Stable event discriminator. */
  std::optional<std::string> command_key_;        /**< Related deterministic command key. */
  std::optional<std::string> activity_id_;        /**< Related durable activity identifier. */
  std::optional<std::string> interaction_id_;     /**< Related durable interaction identifier. */
  std::optional<std::string> causation_event_id_; /**< Direct causal event identifier. */
  std::string                correlation_id_;     /**< Cross-run correlation identifier. */
  std::string                payload_json_;       /**< Versioned event payload as JSON. */
  timestamp                  created_at_;         /**< Event commit time. */
};

/** @brief Optimistic request to change a run and append its corresponding event. */
export struct run_transition {
  std::string                run_id_;             /**< Run to transition. */
  run_status                 expected_status_;    /**< State the caller observed. */
  std::uint64_t              expected_sequence_;  /**< Latest sequence the caller observed. */
  run_status                 target_status_;      /**< Requested next state. */
  std::optional<std::string> result_json_;        /**< Optional terminal success result as JSON. */
  std::optional<std::string> error_json_;         /**< Optional terminal or suspension error as JSON. */
  std::string                event_id_;           /**< New event identifier. */
  std::string                event_type_;         /**< Stable event discriminator. */
  std::optional<std::string> command_key_;        /**< Related deterministic command key. */
  std::optional<std::string> activity_id_;        /**< Related durable activity identifier. */
  std::optional<std::string> causation_event_id_; /**< Direct causal event identifier. */
  std::string                correlation_id_;     /**< Cross-run correlation identifier. */
  std::string                payload_json_;       /**< Versioned event payload as JSON. */
  bool                       record_replay_{};    /**< Increment the completed evaluation counter. */
  timestamp                  created_at_;         /**< Projection and event update time. */
};

/**
 * @brief Request to append one immutable history event without changing a run's status.
 *
 * Every other append in this repository rides a status transition, because until now every durable
 * decision *was* a status change. A journaled liveness-hold decision is not: the run keeps running,
 * and what it records is a fact about who retains the host, not about where the run has got to
 * (ADR-0054). `transition_run` cannot express it -- `transition_allowed` refuses `from == to` by
 * construction, and weakening that rule to admit a self-transition would open every state machine
 * in the store to a no-op edge for the sake of one caller.
 *
 * The append is optimistic on exactly the same terms as a transition: the caller states the status
 * and sequence it observed, and the commit fails with `conflict` when either moved. A run carrying
 * durable control intent is refused outright, so an append can never slip past a pause or a cancel
 * that a control transaction is in the middle of applying.
 */
export struct run_event_append {
  std::string   run_id_;            /**< Run whose history is appended to. */
  run_status    expected_status_;   /**< Non-terminal status the caller observed. */
  std::uint64_t expected_sequence_; /**< Latest sequence the caller observed. */
  std::string   event_id_;          /**< New event identifier. */
  std::string   event_type_;        /**< Stable event discriminator. */
  std::string   correlation_id_;    /**< Cross-run correlation identifier. */
  std::string   payload_json_;      /**< Versioned event payload as JSON. */
  timestamp     created_at_;        /**< Event commit time. */
};

/**
 * @brief Post-commit callback invoked after a successful event append.
 *
 * Called synchronously on the committing thread immediately after a
 * transaction that appended run events commits successfully.  Must be
 * non-blocking and must never re-enter the store.
 *
 * @note @p run_id is valid only for the duration of the call.
 */
export using event_hook = std::function<void(std::string_view run_id, std::uint64_t sequence)>;

/** @brief Observation hook invoked whenever a workflow definition lookup is performed. */
export using definition_lookup_hook = std::function<void()>;

/** @brief Typed access to workflow definitions, run projections, and history. */
export class workflow_repository {
  database*              _database;
  mutable std::mutex     _hook_mutex;
  event_hook             _hook;
  definition_lookup_hook _definition_lookup_hook;

public:
  /**
   * @brief Attach a repository to an open database handle.
   * @param target Database that must outlive this repository.
   * @param hook   Optional post-commit callback; invoked after each successful event append.
   * @param definition_hook Optional observation callback invoked for each definition lookup.
   */
  explicit workflow_repository(database& target, event_hook hook = {}, definition_lookup_hook definition_hook = {}) noexcept;

  /**
   * @brief Persist one immutable workflow definition.
   * @param definition Complete frozen definition record.
   * @return Success or a classified uniqueness, validation, or SQLite error.
   */
  auto insert_definition(const workflow_definition& definition) -> std::expected<void, error>;

  /**
   * @brief Look up a workflow definition by identifier.
   * @param id Definition-version identifier.
   * @return Matching record, empty when absent, or a classified store error.
   */
  [[nodiscard]] auto definition(std::string_view id) const -> std::expected<std::optional<workflow_definition>, error>;

  /**
   * @brief Read a bounded stable page of workflow-definition summaries.
   * @param after_id Optional exclusive cursor identifying the prior page's final definition.
   * @param limit Maximum rows, from one through 101.
   * @return Summaries ordered by name, version, and identifier, or a classified error.
   *
   * The query deliberately excludes source, policy, capability, and authoring-session
   * columns so discovery cannot allocate or expose definition bodies.
   */
  [[nodiscard]] auto definitions_page(std::optional<std::string_view> after_id, std::size_t limit) const
      -> std::expected<std::vector<workflow_definition_summary>, error>;

  /**
   * @brief Atomically create a pending run and its `workflow.started` event.
   *
   * Runs in a `writer_transaction`, so inside a caller's transaction it joins it (ADR-0004).
   *
   * @param request Frozen run input and initial event metadata.
   * @param idempotency Optional request identity (ADR-0002) whose replay decision and outcome
   *                    share this transaction; the operation is `run.start`, or `bundle.start`
   *                    with a bundle admission.
   * @param payload_factory Optional non-suspending payload builder invoked after
   *                        definition validation while the transaction is held.
   * @param deterministic_failure Optional refusal to record under @p idempotency
   *                              instead of creating domain rows.
   * @param bundle_admission Optional bundle admission committed in the same transaction as
   *                         the run, its request row and its owner row (ADR-0003); it
   *                         requires a request identity whose scope is the principal.
   * @return Created (or replayed) projection, or a classified store error. A recorded or
   *         replayed refusal is `invalid_state` with the message `"<code>\n<message>"`.
   */
  auto create_run(const new_workflow_run& request, std::optional<request_identity> idempotency = std::nullopt,
                  started_payload_factory             payload_factory       = {},
                  std::optional<request_failure>      deterministic_failure = std::nullopt,
                  std::optional<new_bundle_admission> bundle_admission      = std::nullopt) -> std::expected<workflow_run, error>;

  /**
   * @brief Store a consumer's built-in definition, or confirm it is already stored unchanged (ADR-0006).
   *
   * Insert when absent; accept when the stored definition is identical in everything frozen
   * (name, version, source and digest, Lua and engine versions, capabilities, default policy,
   * origin); otherwise refuse with `conflict`, because a frozen definition never changes.
   *
   * @param definition The built-in definition, including frozen older versions.
   * @return What was done, or a classified error.
   */
  auto reconcile_builtin(const workflow_definition& definition) -> std::expected<builtin_reconciliation, error>;

  /**
   * @brief Atomically transition a run and append the corresponding event.
   * @param request Optimistic state, sequence, projection, and event values.
   * @return Updated projection or a conflict, invalid-state, or store error.
   */
  auto transition_run(const run_transition& request) -> std::expected<workflow_run, error>;

  /**
   * @brief Atomically append one history event to a running run, leaving its status unchanged.
   * @param request Optimistic status/sequence and the event values to commit.
   * @return Updated projection, or a conflict, invalid-state, or store error.
   */
  auto append_run_event(const run_event_append& request) -> std::expected<workflow_run, error>;

  /**
   * @brief Look up the current projection of a workflow run.
   * @param id Run identifier.
   * @return Matching projection, empty when absent, or a classified store error.
   */
  [[nodiscard]] auto run(std::string_view id) const -> std::expected<std::optional<workflow_run>, error>;

  /**
   * @brief List every non-terminal workflow projection for startup recovery.
   * @return Runs ordered by creation time and identifier, or a store error.
   */
  [[nodiscard]] auto non_terminal_runs() const -> std::expected<std::vector<workflow_run>, error>;

  /**
   * @brief List runnable workflow projections for deterministic worker admission.
   * @return Runnable runs ordered by creation time and identifier, or a store error.
   */
  [[nodiscard]] auto runnable_runs() const -> std::expected<std::vector<workflow_run>, error>;

  /**
   * @brief Read committed run events after an exclusive sequence cursor.
   * @param run_id Owning run identifier.
   * @param after_sequence Exclusive lower sequence bound.
   * @return Ordered matching events or a classified store error.
   */
  [[nodiscard]] auto events(std::string_view run_id, std::uint64_t after_sequence = 0) const
      -> std::expected<std::vector<workflow_event>, error>;

  /**
   * @brief Detach the post-commit event hook.
   *
   * Prevents new invocations from starting: after this call returns, threads
   * that do not already hold a snapshot of the hook will not begin invoking it.
   * However, this call does NOT wait for in-flight invocations to complete.
   * Any thread that snapshotted the hook before clear_event_hook was called may
   * still invoke it after this returns.
   *
   * Thread-safe with respect to concurrent write operations: a per-repository
   * mutex serialises the snapshot copy in each commit path against this detach
   * call, so this is safe to call while commits are in flight on other threads.
   * Intended for use during shutdown before quiescing the notifier.
   */
  auto clear_event_hook() noexcept -> void;
};

/** @brief External-effect safety class governing activity recovery. */
export enum class activity_effect {
  pure,         /**< No external effect; always safe to execute again. */
  idempotent,   /**< Repetition is safe under the activity idempotency key. */
  reconcilable, /**< Ambiguous execution requires a type-specific reconciler. */
  at_most_once, /**< Ambiguous execution must not be repeated automatically. */
  unsafe,       /**< Execution has no safe automatic recovery contract. */
};

/** @brief Durable lifecycle state of one logical activity. */
export enum class activity_status {
  pending,                 /**< Durable intent is ready to be claimed. */
  running,                 /**< Owned by one live lease generation. */
  waiting_retry,           /**< Waiting for a durable retry timestamp. */
  waiting_user,            /**< Waiting for explicit operator input. */
  completed,               /**< Successfully completed terminal state. */
  failed,                  /**< Permanently failed terminal state. */
  cancelled,               /**< Cancelled terminal state. */
  abandoned,               /**< Explicitly abandoned terminal state. */
  reconciliation_required, /**< Ambiguous effect requires reconciliation. */
};

/** @brief External dispatch progress recorded for one activity attempt. */
export enum class dispatch_state {
  not_dispatched, /**< No external dispatch has been attempted. */
  dispatched,     /**< Dispatch was attempted without acknowledgement. */
  acknowledged,   /**< The external target acknowledged dispatch. */
  ambiguous,      /**< Dispatch outcome cannot currently be determined. */
};

/** @brief Durable outcome state of one concrete activity attempt. */
export enum class attempt_status {
  running,   /**< Attempt currently owns the activity lease. */
  completed, /**< Attempt successfully completed. */
  failed,    /**< Attempt returned a classified failure. */
  cancelled, /**< Attempt was cancelled. */
  abandoned, /**< Attempt lease expired or its worker disappeared. */
};

/**
 * @brief Frozen implementation-contract tuple an activity was admitted under.
 *
 * Every field participates in identity: two tuples that differ anywhere describe two different
 * contracts, so installing a redefined implementation can never be mistaken for the contract an
 * already-persisted activity resolved.
 */
export struct activity_contract_identity {
  std::string     namespace_;                       /**< Owning integration namespace. */
  std::string     name_;                            /**< Activity name, unique within the namespace. */
  std::uint32_t   version_{1};                      /**< Monotonic contract version. */
  std::string     qualified_name_;                  /**< `namespace.name@version`, equal to the activity type. */
  std::string     input_schema_digest_;             /**< Lowercase hexadecimal accepted-input schema digest. */
  std::string     result_schema_digest_;            /**< Lowercase hexadecimal produced-result schema digest. */
  bool            result_nullable_{};               /**< Whether a null successful result is schema-valid. */
  activity_effect effect_{activity_effect::unsafe}; /**< Frozen external-effect safety class. */
  std::string     required_capabilities_json_;      /**< Canonical sorted JSON array of required capabilities. */
  std::size_t     max_concurrent_attempts_{1};      /**< Live handler-instance ceiling frozen at admission. */

  /**
   * @brief Compare every frozen contract field for exact equality.
   * @param other Contract identity compared against this one.
   * @return `true` when every field matches.
   */
  [[nodiscard]] auto operator==(const activity_contract_identity& other) const -> bool = default;
};

/** @brief Durable immutable contract row referenced by scheduled activities. */
export struct activity_contract {
  std::string                id_;            /**< Contract row identifier. */
  activity_contract_identity identity_;      /**< Frozen contract tuple. */
  timestamp                  recorded_at_{}; /**< First admission time of this exact tuple. */
};

/** @brief Request to record, or recover, one immutable activity contract row. */
export struct record_activity_contract_request {
  std::string                id_;            /**< Identifier used only when this exact tuple is new. */
  activity_contract_identity identity_;      /**< Frozen contract tuple. */
  timestamp                  recorded_at_{}; /**< Admission time used only on first record. */
};

/** @brief One persisted contract that no live implementation can currently resolve. */
export struct unavailable_activity_contract {
  activity_contract contract_;             /**< Persisted contract nothing currently implements. */
  std::size_t       blocked_activities_{}; /**< Non-terminal activities pinned to this contract. */
  std::size_t       blocked_runs_{};       /**< Distinct runs those activities belong to. */
};

/** @brief Current durable projection of one logical activity. */
export struct activity {
  std::string                id_;                         /**< Activity identifier. */
  std::string                run_id_;                     /**< Scheduling workflow run. */
  std::string                command_key_;                /**< Stable replay identity. */
  std::string                activity_type_;              /**< Registered activity type. */
  activity_effect            effect_;                     /**< External-effect safety class. */
  std::optional<std::string> idempotency_key_;            /**< External idempotency key, when supported. */
  std::string                reconciliation_policy_json_; /**< Frozen reconciliation policy as JSON. */
  std::string                late_result_policy_json_;    /**< Frozen late-result policy as JSON. */
  activity_status            status_;                     /**< Current durable lifecycle state. */
  std::string                input_json_;                 /**< Canonical activity input as JSON. */
  std::string                input_sha256_;               /**< Lowercase hexadecimal input digest. */
  std::optional<std::string> result_json_;                /**< Successful result as JSON. */
  std::optional<std::string> error_json_;                 /**< Latest classified error as JSON. */
  std::string                retry_policy_json_;          /**< Frozen retry policy as JSON. */
  std::optional<timestamp>   timeout_at_;                 /**< Overall activity deadline. */
  std::optional<timestamp>   next_attempt_at_;            /**< Earliest durable retry time. */
  std::optional<std::string> lease_owner_;                /**< Current worker identity. */
  std::optional<timestamp>   lease_expires_at_;           /**< Current lease deadline. */
  std::optional<timestamp>   heartbeat_at_;               /**< Latest accepted heartbeat. */
  std::uint64_t              lease_generation_;           /**< Monotonic ownership generation. */
  std::uint64_t              cancellation_generation_;    /**< Owning run fence captured at schedule time. */
  std::uint64_t              attempt_count_;              /**< Number of attempts started. */
  timestamp                  created_at_;                 /**< Durable intent creation time. */
  std::optional<timestamp>   started_at_;                 /**< First claim time. */
  std::optional<timestamp>   completed_at_;               /**< Terminal completion time. */
  std::optional<std::string> contract_id_;                /**< Pinned contract row; empty for legacy builtin activities. */
};

/** @brief Durable record of one concrete activity execution attempt. */
export struct activity_attempt {
  std::string                id_;               /**< Attempt identifier. */
  std::string                activity_id_;      /**< Parent activity identifier. */
  std::uint64_t              ordinal_;          /**< Monotonic attempt number. */
  std::string                worker_id_;        /**< Executing worker identity. */
  std::uint64_t              lease_generation_; /**< Activity generation claimed by this attempt. */
  dispatch_state             dispatch_;         /**< External dispatch progress. */
  attempt_status             status_;           /**< Current attempt outcome. */
  std::optional<std::string> error_class_;      /**< Stable classified failure, when present. */
  std::optional<std::string> error_message_;    /**< Redacted human-readable failure. */
  std::optional<timestamp>   retry_after_at_;   /**< Provider or engine retry time. */
  timestamp                  started_at_;       /**< Attempt start time. */
  std::optional<timestamp>   heartbeat_at_;     /**< Latest accepted heartbeat. */
  std::optional<timestamp>   completed_at_;     /**< Terminal attempt time. */
};

/** @brief Request to atomically schedule one sequential durable activity. */
export struct schedule_activity_request {
  std::string                id_;                         /**< New activity identifier. */
  std::string                run_id_;                     /**< Scheduling workflow run. */
  std::string                command_key_;                /**< Stable replay command key. */
  std::string                activity_type_;              /**< Registered activity type. */
  activity_effect            effect_;                     /**< External-effect safety class. */
  std::optional<std::string> idempotency_key_;            /**< External idempotency key, when supported. */
  std::string                reconciliation_policy_json_; /**< Frozen reconciliation policy as JSON. */
  std::string                late_result_policy_json_;    /**< Frozen late-result policy as JSON. */
  std::string                input_json_;                 /**< Canonical input as JSON. */
  std::string                input_sha256_;               /**< Lowercase hexadecimal input digest. */
  std::string                retry_policy_json_;          /**< Frozen retry policy as JSON. */
  std::optional<timestamp>   timeout_at_;                 /**< Optional overall deadline. */
  run_status                 expected_run_status_;        /**< Scheduling run state observed by the caller. */
  std::uint64_t              expected_run_sequence_;      /**< Latest run event observed by the caller. */
  std::string                event_id_;                   /**< `activity.scheduled` event identifier. */
  std::string                correlation_id_;             /**< Cross-run correlation identifier. */
  std::string                event_payload_json_;         /**< Versioned scheduled-event payload as JSON. */
  timestamp                  created_at_;                 /**< Shared activity and event creation time. */
  std::optional<std::string> contract_id_{};              /**< Pinned contract row; empty schedules a legacy builtin activity. */
};

/** @brief Worker request to claim the next eligible durable activity. */
export struct claim_activity_request {
  std::string                worker_id_;                    /**< Worker acquiring the lease. */
  std::string                attempt_id_;                   /**< Identifier for the new concrete attempt. */
  timestamp                  now_;                          /**< Claim decision time. */
  timestamp                  lease_expires_at_;             /**< Exclusive lease deadline. */
  std::optional<std::size_t> result_bytes_reservation_{};   /**< Bounded canonical result capacity for this attempt. */
  std::optional<std::size_t> evidence_bytes_reservation_{}; /**< Bounded canonical evidence capacity for this attempt. */
  std::optional<std::vector<std::string>>
      resolvable_contracts_{}; /**< Contract rows this worker can resolve; empty filter claims any contract. */
};

/** @brief Frozen or legacy-unbounded budget projection for one root workflow run. */
export struct run_resource_budget {
  std::string                run_id_;                       /**< Root run owning the shared capacity. */
  std::string                policy_fingerprint_;           /**< Redacted frozen-policy fingerprint. */
  bool                       legacy_unbounded_{};           /**< Whether this predates durable resource accounting. */
  std::optional<std::size_t> input_bytes_ceiling_;          /**< Shared canonical input-byte ceiling. */
  std::optional<std::size_t> result_bytes_ceiling_;         /**< Shared canonical result-byte ceiling. */
  std::optional<std::size_t> evidence_bytes_ceiling_;       /**< Shared canonical evidence-byte ceiling. */
  std::optional<std::size_t> activity_concurrency_ceiling_; /**< Shared live-reservation ceiling. */
  std::optional<std::size_t> attempt_ceiling_;              /**< Shared admitted-attempt ceiling. */
  std::optional<timestamp>   run_deadline_at_;              /**< Absolute root-run admission deadline. */
  std::size_t                input_bytes_used_{};           /**< Settled input-byte usage. */
  std::size_t                result_bytes_used_{};          /**< Settled result-byte usage. */
  std::size_t                evidence_bytes_used_{};        /**< Settled evidence-byte usage. */
  std::size_t                settled_attempts_{};           /**< Number of fenced settlements. */
};

/** @brief Durable per-attempt capacity retained through settlement or uncertainty. */
export struct activity_attempt_resource_reservation {
  std::string attempt_id_;                /**< Concrete attempt identity. */
  std::string run_id_;                    /**< Root run sharing this reservation. */
  std::size_t input_bytes_reserved_{};    /**< Canonical input bytes charged while pending. */
  std::size_t result_bytes_reserved_{};   /**< Canonical result bytes charged while pending. */
  std::size_t evidence_bytes_reserved_{}; /**< Canonical evidence bytes charged while pending. */
  std::string status_;                    /**< `reserved`, `settled`, or `uncertain`. */
};

/** @brief Activity and attempt atomically created by one successful claim. */
export struct activity_claim {
  activity                                             activity_;    /**< Claimed logical activity projection. */
  activity_attempt                                     attempt_;     /**< New concrete attempt record. */
  std::optional<activity_attempt_resource_reservation> reservation_; /**< Durable reservation, when the root is budgeted. */
};

/** @brief Authoritative bounded settlement of an uncertain concrete attempt. */
export struct reconcile_activity_resource_request {
  std::string attempt_id_;               /**< Attempt whose unknown consumption was externally verified. */
  std::size_t input_bytes_used_{};       /**< Verified canonical input consumption. */
  std::size_t result_bytes_used_{};      /**< Verified canonical result consumption. */
  std::size_t evidence_bytes_used_{};    /**< Verified canonical evidence consumption. */
  std::string completion_evidence_json_; /**< Canonical evidence for the authoritative finding. */
  timestamp   settled_at_;               /**< Authority observation time. */
};

/** @brief Fenced heartbeat request for one running activity attempt. */
export struct activity_heartbeat {
  std::string   activity_id_;      /**< Running activity identifier. */
  std::string   attempt_id_;       /**< Current attempt identifier. */
  std::string   worker_id_;        /**< Current lease owner. */
  std::uint64_t lease_generation_; /**< Current ownership generation. */
  timestamp     now_;              /**< Heartbeat observation time. */
  timestamp     lease_expires_at_; /**< Extended exclusive lease deadline. */
};

/** @brief Fenced update to one attempt's external dispatch progress. */
export struct activity_dispatch {
  std::string    activity_id_;      /**< Running activity identifier. */
  std::string    attempt_id_;       /**< Current attempt identifier. */
  std::string    worker_id_;        /**< Current lease owner. */
  std::uint64_t  lease_generation_; /**< Current ownership generation. */
  dispatch_state state_;            /**< New forward-only dispatch state. */
  timestamp      observed_at_;      /**< Dispatch observation time. */
};

/** @brief Fenced successful completion request for one activity attempt. */
export struct complete_activity_request {
  std::string   activity_id_;        /**< Running activity identifier. */
  std::string   attempt_id_;         /**< Current attempt identifier. */
  std::string   worker_id_;          /**< Current lease owner. */
  std::uint64_t lease_generation_;   /**< Current ownership generation. */
  std::string   result_json_;        /**< Successful activity result as JSON. */
  std::string   evidence_json_{};    /**< Canonical non-secret completion evidence. */
  std::string   event_id_;           /**< `activity.completed` event identifier. */
  std::string   correlation_id_;     /**< Cross-run correlation identifier. */
  std::string   event_payload_json_; /**< Versioned completed-event payload as JSON. */
  timestamp     completed_at_;       /**< Shared attempt, activity, and event completion time. */
};

/** @brief Fenced failed-attempt request with optional durable retry. */
export struct fail_activity_request {
  std::string                activity_id_;        /**< Running activity identifier. */
  std::string                attempt_id_;         /**< Current attempt identifier. */
  std::string                worker_id_;          /**< Current lease owner. */
  std::uint64_t              lease_generation_;   /**< Current ownership generation. */
  std::string                error_class_;        /**< Stable failure classification. */
  std::string                error_message_;      /**< Redacted human-readable failure. */
  std::string                error_json_;         /**< Canonical structured failure as JSON. */
  std::optional<std::string> timer_id_;           /**< Durable retry timer identifier. */
  std::optional<timestamp>   retry_at_;           /**< Requested retry time, when retryable. */
  std::string                event_id_;           /**< Failure-disposition event identifier. */
  std::string                correlation_id_;     /**< Cross-run correlation identifier. */
  std::string                event_payload_json_; /**< Versioned failure event payload as JSON. */
  timestamp                  failed_at_;          /**< Shared attempt and event failure time. */
  /**
   * Park the activity in `reconciliation_required` instead of asserting a terminal failure.
   *
   * A handler that already admitted an effect and then failed leaves an outcome nobody observed.
   * Recording that as `failed` would claim proof the runtime does not have and would hide a
   * surviving effect, so the caller sets this when the classified failure is real but the effect's
   * outcome is not. The classified failure stays durably inspectable either way; only the terminal
   * assertion and any automatic retry are withheld.
   *
   * The store honours this only where repeating the effect is unsafe (ADR-0046). A `pure` or
   * `idempotent` activity keeps its frozen contract that repetition is safe and is routed by the
   * ordinary retry rules, exactly as `recover_expired` returns one to `pending` on the same durable
   * shape; parking it here would make identical evidence resolve differently depending on whether
   * the worker returned or its host died.
   */
  bool unresolved_{};
};

/** @brief Authoritative request to cancel a non-terminal activity. */
export struct cancel_activity_request {
  std::string activity_id_;        /**< Activity to cancel. */
  std::string reason_;             /**< Operator or policy cancellation reason. */
  std::string event_id_;           /**< `activity.cancelled` event identifier. */
  std::string correlation_id_;     /**< Cross-run correlation identifier. */
  std::string event_payload_json_; /**< Versioned cancelled-event payload as JSON. */
  timestamp   cancelled_at_;       /**< Cancellation commit time. */
};

/** @brief Durable lifecycle state of a retry timer. */
export enum class timer_status {
  pending,   /**< Waiting for its UTC deadline. */
  fired,     /**< Deadline processed and activity made claimable. */
  cancelled, /**< Cancelled because the activity became terminal. */
};

/** @brief Durable retry timer associated with one activity. */
export struct durable_timer {
  std::string              id_;          /**< Timer identifier. */
  std::string              activity_id_; /**< Owning activity identifier. */
  timestamp                fire_at_;     /**< UTC deadline. */
  timer_status             status_;      /**< Current durable timer state. */
  timestamp                created_at_;  /**< Timer creation time. */
  std::optional<timestamp> fired_at_;    /**< Actual processing time. */
};

/** @brief Summary of expired leases reconciled by one recovery scan. */
export struct activity_recovery {
  std::size_t retryable_;               /**< Pure or idempotent activities returned to pending. */
  std::size_t reconciliation_required_; /**< Ambiguous effects stopped for reconciliation. */
  std::size_t proven_{};                /**< Expired attempts whose terminal evidence already proves an outcome. */
  std::size_t admitted_effects_{};      /**< Expired attempts that admitted an effect whose outcome is unknown. */
};

/**
 * @brief Classification of one published durable effect record (ADR-0045).
 *
 * An `intent` commits before its effect starts, which is what makes the absence of one a proof
 * that the effect never started. A `checkpoint` records live progress or process identity for an
 * already-admitted effect, and `evidence` records what that effect actually did.
 */
export enum class effect_record_kind {
  intent,     /**< Declares an effect that is about to start; commits before the effect. */
  checkpoint, /**< Records live progress or process identity for an admitted effect. */
  evidence,   /**< Records the observed outcome of an admitted effect. */
};

/** @brief Whether a published record admitted an effect or only documents a prior one. */
export enum class effect_record_disposition {
  admitted,    /**< Published under a current fence; may admit an effect. */
  documentary, /**< Published under an obsolete fence; documents a prior effect without reviving eligibility. */
};

/**
 * @brief Durable typed identity of a process started for one effect operation.
 *
 * A pid alone is never ownership. The start token separates a reused pid from the original
 * process, the group establishes process-tree ownership, and the record's operation key names the
 * operation the process was started for; ownership requires all of them to agree.
 */
export struct effect_process_identity {
  std::int64_t pid_{};         /**< Operating-system process identifier. */
  std::string  start_token_;   /**< Host-supplied token distinguishing a reused pid. */
  std::string  process_group_; /**< Process-tree ownership evidence. */

  /**
   * @brief Compare every identity component for exact equality.
   * @param other Identity compared against this one.
   * @return `true` when every component matches.
   */
  [[nodiscard]] auto operator==(const effect_process_identity& other) const -> bool = default;
};

/**
 * @brief Immutable durable record of one fenced extension effect operation.
 *
 * Identity is the owning attempt plus the caller-chosen operation key. Keys are attempt-scoped
 * rather than activity-scoped so a retry reusing the same logical key never inherits the previous
 * attempt's intent; cross-attempt reasoning belongs to the reconciler's activity-scoped read.
 */
export struct activity_effect_record {
  std::string                            id_;             /**< Effect record identifier. */
  std::string                            activity_id_;    /**< Owning logical activity. */
  std::string                            attempt_id_;     /**< Concrete publishing attempt. */
  std::string                            operation_key_;  /**< Caller-chosen key, unique within the attempt. */
  effect_record_kind                     kind_;           /**< Intent, checkpoint, or evidence. */
  std::string                            content_json_;   /**< Canonical non-secret record content as JSON. */
  std::string                            content_sha256_; /**< Lowercase hexadecimal digest of the canonical content. */
  std::uint64_t                          cancellation_generation_{}; /**< Run cancellation fence observed at publication. */
  std::uint64_t                          lease_generation_{};        /**< Ownership fence observed at publication. */
  effect_record_disposition              disposition_{};             /**< Whether the publication admitted an effect. */
  bool                                   terminal_{};        /**< Whether this evidence proves the effect's final outcome. */
  std::optional<effect_process_identity> process_identity_;  /**< Process identity, on a process-start checkpoint. */
  std::optional<std::string>             staged_object_key_; /**< Runtime-owned staging this record references. */
  timestamp                              published_at_{};    /**< Durable commit time. */

  /**
   * @brief Compare every published field for exact equality.
   * @param other Record compared against this one.
   * @return `true` when every field matches.
   */
  [[nodiscard]] auto operator==(const activity_effect_record& other) const -> bool = default;
};

/**
 * @brief Fenced request to publish one durable effect record.
 *
 * The two expected generations are compared against the owning activity. A current fence admits
 * the record; an obsolete fence refuses an `intent` or `checkpoint` and records `evidence` as
 * documentary, so late knowledge of a real effect is never discarded to keep the fence tidy.
 */
export struct publish_effect_record_request {
  std::string        id_;                                      /**< Identifier used only when this key is new. */
  std::string        activity_id_;                             /**< Owning logical activity. */
  std::string        attempt_id_;                              /**< Publishing attempt, which must belong to the activity. */
  std::string        operation_key_;                           /**< Caller-chosen key, unique within the attempt. */
  effect_record_kind kind_{};                                  /**< Intent, checkpoint, or evidence. */
  std::string        content_json_;                            /**< Canonical non-secret content as JSON. */
  std::string        content_sha256_;                          /**< Digest that must equal the canonical content's. */
  std::uint64_t      expected_cancellation_generation_{};      /**< Run cancellation fence the caller believes it holds. */
  std::uint64_t      expected_lease_generation_{};             /**< Ownership fence the caller believes it holds. */
  bool               terminal_{};                              /**< Only an `evidence` record may prove a final outcome. */
  std::optional<effect_process_identity> process_identity_{};  /**< Only a `checkpoint` may carry process identity. */
  std::optional<std::string>             staged_object_key_{}; /**< Runtime-owned staging this record references. */
  timestamp                              published_at_{};      /**< Publication time used only on first record. */
};

/** @brief Committed effect record plus whether the publication was an exact repeat. */
export struct published_effect_record {
  activity_effect_record record_;     /**< The durably committed record. */
  bool                   replayed_{}; /**< `true` when an identical record was already committed. */
};

/**
 * @brief Request to accept an outcome that committed evidence already proves (ADR-0045).
 *
 * This is the terminal half of reconciliation, and it is fenced on the activity being parked in
 * `reconciliation_required` rather than on holding a lease: the attempt that produced the proof no
 * longer owns one. Acceptance is deliberately narrow. It never repeats the effect, it refuses to
 * cross the owning run's cancellation fence, and it settles the attempt's retained `uncertain`
 * reservation in the same transaction, so proven capacity is charged exactly once no matter how
 * many times reconciliation runs.
 */
export struct accept_reconciled_outcome_request {
  std::string activity_id_;        /**< Activity parked in `reconciliation_required`. */
  std::string attempt_id_;         /**< Attempt whose terminal evidence proves the outcome. */
  std::string result_json_;        /**< Canonical proven result as JSON. */
  std::string evidence_json_{};    /**< Canonical non-secret evidence backing the acceptance. */
  std::string event_id_;           /**< `activity.completed` event identifier. */
  std::string correlation_id_;     /**< Cross-run correlation identifier. */
  std::string event_payload_json_; /**< Versioned completed-event payload as JSON. */
  timestamp   accepted_at_;        /**< Shared activity, reservation, and event acceptance time. */
};

/** @brief Typed durable scheduler operations for activities and attempts. */
export class activity_repository {
  database*          _database;
  mutable std::mutex _hook_mutex;
  event_hook         _hook;

public:
  /**
   * @brief Attach an activity repository to an open database.
   * @param target Database that must outlive this repository.
   * @param hook   Optional post-commit callback; invoked after each successful event append.
   */
  explicit activity_repository(database& target, event_hook hook = {}) noexcept;

  /**
   * @brief Atomically schedule an activity, event, and waiting run projection.
   * @param request Frozen activity intent and optimistic run expectations.
   * @return Scheduled activity, existing replay-equivalent activity, or a classified error.
   */
  auto schedule(const schedule_activity_request& request) -> std::expected<activity, error>;

  /**
   * @brief Record one immutable contract tuple, or recover the row that already froze it.
   *
   * Recording is idempotent on the whole frozen tuple: an identical resubmission returns the existing
   * row and its original identifier, while any differing field becomes a separate contract row rather
   * than redefining what an already-scheduled activity resolved.
   *
   * @param request Contract tuple plus the identifier and time used only on first record.
   * @return The durable contract row or a classified error.
   */
  auto record_contract(const record_activity_contract_request& request) -> std::expected<activity_contract, error>;

  /**
   * @brief Read one persisted contract row.
   * @param id Contract row identifier.
   * @return Matching contract, empty when absent, or a classified error.
   */
  [[nodiscard]] auto find_contract(std::string_view id) const -> std::expected<std::optional<activity_contract>, error>;

  /**
   * @brief Report persisted contracts that block non-terminal work because nothing can resolve them.
   *
   * This is a pure read: it reports what a host cannot currently dispatch without claiming, leasing,
   * or failing any activity, so inspection never produces an effect.
   *
   * @param resolvable_contract_ids Contract rows the caller's live registrations can resolve exactly.
   * @return Blocked contracts with their activity and run counts, or a classified error.
   */
  [[nodiscard]] auto unavailable_contracts(const std::vector<std::string>& resolvable_contract_ids) const
      -> std::expected<std::vector<unavailable_activity_contract>, error>;

  /**
   * @brief Atomically claim the oldest eligible activity and create its attempt.
   * @param request Worker, attempt, and lease timing values.
   * @return Claim, empty when no work is eligible, or a classified error.
   */
  auto claim_next(const claim_activity_request& request) -> std::expected<std::optional<activity_claim>, error>;

  /**
   * @brief Extend a running attempt lease under worker and generation fencing.
   * @param request Current ownership proof and new lease deadline.
   * @return Updated activity projection or a stale-ownership conflict.
   */
  auto heartbeat(const activity_heartbeat& request) -> std::expected<activity, error>;

  /**
   * @brief Record forward-only external dispatch progress under lease fencing.
   * @param request Current ownership proof and observed dispatch state.
   * @return Success or a stale-ownership or invalid-state error.
   */
  auto record_dispatch(const activity_dispatch& request) -> std::expected<void, error>;

  /**
   * @brief Atomically complete an attempt, activity, run projection, and event.
   * @param request Current ownership proof, result, and event values.
   * @return Completed activity projection or a stale-ownership conflict.
   */
  auto complete(const complete_activity_request& request) -> std::expected<activity, error>;

  /**
   * @brief Atomically fail an attempt and choose retry, reconciliation, or terminal failure.
   * @param request Current ownership proof, failure, optional retry, and event values.
   * @return Updated logical activity or a stale-ownership conflict.
   */
  auto fail(const fail_activity_request& request) -> std::expected<activity, error>;

  /**
   * @brief Atomically cancel an activity, active attempt, retry timer, run, and event.
   * @param request Activity identity, cancellation reason, and event values.
   * @return Cancelled activity or a terminal-state conflict.
   */
  auto cancel(const cancel_activity_request& request) -> std::expected<activity, error>;

  /**
   * @brief Fire every due retry timer and return its activity to pending.
   * @param now Timer scan time.
   * @return Number of timers atomically fired.
   */
  auto fire_due_timers(timestamp now) -> std::expected<std::size_t, error>;

  /**
   * @brief Reconcile all expired running leases according to effect class.
   * @param now Recovery scan time.
   * @return Counts returned to pending and stopped for reconciliation.
   */
  auto recover_expired(timestamp now) -> std::expected<activity_recovery, error>;

  /**
   * @brief Read activities parked awaiting reconciliation, oldest first.
   *
   * This is the durable-row-driven input to reconciliation; it claims, leases, and dispatches
   * nothing, so inspecting parked work can never restart an effect.
   *
   * @param limit Maximum activities returned.
   * @return Activities whose status is `reconciliation_required`.
   */
  [[nodiscard]] auto activities_requiring_reconciliation(std::size_t limit) const -> std::expected<std::vector<activity>, error>;

  /**
   * @brief Accept an outcome that committed evidence already proves, exactly once.
   *
   * The activity must be parked in `reconciliation_required` and its run must still be waiting for
   * it behind an unchanged cancellation fence, so a proof that arrives after cancellation can
   * neither resurrect the run nor overwrite a terminal outcome. A repeat of the same acceptance
   * observes the committed result instead of charging capacity twice.
   *
   * @param request Proven result, backing evidence, and acceptance event.
   * @return The accepted activity, or a classified conflict.
   */
  auto accept_reconciled_outcome(const accept_reconciled_outcome_request& request) -> std::expected<activity, error>;

  /**
   * @brief Settle one uncertain reservation exactly once from authoritative usage evidence.
   * @param request Reservation identity and the evidence of what was actually used.
   * @return Success, or a classified conflict or store error.
   */
  auto reconcile_resource(const reconcile_activity_resource_request& request) -> std::expected<void, error>;

  /**
   * @brief Publish one immutable durable effect record under the caller's generation fence.
   *
   * Publication is idempotent on identity and content: republishing an operation key with the same
   * kind, canonical content, and staging reference returns the committed row with `replayed_` set,
   * regardless of the fence, because returning an already-committed record admits nothing new.
   * Republishing that key with any different field is refused as a conflict.
   *
   * An obsolete generation refuses an `intent` or `checkpoint` — an expired fence must not admit a
   * new effect, and a checkpoint would assert ownership the publisher no longer holds — but records
   * `evidence` as `documentary`, which documents a prior effect without creating eligibility. This
   * call never completes, fails, or cancels an activity; terminal acceptance stays separately fenced.
   *
   * A terminal activity status refuses an `intent` or `checkpoint` on the same grounds (ADR-0046).
   * `cancel` moves neither generation, so without this a handler that outlived a direct cancel
   * would be told a brand-new effect is authorized on an activity nobody will accept a result for.
   * Evidence is still recorded, because a cancelled effect that really ran must stay visible.
   *
   * An attempt admits at most one operation: a second `intent` under a different operation key is
   * refused with `conflict`, which is what keeps the per-attempt effect disposition able to report
   * an unaccounted operation instead of masking it behind a sibling operation that resolved.
   *
   * @param request Record identity, canonical content, staging reference, and expected generations.
   * @return The committed record and whether it was an exact repeat, or a classified error.
   */
  auto publish_effect_record(const publish_effect_record_request& request) -> std::expected<published_effect_record, error>;

  /**
   * @brief Read every effect record published for one logical activity, across all its attempts.
   *
   * This is the recovery read: it is what lets a reconciler distinguish an attempt that never
   * admitted an intent from one that admitted an intent and then went silent.
   *
   * @param activity_id Owning activity identifier.
   * @return Records ordered by publication time then identifier, or a classified error.
   */
  [[nodiscard]] auto effect_records(std::string_view activity_id) const
      -> std::expected<std::vector<activity_effect_record>, error>;

  /**
   * @brief Read every effect record published by one concrete attempt.
   * @param attempt_id Publishing attempt identifier.
   * @return Records ordered by publication time then identifier, or a classified error.
   */
  [[nodiscard]] auto attempt_effect_records(std::string_view attempt_id) const
      -> std::expected<std::vector<activity_effect_record>, error>;

  /**
   * @brief Report which candidate staged objects no effect record references.
   *
   * Reclamation is reference-aware rather than age-based: staging named by any record is retained,
   * because evidence proving a completed effect must stay readable long after its attempt ended.
   * This is a pure read that deletes nothing; the caller owns the filesystem removal, exactly as
   * ADR-0032 keeps the atomic rename outside the store transaction.
   *
   * @param candidates Staged object keys the caller is considering reclaiming.
   * @return The unreferenced subset in ascending key order, or a classified error.
   */
  [[nodiscard]] auto reclaimable_staged_objects(const std::vector<std::string>& candidates) const
      -> std::expected<std::vector<std::string>, error>;

  /**
   * @brief Read the frozen resource budget for a root run.
   * @param root_run_id The root run.
   * @return The budget, empty when the run has none, or a store error.
   */
  [[nodiscard]] auto resource_budget(std::string_view root_run_id) const
      -> std::expected<std::optional<run_resource_budget>, error>;

  /**
   * @brief Read one attempt's durable resource reservation.
   * @param attempt_id The attempt.
   * @return The reservation, empty when there is none, or a store error.
   */
  [[nodiscard]] auto resource_reservation(std::string_view attempt_id) const
      -> std::expected<std::optional<activity_attempt_resource_reservation>, error>;

  /**
   * @brief Look up one activity projection by identifier.
   * @param id Activity identifier.
   * @return Matching activity, empty when absent, or a classified error.
   */
  [[nodiscard]] auto find(std::string_view id) const -> std::expected<std::optional<activity>, error>;

  /**
   * @brief Read concrete attempts for one logical activity.
   * @param activity_id Parent activity identifier.
   * @return Ordered attempts or a classified error.
   */
  [[nodiscard]] auto attempts(std::string_view activity_id) const -> std::expected<std::vector<activity_attempt>, error>;

  /**
   * @brief Read durable retry timers for one logical activity.
   * @param activity_id Parent activity identifier.
   * @return Ordered timers or a classified error.
   */
  [[nodiscard]] auto timers(std::string_view activity_id) const -> std::expected<std::vector<durable_timer>, error>;

  /**
   * @brief Record a running activity's result checkpoint inside a consumer's transaction (ADR-0004).
   *
   * Sets `result_json` only while the activity is `running` and its checkpoint is unset or
   * already equal, so a replayed checkpoint is idempotent and a changed one is refused. Runs in a
   * `writer_transaction`, so inside the caller's transaction it commits or rolls back with it.
   *
   * @param activity_id The running activity.
   * @param result_json The checkpoint, as JSON.
   * @return Success, or `conflict` when the activity is not running or holds another checkpoint.
   */
  auto checkpoint_result(std::string_view activity_id, std::string_view result_json) -> std::expected<void, error>;

  /**
   * @brief Detach the post-commit event hook.
   *
   * Prevents new invocations from starting: after this call returns, threads
   * that do not already hold a snapshot of the hook will not begin invoking it.
   * However, this call does NOT wait for in-flight invocations to complete.
   * Any thread that snapshotted the hook before clear_event_hook was called may
   * still invoke it after this returns.
   *
   * Thread-safe with respect to concurrent write operations: a per-repository
   * mutex serialises the snapshot copy in each commit path against this detach
   * call, so this is safe to call while commits are in flight on other threads.
   * Intended for use during shutdown before quiescing the notifier.
   */
  auto clear_event_hook() noexcept -> void;
};

} // namespace centurion::engine::store
