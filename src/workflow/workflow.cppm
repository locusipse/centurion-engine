/**
 * @file
 * @brief Defines deterministic workflow evaluation, commands, and the workflow worker.
 *
 * The module separates pure history evaluation from live activity scheduling and persists every durable decision
 * through `centurion.engine.store`. The runtime supplies evaluators, and `centurion.engine.scheduler` decides when the
 * worker admits and dispatches.
 * @see centurion.engine.activity
 * @see centurion.engine.store
 */
export module centurion.engine.workflow;

import centurion.engine.async;
import centurion.engine.error;
import centurion.engine.notify;
import centurion.engine.store;
import std;

namespace centurion::engine::workflow {

/** @brief Stable failure classifications for workflow evaluation and supervision. */
export enum class error_code {
  invalid_configuration, /**< Required registry, timing, clock, or ID policy is invalid. */
  duplicate_engine,      /**< An evaluator already owns the frozen engine version. */
  invalid_registration,  /**< A registry entry lacks an engine version or handler. */
  store,                 /**< Durable workflow access or transition failed. */
  scope_stopped,         /**< The structured work scope rejected a child. */
};

/** @brief Classified workflow runtime error. */
export using error = centurion::engine::error::basic_error<error_code>;

/** @brief Which of a bundle's two contracts is meant. */
export enum class contract_subject {
  input,    /**< What a run is started with. */
  output,   /**< What a run completes with. */
  argument, /**< What a call of a slot is given: worded as an input, and lenient as an output. */
};

/**
 * @brief Say why a declared contract can't be used.
 *
 * A contract is `{"required": {name: type}}` with `additional_properties`, and `schema_version` 1. A type is `null`,
 * `number`, `string`, `boolean`, `object`, `array` or `any`, or `{"type": "object", "fields": contract}`. The outermost
 * input contract has to give `schema_version` and `additional_properties`; elsewhere they may be left out, and other
 * fields are then admitted. An output contract may give `states`, the values its required string field `state` may have.
 *
 * @param contract_json The contract.
 * @param subject Which contract it is.
 * @return Nothing when it can, else what is wrong with it.
 */
export [[nodiscard]] auto validate_contract(std::string_view contract_json, contract_subject subject)
    -> std::optional<std::string>;

/**
 * @brief Say why a value breaks a contract.
 * @param contract_json The contract.
 * @param value_json The value.
 * @param subject Which contract it is.
 * @param exempt Fields of the value's top level that a closed contract admits without declaring.
 * @return Nothing when it meets it, else the field and what it has to be.
 */
export [[nodiscard]] auto check_contract(std::string_view contract_json, std::string_view value_json, contract_subject subject,
                                         std::span<const std::string_view> exempt = {}) -> std::optional<std::string>;

/**
 * @brief Say why a run's result breaks the output contract of its bundle.
 * @param manifest_json The bundle's stored manifest.
 * @param result_json The result the run completes with.
 * @return Nothing when it meets it, else the field and what it has to be.
 */
export [[nodiscard]] auto check_result(std::string_view manifest_json, std::string_view result_json)
    -> std::optional<std::string>;

/** @brief Terminal disposition returned by one workflow evaluation. */
export enum class evaluation_status {
  completed,           /**< Complete the durable run with result JSON. */
  failed,              /**< Fail the durable run with structured error JSON. */
  schedule_activity,   /**< Atomically persist one new activity command and wait. */
  request_interaction, /**< Atomically persist one new interaction command and wait. */
  waiting_interaction, /**< Reproduce one pending durable interaction wait. */
  start_children,      /**< Atomically record one new child group and wait on it. */
  start_detached,      /**< Atomically start one detached run and evaluate again. */
  sleep,               /**< Atomically record one durable timer and wait for it to fire. */
  receive_signal,      /**< Atomically record one receive, then take a signal, time out, or wait. */
};

/** @brief New durable activity command emitted by deterministic workflow evaluation. */
export struct activity_command {
  std::string                     command_key_;                /**< Stable replay identity within the run. */
  std::string                     activity_type_;              /**< Registered activity implementation type. */
  store::activity_effect          effect_;                     /**< External-effect safety contract. */
  std::optional<std::string>      idempotency_key_;            /**< Optional external idempotency identity. */
  std::string                     reconciliation_policy_json_; /**< Frozen reconciliation policy JSON. */
  std::string                     late_result_policy_json_;    /**< Frozen late-result policy JSON. */
  std::string                     input_json_;                 /**< Canonical activity input JSON. */
  std::string                     input_sha256_;               /**< Lowercase canonical-input SHA-256. */
  std::string                     retry_policy_json_;          /**< Frozen retry policy JSON. */
  std::optional<store::timestamp> timeout_at_;                 /**< Optional overall activity deadline. */
  std::optional<std::string>      contract_id_{};              /**< Pinned implementation contract; empty stays legacy. */
};

/** @brief One item of a child group, as the script wrote it. */
export struct child_item_command {
  std::string item_key_;     /**< Unique within the group; letters, digits, `.`, `:`, `_` and `-`. */
  std::string workflow_ref_; /**< The workflow as named: a bundle name, `name@version` or a built-in. */
  std::string input_json_;   /**< The child's input JSON. */
  /** The capabilities the child may hold, by name, sorted and without repeats; none for all of the parent's grants
   *  (`lua-5.5-v11`). Part of the group digest when present. */
  std::optional<std::vector<std::string>> grant_names_{};
};

/** @brief A child group emitted by deterministic evaluation: new, or replayed against its record. */
export struct child_group_command {
  std::string                     command_key_;  /**< Stable replay identity within the run. */
  store::child_failure_mode       on_failure_;   /**< When the group resolves. */
  std::uint32_t                   concurrency_;  /**< At most this many children live at once, 1 to 256. */
  std::string                     group_digest_; /**< `store::child_group_digest` over the items. */
  std::vector<child_item_command> items_{};      /**< The items in order; empty on a replayed command. */
};

/** @brief A detached start emitted by deterministic evaluation. */
export struct detached_start_command {
  std::string command_key_;  /**< Stable replay identity within the run. */
  std::string workflow_ref_; /**< The workflow as named. */
  std::string input_json_;   /**< The new run's input JSON. */
  std::string input_sha256_; /**< Lowercase SHA-256 of the input. */
  /** The capabilities the new run may hold, by name; none for all of the parent's grants (`lua-5.5-v11`). */
  std::optional<std::vector<std::string>> grant_names_{};
};

/** @brief A durable timer emitted by deterministic evaluation: new, or replayed against its record. */
export struct timer_command {
  std::string       command_key_;  /**< Stable replay identity within the run. */
  store::timer_kind kind_;         /**< A duration, or an absolute time. */
  std::int64_t      requested_ms_; /**< The duration in milliseconds, or the absolute time in epoch milliseconds. */
};

/** @brief A durable timer already recorded for the run, from its `timer.scheduled` and `timer.fired` events. */
export struct recorded_timer {
  std::string                 command_key_;  /**< The command's key. */
  store::timer_kind           kind_;         /**< How its time was asked for. */
  std::int64_t                requested_ms_; /**< The duration or absolute time asked for. */
  std::optional<std::int64_t> fired_at_;     /**< When it fired, in epoch milliseconds; none while pending. */
};

/** @brief A receive emitted by deterministic evaluation: new, or replayed against its record. */
export struct signal_command {
  std::string                 command_key_; /**< Stable replay identity within the run. */
  std::string                 name_;        /**< The signal name it waits for. */
  std::optional<std::int64_t> timeout_ms_;  /**< 0 to 30 days, or none to wait without a deadline. */
};

/** @brief A receive already recorded for the run, from its `signal.requested` event and its outcome. */
export struct recorded_signal {
  std::string                 command_key_;  /**< The command's key. */
  std::string                 name_;         /**< The signal name it waited for. */
  std::optional<std::int64_t> timeout_ms_;   /**< Its timeout, or none. */
  bool                        settled_{};    /**< Whether `signal.received` or `signal.timed_out` follows it. */
  std::optional<std::string>  payload_json_; /**< The received payload, minified; none for a timeout. */
};

/** @brief A child group already recorded for the run, with what its outcome includes. */
export struct recorded_child_group {
  store::child_group                group_;   /**< The group, open or resolved. */
  std::vector<store::settled_child> settled_; /**< Items settled through `settled_through`, in item order. */
};

/** @brief A detached start already recorded for the run, from its `child.started` event. */
export struct recorded_detached_start {
  std::string                command_key_;  /**< The command's key. */
  std::string                workflow_ref_; /**< The workflow as named. */
  std::string                input_sha256_; /**< The input's digest. */
  std::optional<std::string> run_id_;       /**< The started run; none when refused. */
  std::optional<std::string> refusal_json_; /**< Why it was refused. */
};

/** @brief What a child workflow reference resolves to, for one item or start. */
export struct child_resolution {
  std::optional<std::string> definition_id_; /**< The frozen definition to run. */
  std::optional<std::string> refusal_json_;  /**< Or why it can't run: `{"code","message","schema_version"}`. */
  std::optional<std::string> input_json_{};  /**< The input the child runs with, when resolving filled it in. */
};

/**
 * @brief Resolves a workflow reference for a parent run: name to definition, authorization, input contract and needs.
 *
 * `grant_names` are the capabilities the command keeps for the child; without them the child holds all its parent
 * holds. Called only when a command is first recorded, never on replay.
 */
export using child_resolver =
    std::function<child_resolution(const store::workflow_run& parent, std::string_view workflow_ref, std::string_view input_json,
                                   const std::optional<std::vector<std::string>>& grant_names)>;

/** @brief New normalized durable interaction emitted by deterministic evaluation. */
export struct interaction_command {
  std::string                     command_key_;         /**< Stable replay identity within the run. */
  std::uint64_t                   interaction_version_; /**< Frozen interaction envelope version. */
  store::interaction_type         type_;                /**< Question, approval, or choice. */
  std::string                     prompt_;              /**< Bounded UTF-8 operator prompt. */
  std::optional<std::string>      options_json_;        /**< Canonical choice array when applicable. */
  std::string                     spec_json_;           /**< Canonical immutable interaction envelope. */
  std::string                     spec_sha256_;         /**< Lowercase canonical-envelope SHA-256. */
  std::optional<store::timestamp> expires_at_;          /**< Optional absolute UTC deadline. */
};

/** @brief Byte ceiling on a caller-supplied liveness label carried in durable history. */
export inline constexpr std::size_t max_liveness_label_bytes = 64;

/**
 * @brief Whether one byte may appear in a journaled liveness label.
 *
 * Deliberately identical to `daemon::is_permitted_liveness_byte`, and deliberately *duplicated*
 * rather than imported: this layer cannot see `centurion.daemon`'s liveness partition, which imports
 * `std` alone precisely so that carrying it costs `centurion::runtime` no link edge. The two
 * predicates must agree byte for byte, so `engine.cpp` -- the one translation unit that can see
 * both -- `static_assert`s their agreement over all 256 byte values. A divergence is a build
 * failure at the seam rather than a label that this layer journals and that layer then refuses.
 *
 * The narrow charset is what makes the journal payload safe to emit by concatenation: no permitted
 * byte can terminate a JSON string, start a new line, or introduce a field.
 *
 * @param byte Candidate byte.
 * @return `true` when the byte is permitted.
 */
export [[nodiscard]] constexpr auto is_permitted_liveness_byte(char byte) -> bool {
  return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '.' ||
         byte == ':' || byte == '_' || byte == '-';
}

/**
 * @brief Whether a caller-supplied liveness label may be journaled.
 * @param label Candidate label.
 * @return `true` when the label is non-empty, within its byte bound, and wholly permitted.
 */
export [[nodiscard]] constexpr auto is_valid_liveness_label(std::string_view label) -> bool {
  return !label.empty() && label.size() <= max_liveness_label_bytes &&
         std::ranges::all_of(label, [](char byte) { return is_permitted_liveness_byte(byte); });
}

/**
 * @brief One journaled liveness-hold decision occupying an ordinal in a run's durable history.
 *
 * A Lua hold cannot be a plain host function. The evaluator destroys its `lua_State` at every
 * suspension and re-executes the whole script on each evaluation, while `host::liveness_registry`
 * *counts* rather than deduplicates -- so a host function that acquired directly would take a fresh
 * hold on every replay and the host would never retire. Recording the decision instead means the
 * script's acquire happens exactly once, at the ordinal where history first saw it; every later
 * evaluation reconstructs that ordinal from the journal and resolves nothing.
 */
export struct liveness_decision {
  std::string label_;     /**< Caller-supplied label; the run id half of the key is never script-supplied. */
  bool        acquire_{}; /**< `true` to take the hold, `false` to release it. */

  /**
   * @brief Compare both fields.
   * @param other Decision compared against this one.
   * @return `true` when label and kind both match.
   */
  [[nodiscard]] auto operator==(const liveness_decision& other) const -> bool = default;
};

/**
 * @brief Event type under which one evaluation's new liveness-hold decisions are journaled.
 *
 * Public because two layers must agree on it and neither may guess: the worker writes it, and the
 * composition root's recovery scan reads it back to derive which runs still hold the host alive.
 */
export inline constexpr std::string_view liveness_journal_event_type = "liveness.decided";

/**
 * @brief Read one run's committed liveness-hold decisions back out of its durable history.
 *
 * The single parser for the journal, shared by the worker that replays it and by the composition
 * root's recovery scan. A malformed payload is refused rather than skipped: a decision this layer
 * could not read is a decision it must not silently treat as absent, because "absent" is what makes
 * a hold retire.
 *
 * @param history Ordered run history.
 * @return The decisions in commit order, or an invalid-data error naming what could not be read.
 */
export [[nodiscard]] auto parse_liveness_journal(std::span<const store::workflow_event> history)
    -> std::expected<std::vector<liveness_decision>, error>;

/** @brief Durable command kind used to preserve unified replay order. */
export enum class command_kind {
  activity,    /**< Durable activity command. */
  interaction, /**< Durable operator interaction command. */
  children,    /**< Child group. */
  detached,    /**< Detached start. */
  timer,       /**< Durable timer. */
  signal,      /**< Signal receive. */
};

/** @brief Replay-consumed durable command identity in source order. */
export struct replayed_command {
  command_kind kind_;        /**< Durable command category. */
  std::string  command_key_; /**< Stable command key within the run. */
};

/** @brief Evaluator result consumed by the durable workflow worker. */
export struct evaluation_result {
  evaluation_status                     status_;                  /**< Terminal or command disposition. */
  std::optional<std::string>            result_json_;             /**< Canonical completion result JSON. */
  std::optional<std::string>            error_json_;              /**< Canonical structured failure JSON. */
  std::vector<activity_command>         replayed_commands_;       /**< Commands consumed from durable history in order. */
  std::optional<activity_command>       activity_;                /**< New activity command when requested. */
  std::vector<interaction_command>      replayed_interactions_{}; /**< Interactions consumed from durable history. */
  std::optional<interaction_command>    interaction_{};           /**< New interaction command when requested. */
  std::vector<replayed_command>         command_order_{};         /**< Consumed activities/interactions in source order. */
  std::vector<liveness_decision>        replayed_liveness_{};     /**< Hold decisions reconstructed from the journal, in order. */
  std::vector<liveness_decision>        liveness_decisions_{};    /**< Genuinely new hold decisions this evaluation made. */
  std::vector<child_group_command>      replayed_children_{};     /**< Child groups consumed from history, in order. */
  std::optional<child_group_command>    children_{};              /**< New child group when requested. */
  std::vector<detached_start_command>   replayed_starts_{};       /**< Detached starts consumed from history, in order. */
  std::optional<detached_start_command> detached_start_{};        /**< New detached start when requested. */
  std::vector<timer_command>            replayed_timers_{};       /**< Timers consumed from history, in order. */
  std::optional<timer_command>          timer_{};                 /**< New timer when requested. */
  std::vector<signal_command>           replayed_signals_{};      /**< Receives consumed from history, in order. */
  std::optional<signal_command>         signal_{};                /**< New receive when requested. */
};

/** @brief Frozen durable input supplied to a workflow evaluator. */
export struct evaluation_context {
  store::workflow_definition           definition_;     /**< Immutable workflow definition version. */
  store::workflow_run                  run_;            /**< Claimed running projection. */
  std::vector<store::workflow_event>   history_;        /**< History preceding this evaluation attempt. */
  std::vector<store::activity>         activities_;     /**< Scheduled activity projections in command-history order. */
  std::vector<store::interaction>      interactions_{}; /**< Interaction projections in command-history order. */
  std::stop_token                      cancellation_{}; /**< Per-run cooperative stop requested by durable pause/cancellation. */
  std::vector<liveness_decision>       liveness_journal_{}; /**< Hold decisions already committed to history, in order. */
  std::vector<recorded_child_group>    child_groups_{};     /**< Child groups recorded in history, in order. */
  std::vector<recorded_detached_start> detached_starts_{};  /**< Detached starts recorded in history, in order. */
  std::vector<recorded_timer>          timers_{};           /**< Durable timers recorded in history, in order. */
  std::vector<recorded_signal>         signals_{};          /**< Receives recorded in history, in order. */
  /** The slots the run can call: it holds code for each, and its manifest names them. Fixed at its start. */
  std::vector<std::string> slots_{};
  /** The Lua activities the run's own bundle names. A call of one of these names runs the bundle's code. */
  std::vector<std::string> bundle_activities_{};
};

/** @brief Coroutine handler for one compatible workflow engine version. */
export using evaluator = std::function<async::task<evaluation_result>(evaluation_context)>;

/** @brief Registry entry owning evaluation for one frozen engine version. */
export struct evaluator_registration {
  std::string engine_version_; /**< Exact workflow definition engine version. */
  evaluator   handler_;        /**< Compatible deterministic evaluator. */
};

/** @brief In-process registry of workflow evaluators keyed by engine version. */
export class evaluator_registry {
  mutable std::shared_mutex                               _mutex;
  std::unordered_map<std::string, evaluator_registration> _registrations;

public:
  /** @brief Construct an empty evaluator registry. */
  evaluator_registry() = default;

  /**
   * @brief Register one immutable evaluator.
   * @param registration Frozen engine version and evaluator handler.
   * @return Success or a duplicate/invalid registration error.
   */
  auto register_evaluator(evaluator_registration registration) -> std::expected<void, error>;

  /**
   * @brief Find the evaluator compatible with an engine version.
   * @param engine_version Exact frozen engine version.
   * @return Registration copy, or empty when no compatible evaluator is loaded.
   */
  [[nodiscard]] auto find(std::string_view engine_version) const -> std::optional<evaluator_registration>;

  /**
   * @brief Return the registered evaluator count.
   * @return Registry size.
   */
  [[nodiscard]] auto size() const -> std::size_t;
};

/** @brief What a replay found. */
export enum class replay_verdict {
  consistent, /**< The frozen source reproduces the recorded history (and outcome, for a finished run). */
  diverged,   /**< The source issues different commands than history records, or reaches a different outcome. */
};

/** @brief The result of replaying one run against its frozen source, read-only. */
export struct replay_report {
  replay_verdict    verdict_;    /**< Whether history was reproduced. */
  evaluation_status status_;     /**< What the evaluation decided. */
  std::string       detail_;     /**< Why the verdict, in one line. */
  std::size_t       commands_{}; /**< Recorded commands the evaluation consumed. */
};

/**
 * @brief Re-evaluate one run against its frozen source and its recorded history, changing nothing.
 *
 * The evaluation sees exactly what the workflow worker would give it, and the result is checked with
 * the worker's own rule: every recorded activity, interaction and hold decision must be reproduced,
 * in order. A finished run must also reach the same outcome: a completed run the same result, a failed
 * run a failure. A run still in progress is consistent when it reproduces everything recorded so far.
 *
 * @param workflows Run, definition and history source.
 * @param activities Activity projections for the run's activity commands.
 * @param interactions Interaction projections, or null when the run has none.
 * @param registry Evaluators by engine version.
 * @param run_id The run to replay.
 * @param source Source to replay instead of the frozen one (to test an edit against real history),
 *               or empty for the frozen source.
 * @return The report, `invalid_configuration` when no evaluator serves the run's engine version, or a
 *         store error.
 */
export auto replay(store::workflow_repository& workflows, store::activity_repository& activities,
                   store::interaction_repository* interactions, const evaluator_registry& registry, std::string_view run_id,
                   std::optional<std::string> source = std::nullopt) -> async::task<std::expected<replay_report, error>>;

/** @brief UTC wall-clock source used for durable workflow timestamps. */
export using clock_source = std::function<store::timestamp()>;

/** @brief UUIDv7 source used for workflow lifecycle events. */
export using identifier_source = std::function<std::string()>;

/** @brief How a workflow worker identifies itself and leases the runs it evaluates. */
export struct workflow_worker_options {
  std::string               worker_id_{"centurion-workflow"};            ///< Owner recorded on the runs it evaluates.
  std::chrono::milliseconds evaluation_lease_{std::chrono::seconds{30}}; ///< How long a claim or renewal holds a run.
  child_resolver            child_resolver_{}; ///< Resolves child workflow references; without one, every child is refused.
};

/** @brief Claims runnable projections and owns their evaluator coroutines. */
export class workflow_worker {
  struct execution_state;
  struct runtime_state;

  store::workflow_repository*    _repository;
  store::activity_repository*    _activities;
  store::interaction_repository* _interactions;
  evaluator_registry*            _registry;
  clock_source                   _clock;
  identifier_source              _identifiers;
  workflow_worker_options        _options;
  std::shared_ptr<runtime_state> _runtime;

  workflow_worker(store::workflow_repository& repository, store::activity_repository& activities, evaluator_registry& registry,
                  clock_source clock, identifier_source identifiers, store::interaction_repository* interactions,
                  workflow_worker_options options);

  auto execute(std::shared_ptr<execution_state> state) -> async::task<void>;
  // Resolves one child workflow reference through the configured resolver, refusing when there is none.
  auto resolve_child(const store::workflow_run& parent, std::string_view workflow_ref, std::string_view input_json,
                     const std::optional<std::vector<std::string>>& grant_names) const -> child_resolution;

public:
  /** @brief Workflow workers cannot be copied. */
  workflow_worker(const workflow_worker&) = delete;

  /** @brief Workflow workers cannot be copy-assigned. */
  auto operator=(const workflow_worker&) -> workflow_worker& = delete;

  /**
   * @brief Move a configured worker.
   * @param other Worker whose runtime ownership transfers.
   */
  workflow_worker(workflow_worker&& other) noexcept = default;

  /**
   * @brief Replace this worker with another configured worker.
   * @param other Worker whose runtime ownership transfers.
   * @return This worker after replacement.
   */
  auto operator=(workflow_worker&& other) noexcept -> workflow_worker& = default;

  /**
   * @brief Validate dependencies and construct a workflow worker.
   * @param repository Durable workflow repository owned by the caller.
   * @param activities Durable activity repository used for emitted commands.
   * @param registry Evaluators owned by the caller.
   * @param clock UTC timestamp source.
   * @param identifiers UUIDv7 event identifier source.
   * @param interactions Optional durable interaction repository required by interaction-capable evaluators.
   * @param options Worker identity and evaluation lease.
   * @return Configured worker or an invalid-configuration error.
   */
  [[nodiscard]] static auto create(store::workflow_repository& repository, store::activity_repository& activities,
                                   evaluator_registry& registry, clock_source clock, identifier_source identifiers,
                                   store::interaction_repository* interactions = nullptr, workflow_worker_options options = {})
      -> std::expected<workflow_worker, error>;

  /**
   * @brief Claim at most one compatible runnable run and spawn its evaluator.
   * @param scope Structured owner that must outlive the dispatched child.
   * @return `true` when a run was claimed, `false` when idle, or a dispatch error.
   */
  auto dispatch_one(async::task_scope& scope) -> std::expected<bool, error>;

  /**
   * @brief Renew the leases of this worker's evaluations that are a third of a lease from expiring.
   * @return How many were renewed, or a store failure.
   */
  auto renew_evaluation_leases() -> std::expected<std::size_t, error>;

  /**
   * @brief Hand back runs whose evaluation lease expired: their evaluator crashed or stalled.
   *
   * Each is suspended with reason `evaluation_lease_expired`, then resumed if it may resume on its own. Runs this
   * worker is evaluating are left to `renew_evaluation_leases`.
   * @return How many were handed back, or a store failure.
   */
  auto recover_expired_evaluations() -> std::expected<std::size_t, error>;

  /**
   * @brief When this worker next needs to renew a lease, for the scheduler's next deadline.
   * @return That time, or none when nothing is being evaluated.
   */
  [[nodiscard]] auto next_lease_renewal() const -> std::optional<store::timestamp>;

  /**
   * @brief Attempt to admit one pending run from a given projection snapshot.
   *
   * Optimistically transitions the run from the observed pending state to
   * runnable using the sequence number recorded in @p snapshot.  Returns
   * @c true when the transition committed, @c false when the store rejected
   * the attempt with a conflict (the run's sequence or status changed under
   * this caller — a racing admitter already committed the transition), and
   * @c std::unexpected when a non-conflict store error occurs.
   *
   * `admit_pending()` calls this method for each pending run it discovers.
   * It is also callable directly in tests to exercise the conflict-skip path
   * with a deterministically stale snapshot.
   *
   * @param snapshot  Projection of a pending run, possibly stale.
   * @return @c true on commit, @c false on conflict-skip, or a store error.
   */
  auto admit_one(const store::workflow_run& snapshot) -> std::expected<bool, error>;

  /**
   * @brief Attempt to admit all pending runs to runnable, logging each success.
   *
   * Scans non-terminal runs for those in `pending` status and optimistically
   * transitions each to `runnable` via admit_one().  Conflict errors (racing
   * admitters) are silently skipped so that exactly one admitter commits each
   * transition.
   *
   * @return Count of newly admitted runs, or a store error.
   */
  auto admit_pending() -> std::expected<std::size_t, error>;

  /**
   * @brief Request cooperative stop for one live evaluator, if present.
   * @param run_id Durable run whose in-memory evaluator should release state.
   * @return True when a matching live evaluator received the request.
   */
  auto request_stop(std::string_view run_id) noexcept -> bool;

  /**
   * @brief Positively observe that no evaluator coroutine is live for a run.
   * @param run_id Durable run whose evaluator lifecycle is inspected.
   * @return True only when the runtime registry contains no live evaluator.
   */
  [[nodiscard]] auto evaluator_drained(std::string_view run_id) noexcept -> bool;

  /**
   * @brief Return the number of workflow evaluations currently active.
   * @return Current logical workflow concurrency.
   */
  [[nodiscard]] auto active() const noexcept -> std::size_t;
};

} // namespace centurion::engine::workflow
