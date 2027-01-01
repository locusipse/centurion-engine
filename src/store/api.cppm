/// @file
/// @brief The store's exported types and repositories.
///
/// Moved from Centurion's `centurion.store` (b98cb4aa): workflow and activity (P2b), run control, interactions
/// and bundles (P2c), with Centurion's request ledger and console lineage replaced by engine requests and run
/// owners.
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
export using sqlite::code_name;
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
  waiting_children, /**< Waiting for a group of owned child runs, or for them to end before closing. */
  waiting_timer,    /**< Waiting for a durable timer from `workflow.sleep`. */
  waiting_signal,   /**< Waiting for a signal from `workflow.receive`, or its timeout. */
};

/** @brief Durable operator intent held independently from run execution status. */
export enum class run_control_intent {
  pause,  /**< Stop new admission and converge to a safe paused boundary. */
  cancel, /**< Fence owned work and converge the owned tree to cancellation. */
};

/** @brief One Lua module frozen into a workflow definition's module map. */
export struct definition_module {
  std::string name_;          /**< Dotted module name: `a-z`, `0-9`, `_` and `.`, 1 to 128 characters. */
  std::string source_sha256_; /**< Lowercase hexadecimal SHA-256 of `source_`. */
  std::string source_;        /**< Exact frozen module source, as stored content-addressed. */
};

/** @brief Immutable workflow definition persisted for deterministic replay. */
export struct workflow_definition {
  std::string                    id_;                    /**< Definition-version identifier. */
  std::string                    name_;                  /**< Human-readable workflow name. */
  std::uint64_t                  version_;               /**< Monotonic version within the name. */
  std::string                    source_;                /**< Exact frozen Lua source. */
  std::string                    source_sha256_;         /**< Lowercase hexadecimal source digest. */
  std::string                    lua_version_;           /**< Compatible Lua runtime version. */
  std::string                    engine_version_;        /**< Compatible engine replay version. */
  std::string                    capabilities_json_;     /**< Declared host capabilities as JSON. */
  std::string                    default_policy_json_;   /**< Definition-owned policy defaults as JSON. */
  workflow_origin                origin_;                /**< Definition provenance. */
  std::optional<std::string>     created_by_session_id_; /**< Optional authoring session identifier. */
  timestamp                      created_at_;            /**< Definition creation time. */
  std::vector<definition_module> modules_{};             /**< Frozen module map, sorted by name; empty before `lua-5.5-v10`. */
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
 * @brief Idempotency key for one engine operation.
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

/**
 * @brief The right to call one capability, with the limits the capability enforces.
 *
 * The engine checks only the name; `limits_json_` is opaque to it and passed to the capability, which enforces it.
 */
export struct capability_grant {
  std::string capability_;        /**< Capability name: 1 to 64 characters of `a-z`, `0-9`, `_` and `.`. */
  std::string limits_json_{"{}"}; /**< Canonical JSON object of limits; `{}` for none. */

  /** @brief Compare name and limits. @param other Grant to compare against. @return True when both are equal. */
  [[nodiscard]] auto operator==(const capability_grant& other) const -> bool = default;
};

// ---------------------------------------------------------------------------
// The effect log and the run settings Lua activities read

/** @brief How a capability call behaves on a retry of its activity, as resolved for the call. */
export enum class call_rule : std::uint8_t {
  run_again, /**< Memoized once finished; run again when an earlier attempt left it unfinished. */
  fresh,     /**< Run again on every retry, finished or not. */
  once,      /**< Memoized once finished; never run again blindly when an earlier attempt left it unfinished. */
};

/** @brief Where a recorded capability call stands. */
export enum class call_state : std::uint8_t {
  started,  /**< Written before the capability was called; no result yet. */
  finished, /**< The capability returned a value. */
  failed,   /**< The capability returned a failure. */
  memoized, /**< Answered from an earlier attempt's finished call, without calling the capability. */
};

/** @brief What a run records of each call's payloads. */
export enum class effect_capture : std::uint8_t {
  full,     /**< Inputs and outputs, in the capability's record form. */
  metadata, /**< Everything but the inputs and outputs. */
};

/** @brief Whether one recorded call kept its payloads, and if not, why. */
export enum class payload_capture : std::uint8_t {
  full,     /**< Its input, and its output once finished, are recorded. */
  metadata, /**< The run captures metadata only. */
  ceiling,  /**< Recording them would have passed the run's effect log ceiling. */
  pruned,   /**< Retention dropped them. */
};

/** @brief What an unclear once call does without a check. */
export enum class unclear_call : std::uint8_t {
  park, /**< The activity waits in `reconciliation_required` for the run's owner. */
  fail, /**< The activity fails with `effect_outcome_unknown`, not retryable. */
};

/** @brief The effect log ceiling a run gets when its start names none: 64 MiB of recorded payloads. */
export inline constexpr std::uint64_t default_effect_log_bytes = 64ULL * 1024ULL * 1024ULL;

/** @brief A run's effect log and retry settings, fixed at its start. A run that started without them has the defaults. */
export struct effect_settings {
  effect_capture                           capture_{effect_capture::full}; /**< What calls record. */
  std::optional<std::chrono::milliseconds> retention_{};                   /**< When payloads may go; empty keeps them. */
  std::uint64_t                            byte_ceiling_{default_effect_log_bytes}; /**< Payload bytes the run may record. */
  unclear_call                             unclear_{unclear_call::park}; /**< The run's default for unclear once calls. */
  std::optional<std::chrono::milliseconds> park_timeout_{}; /**< How long a park waits before it fails; empty waits. */

  /** @brief Compare every setting. @param other Settings to compare against. @return True when all are equal. */
  [[nodiscard]] auto operator==(const effect_settings& other) const -> bool = default;
};

/** @brief Names a call rule as stored. @param value The rule. @return `run_again`, `fresh` or `once`. */
export [[nodiscard]] auto to_string(call_rule value) noexcept -> std::string_view;
/** @brief Names a call state as stored. @param value The state. @return `started`, `finished`, `failed` or `memoized`. */
export [[nodiscard]] auto to_string(call_state value) noexcept -> std::string_view;
/** @brief Names a run's capture setting. @param value The setting. @return `full` or `metadata`. */
export [[nodiscard]] auto to_string(effect_capture value) noexcept -> std::string_view;
/** @brief Names a call's payload capture. @param value The capture. @return `full`, `metadata`, `ceiling` or `pruned`. */
export [[nodiscard]] auto to_string(payload_capture value) noexcept -> std::string_view;
/** @brief Names an unclear-call setting. @param value The setting. @return `park` or `fail`. */
export [[nodiscard]] auto to_string(unclear_call value) noexcept -> std::string_view;
/** @brief Parses a capture setting. @param text `full` or `metadata`. @return The setting, or empty when unknown. */
export [[nodiscard]] auto parse_effect_capture(std::string_view text) -> std::optional<effect_capture>;
/** @brief Parses an unclear-call setting. @param text `park` or `fail`. @return The setting, or empty when unknown. */
export [[nodiscard]] auto parse_unclear_call(std::string_view text) -> std::optional<unclear_call>;

/** @brief A run's copy of the code it was started with for one slot. */
export struct run_slot {
  std::string name_;    /**< The slot. */
  std::string source_;  /**< The code, one Lua file. */
  std::string surface_; /**< The version of the Lua activity functions it was written for. */
};

/** @brief A copy a run can call: its own manifest names the slot, and these are the contracts it gives it. */
export struct usable_slot {
  run_slot    code_;                 /**< The run's copy. */
  std::string input_contract_json_;  /**< What a call is given. */
  std::string output_contract_json_; /**< What a call returns. */
  /** The copy's source is missing, or is not the one its digest names: it may not run. */
  bool fault_{};
};

/** @brief A Lua activity a bundle's manifest names among its own files. */
export struct bundle_activity {
  std::string name_;    /**< What a workflow calls it. */
  std::string module_;  /**< The bundle's file, as a module. */
  std::string surface_; /**< The version of the Lua activity functions it was written for. */
};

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
  /**
   * The run's capability grants, frozen with it. Empty for a root run means none. For a child or a
   * continuation, empty means its lineage's grants; a value must be a subset of them, each with the same limits.
   */
  std::optional<std::vector<capability_grant>> grants_{};
  /**
   * The run's effect settings, fixed with it. Empty for a root run means the defaults; a child
   * or a continuation always holds its lineage's, and a value given for one must equal them.
   */
  std::optional<effect_settings> effects_{};
  /** A root run's copies of slots' code. A run with a lineage holds its lineage's, and gives none here. */
  std::vector<run_slot> slots_{};
};

/** @brief The command key of the question a held start waits on. No workflow may use it for a question of its own. */
export inline constexpr std::string_view held_start_command_key = "start.grants";

/** @brief A root run that is created held: it waits for an answer before its first step. */
export struct new_start_hold {
  std::string interaction_id_; /**< The question's UUIDv7. */
  std::string event_id_;       /**< The `interaction.requested` event's UUIDv7. */
  std::string prompt_;         /**< What the person is asked. */
  std::string spec_json_;      /**< The canonical approval envelope, with `expires_at`. */
  timestamp   expires_at_;     /**< When an unanswered start fails; `spec_json_` states it too. */
};

/** @brief What became of a held start. Only `admitted` lets the run run. */
export enum class start_hold_state {
  held,      /**< Waiting for an answer. */
  admitted,  /**< Admitted: the run runs as any other. */
  refused,   /**< Refused: the run failed without running. */
  expired,   /**< Nobody answered in time: the run failed without running. */
  cancelled, /**< The run was cancelled while it was held. */
};

/** @brief How a held start is settled. */
export enum class start_decision {
  admit,  /**< Let the run start. */
  refuse, /**< Fail the run; it never runs. */
};

/** @brief The hold of one run's start. */
export struct start_hold {
  std::string      interaction_id_; /**< The question. */
  start_hold_state state_;          /**< What became of it. */
};

/** @brief Who started a bundle run, and which bundle. */
export struct bundle_starter {
  std::string   principal_;      /**< The principal of the start. */
  std::string   bundle_name_;    /**< The bundle's name. */
  std::uint64_t bundle_version_; /**< Its version. */
};

/** @brief Current durable projection of one workflow run. */
export struct workflow_run {
  std::string                       id_;                            /**< Run identifier. */
  std::string                       definition_id_;                 /**< Frozen definition-version identifier. */
  std::optional<std::string>        parent_run_id_;                 /**< Optional parent run. */
  std::string                       root_run_id_;                   /**< Root run in this execution tree. */
  std::optional<std::string>        continued_from_run_id_;         /**< Optional preceding history generation. */
  std::uint64_t                     history_generation_;            /**< Generation within the root lineage. */
  std::optional<std::string>        parent_command_key_;            /**< Parent command that created this run. */
  run_status                        status_;                        /**< Current durable lifecycle state. */
  std::string                       input_json_;                    /**< Validated workflow input as JSON. */
  std::optional<std::string>        result_json_;                   /**< Terminal success result as JSON. */
  std::optional<std::string>        error_json_;                    /**< Terminal or suspension error as JSON. */
  std::string                       policy_snapshot_json_;          /**< Immutable effective policy as JSON. */
  std::string                       budget_snapshot_json_;          /**< Immutable effective budgets as JSON. */
  bool                              auto_resume_;                   /**< Whether startup recovery may resume the run. */
  std::optional<run_control_intent> control_intent_;                /**< Current durable operator intent. */
  std::uint64_t                     control_generation_;            /**< Monotonic accepted-control generation. */
  std::optional<std::string>        control_origin_run_id_;         /**< Directly controlled root that propagated intent. */
  std::optional<timestamp>          control_requested_at_;          /**< Current control acceptance time. */
  std::uint64_t                     cancellation_generation_;       /**< Authoritative cancellation fence. */
  std::uint64_t                     replay_count_;                  /**< Completed deterministic replay evaluations. */
  std::uint64_t                     resume_count_;                  /**< Completed interruption recoveries. */
  std::uint64_t                     last_event_sequence_;           /**< Latest committed history sequence. */
  std::optional<timestamp>          started_at_;                    /**< First transition to running. */
  std::optional<timestamp>          suspended_at_;                  /**< Most recent suspension time. */
  std::optional<timestamp>          completed_at_;                  /**< Terminal transition time. */
  timestamp                         created_at_;                    /**< Run creation time. */
  timestamp                         updated_at_;                    /**< Latest projection update time. */
  std::optional<std::string>        evaluation_owner_{};            /**< Worker evaluating a `running` run. */
  std::optional<timestamp>          evaluation_lease_expires_at_{}; /**< When that worker's evaluation lease ends. */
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

/** @brief An evaluation lease: who evaluates a `running` run, and until when. */
export struct evaluation_lease {
  std::string owner_;      /**< The evaluating worker's identifier. */
  timestamp   expires_at_; /**< When the lease ends unless renewed. */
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
  /** The lease a transition to `running` takes; ignored for any other target. Leaving `running` clears it. */
  std::optional<evaluation_lease> evaluation_lease_{};
};

/** @brief When a group of owned child runs resolves. */
export enum class child_failure_mode {
  collect_all, /**< When every item has settled. */
  fail_fast,   /**< At the first item that doesn't complete, or when every item has settled. */
};

/** @brief Where one item of a child group is. */
export enum class child_item_status {
  waiting, /**< Not started yet. */
  started, /**< Its child run exists and hasn't ended. */
  settled, /**< Its child run ended, or the item was refused. */
  skipped, /**< Never started: its group or its parent ended first. */
};

/** @brief One item of a child group as the evaluation issued it. */
export struct child_item_request {
  std::string                item_key_;      /**< Unique within the group; also its place in the outcome. */
  std::string                workflow_ref_;  /**< The workflow as the script named it (`name` or `name@version`). */
  std::optional<std::string> definition_id_; /**< What it resolved to when first recorded; empty when refused. */
  std::string                input_json_;    /**< The child's input. */
  std::optional<std::string> refusal_json_;  /**< Why it can't start, when resolution refused it. */
  /** The capabilities the child may hold, by name, sorted and without repeats; none to hold all of its parent's
   *  grants (`lua-5.5-v11`). Resolved against the parent's grants when the child starts. */
  std::optional<std::vector<std::string>> grant_names_{};
  /** The input the child's run is created with, when resolution filled it in; `input_json_` stays what the script
   *  gave, which replay compares. */
  std::optional<std::string> run_input_json_{};
};

/** @brief Request to make a running run wait on a group of owned children. */
export struct request_children_request {
  std::string                     run_id_;            /**< The parent, `running`. */
  std::uint64_t                   expected_sequence_; /**< The parent's latest sequence, as its evaluation read it. */
  std::string                     command_key_;       /**< The group's command key. */
  child_failure_mode              on_failure_;        /**< When the group resolves. */
  std::uint32_t                   concurrency_;       /**< Most items live at once, 1 to 256. */
  std::vector<child_item_request> items_;             /**< 1 to 10,000 items, in start and result order. */
  std::string                     event_id_;          /**< The `children.requested` event's identifier. */
  std::string                     correlation_id_;    /**< Cross-run correlation identifier. */
  timestamp                       created_at_;        /**< Commit time. */
};

/** @brief Values for sending a signal to a run's inbox. */
export struct signal_request {
  std::optional<std::string>   lineage_ref_;    /**< Lineage the caller acts through, or empty. */
  std::string                  run_id_;         /**< The run; the caller must own it. */
  std::string                  name_;           /**< 1 to 128 bytes of letters, digits, `.`, `:`, `_` and `-`. */
  std::string                  payload_json_;   /**< Valid JSON, at most 64 KiB. */
  std::string                  signal_id_;      /**< The new signal's identifier. */
  std::string                  event_id_;       /**< The `signal.received` event's identifier, if it is delivered at once. */
  std::string                  correlation_id_; /**< Cross-run correlation identifier. */
  timestamp                    sent_at_;        /**< Commit time. */
  request_identity             request_;        /**< Idempotency identity; its scope is the acting principal. */
  std::optional<std::uint64_t> expected_run_sequence_{}; /**< Send only if the run's last event sequence is still this
; a run that moved is `conflict`. */
};

/** @brief What a send did: queued in the inbox, or delivered to a run waiting on its name. */
export struct signal_send_result {
  std::string   signal_id_;   /**< The signal, or the first send's when replayed. */
  std::uint64_t ordinal_{};   /**< Its delivery ordinal in the run. */
  bool          delivered_{}; /**< Whether a waiting receive consumed it in the same transaction. */
  bool          replayed_{};  /**< Whether the request ledger supplied the outcome. */
};

/** @brief One signal in a run's inbox. */
export struct workflow_signal {
  std::string                id_;                      /**< The signal. */
  std::string                run_id_;                  /**< Its run. */
  std::uint64_t              ordinal_{};               /**< Its delivery ordinal in the run, from 1. */
  std::string                name_;                    /**< Its name. */
  std::string                payload_json_;            /**< Its payload. */
  bool                       consumed_{};              /**< Whether a receive consumed it. */
  std::optional<std::string> consumed_by_command_key_; /**< The receive that consumed it. */
  timestamp                  sent_at_;                 /**< When it was sent. */
  std::optional<timestamp>   consumed_at_;             /**< When it was consumed. */
};

/** @brief Values for recording a run's `workflow.receive`. */
export struct request_signal_request {
  std::string                 run_id_;             /**< The run, `running`. */
  std::uint64_t               expected_sequence_;  /**< The run's latest sequence, as its evaluation read it. */
  std::string                 command_key_;        /**< The receive's command key, unique in the run. */
  std::string                 name_;               /**< The signal name it waits for. */
  std::optional<std::int64_t> timeout_ms_;         /**< 0 to 30 days, or none to wait without a deadline. */
  std::string                 requested_event_id_; /**< The `signal.requested` event's identifier. */
  std::string                 outcome_event_id_;   /**< The outcome event's identifier, if it settles at once. */
  std::string                 correlation_id_;     /**< Cross-run correlation identifier. */
  timestamp                   created_at_;         /**< Commit time. */
};

/** @brief How a durable timer's time was asked for. */
export enum class timer_kind {
  sleep, /**< A duration from when the timer is recorded. */
  until, /**< An absolute time, in epoch milliseconds. */
};

/** @brief Values for recording a run's durable timer and moving it to `waiting_timer`. */
export struct request_timer_request {
  std::string   run_id_;            /**< The run, `running`. */
  std::uint64_t expected_sequence_; /**< The run's latest sequence, as its evaluation read it. */
  std::string   command_key_;       /**< The timer's command key, unique in the run. */
  timer_kind    kind_;              /**< How its time was asked for. */
  std::int64_t  requested_ms_;      /**< The duration, or the absolute time, the script asked for. */
  timestamp     fire_at_;           /**< When it fires. */
  std::string   timer_id_;          /**< The timer row's identifier. */
  std::string   event_id_;          /**< The `timer.scheduled` event's identifier. */
  std::string   correlation_id_;    /**< Cross-run correlation identifier. */
  timestamp     created_at_;        /**< Commit time. */
};

/** @brief A group of owned children, as stored. */
export struct child_group {
  std::string                  parent_run_id_;   /**< The parent run. */
  std::string                  command_key_;     /**< The group's command key. */
  child_failure_mode           on_failure_;      /**< When it resolves. */
  std::uint32_t                concurrency_;     /**< Most items live at once. */
  std::uint32_t                item_count_;      /**< Its items. */
  std::string                  group_digest_;    /**< SHA-256 over the ordered (item key, workflow, input hash) list. */
  bool                         open_{};          /**< Whether it is still unresolved. */
  std::optional<std::uint64_t> settled_through_; /**< The last settlement its outcome includes, once resolved. */
  std::optional<std::string>   triggered_by_;    /**< The item that resolved a `fail_fast` group early. */
  timestamp                    created_at_;      /**< When it was requested. */
  std::optional<timestamp>     resolved_at_;     /**< When it resolved. */
};

/** @brief One item of a child group, as stored. */
export struct child_item {
  std::string                  parent_run_id_;   /**< The parent run. */
  std::string                  command_key_;     /**< Its group's command key. */
  std::string                  item_key_;        /**< Its key within the group. */
  std::uint32_t                ordinal_{};       /**< Its place in start and result order. */
  std::string                  workflow_ref_;    /**< The workflow as the script named it. */
  std::optional<std::string>   definition_id_;   /**< What that resolved to; empty when refused. */
  std::string                  input_json_;      /**< The child's input. */
  std::string                  input_sha256_;    /**< Lowercase hexadecimal digest of the input. */
  std::optional<std::string>   child_run_id_;    /**< Its child run, once started. */
  child_item_status            status_;          /**< Where it is. */
  std::optional<std::uint64_t> settle_ordinal_;  /**< Its place in its group's settlement order. */
  std::optional<std::string>   terminal_status_; /**< `completed`, `failed`, `cancelled`, `nondeterministic` or `refused`. */
  std::optional<std::string>   refusal_json_;    /**< Why it was refused. */
};

/** @brief What resolving a group did. */
export struct child_group_resolution {
  child_group              group_;              /**< The group, now resolved. */
  workflow_run             parent_;             /**< The parent after resolution: `runnable`, unless a pause holds it. */
  std::vector<std::string> unsettled_children_; /**< Started children a `fail_fast` resolution leaves live, to cancel. */
};

/** @brief An item a group's outcome includes, with what its child returned. */
export struct settled_child {
  std::string                item_key_;         /**< The item's key. */
  std::uint32_t              ordinal_{};        /**< Its position in the group. */
  std::uint64_t              settle_ordinal_{}; /**< Its place in the group's settlement order. */
  std::string                terminal_status_;  /**< `completed`, `failed`, `cancelled`, `nondeterministic` or `refused`. */
  std::optional<std::string> child_run_id_;     /**< The child run; none when refused before it started. */
  std::optional<std::string> body_json_;        /**< The result when completed, else the error or the refusal. */
};

/** @brief Request to start a detached run for a parent's command, and wake the parent. */
export struct start_detached_request {
  std::string   run_id_;              /**< The parent, `running`. */
  std::uint64_t expected_sequence_{}; /**< The parent's sequence its evaluation read. */
  std::string   command_key_;         /**< The command's key, unique per parent. */
  std::string   workflow_ref_;        /**< The workflow as the script named it. */
  std::string   input_json_;          /**< The input the script gave. */
  /** The input the new run is created with, when resolution filled it in. */
  std::optional<std::string> run_input_json_{};
  std::optional<std::string> definition_id_;  /**< The resolved definition; none when refused. */
  std::optional<std::string> refusal_json_;   /**< Why the start was refused; none when resolved. */
  std::string                child_run_id_;   /**< The new run's identifier. */
  std::string                child_event_id_; /**< The new run's `workflow.started` event identifier. */
  std::string                event_id_;       /**< The parent's `child.started` event identifier. */
  timestamp                  created_at_{};   /**< The start time. */
  /** The capabilities the new run may hold, by name; none to hold all of the parent's grants
   *  (`lua-5.5-v11`). A name the parent doesn't hold refuses the start with `capability_not_granted`. */
  std::optional<std::vector<std::string>> grant_names_{};
};

/** @brief An owned child the engine must cancel: left live by a `fail_fast` group or a closing parent. */
export struct child_to_cancel {
  std::string                run_id_;                /**< The child run. */
  std::uint64_t              last_event_sequence_{}; /**< Its sequence, for the control's fence. */
  std::optional<std::string> principal_;             /**< An owner to act as; none when the child has no owner. */
  std::optional<std::string> lineage_ref_;           /**< That owner's lineage reference. */
};

/** @brief Request to hold a finished run until its owned children end. */
export struct close_run_request {
  std::string                run_id_;              /**< The run, `running`. */
  std::uint64_t              expected_sequence_{}; /**< Its sequence the evaluation read. */
  bool                       completed_{};         /**< Whether the script completed; otherwise it failed. */
  std::optional<std::string> result_json_;         /**< The result, when completed. */
  std::optional<std::string> error_json_;          /**< The error, when failed. */
  std::string                event_id_;            /**< The `workflow.closing` event identifier. */
  timestamp                  created_at_{};        /**< The decision time. */
};

/**
 * @brief The group digest of an ordered item list.
 * @param items The items, in order.
 * @return Lowercase hexadecimal SHA-256 over each item's key, workflow reference and input digest.
 */
export [[nodiscard]] auto child_group_digest(std::span<const child_item_request> items) -> std::string;

/**
 * @brief Request to append one immutable history event without changing a run's status.
 *
 * Every other append in this repository rides a status transition, because until now every durable
 * decision *was* a status change. A journaled liveness-hold decision is not: the run keeps running,
 * and what it records is a fact about who retains the host, not about where the run has got to.
 * `transition_run` cannot express it -- `transition_allowed` refuses `from == to` by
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

/** @brief Which runs to read: of a principal's in `workflow_repository::owned_runs_page`, of a file's in `runs_in_file`. Both
 * apply when both are set. */
export struct run_filter {
  bool live_only_{}; /**< Only runs that haven't ended: not `completed`, `failed`, `cancelled` or `nondeterministic`. */
  std::optional<run_status> status_{}; /**< Only runs in this status. */
};

/** @brief Typed access to workflow definitions, run projections, and history. */
export class workflow_repository {
  database*              _database;
  mutable std::mutex     _hook_mutex;
  event_hook             _hook;
  definition_lookup_hook _definition_lookup_hook;

  // Tells the event hook, if any, that @p run_id committed @p sequence.
  auto _notify(std::string_view run_id, std::uint64_t sequence) const -> void;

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
   * Runs in a `writer_transaction`, so inside a caller's transaction it joins it.
   *
   * @param request Frozen run input and initial event metadata.
   * @param idempotency Optional request identity whose replay decision and outcome
   *                    share this transaction; the operation is `run.start`, or `bundle.start`
   *                    with a bundle admission.
   * @param payload_factory Optional non-suspending payload builder invoked after
   *                        definition validation while the transaction is held.
   * @param deterministic_failure Optional refusal to record under @p idempotency
   *                              instead of creating domain rows.
   * @param bundle_admission Optional bundle admission committed in the same transaction as
   *                         the run, its request row and its owner row; it
   *                         requires a request identity whose scope is the principal.
   * @param hold Optional hold of a root run's start: the run, its question and the question's event are committed
   *             with it, and the run waits in `waiting_user` until the start is settled.
   * @return Created (or replayed) projection, or a classified store error. A recorded or
   *         replayed refusal is `invalid_state` with the message `"<code>\n<message>"`.
   */
  auto create_run(const new_workflow_run& request, std::optional<request_identity> idempotency = std::nullopt,
                  started_payload_factory             payload_factory       = {},
                  std::optional<request_failure>      deterministic_failure = std::nullopt,
                  std::optional<new_bundle_admission> bundle_admission      = std::nullopt,
                  std::optional<new_start_hold>       hold                  = std::nullopt) -> std::expected<workflow_run, error>;

  /**
   * @brief Store a consumer's built-in definition, or confirm it is already stored unchanged.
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
   * @brief Read a run's copies of slots' code, whether or not it can call them.
   * @param run_id Run identifier.
   * @return The copies sorted by slot, or a store error.
   */
  [[nodiscard]] auto run_slots(std::string_view run_id) const -> std::expected<std::vector<run_slot>, error>;
  /**
   * @brief Read the copies a run can call: those whose slot its own bundle's manifest names.
   * @param run_id Run identifier.
   * @return The copies with their contracts, sorted by slot, or a store error.
   */
  [[nodiscard]] auto usable_slots(std::string_view run_id) const -> std::expected<std::vector<usable_slot>, error>;
  /**
   * @brief Read the Lua activities the manifest of a run's own bundle names.
   * @param run_id Run identifier.
   * @return Them, empty when the run is of no bundle or its manifest names none, or a store error.
   */
  [[nodiscard]] auto bundle_activities(std::string_view run_id) const -> std::expected<std::vector<bundle_activity>, error>;
  /**
   * @brief Read the capability grants a run holds.
   * @param run_id Run identifier.
   * @return Its grants sorted by capability, empty when it holds none or doesn't exist, or a store error.
   */
  [[nodiscard]] auto grants(std::string_view run_id) const -> std::expected<std::vector<capability_grant>, error>;
  /**
   * @brief Read which run started a detached run with `workflow.start`.
   * @param run_id Run identifier.
   * @return The starting run's id, empty when the run was not started that way or doesn't exist, or a store error.
   */
  [[nodiscard]] auto started_by(std::string_view run_id) const -> std::expected<std::optional<std::string>, error>;

  /**
   * @brief List every non-terminal workflow projection for startup recovery.
   * @return Runs ordered by creation time and identifier, or a store error.
   */
  [[nodiscard]] auto non_terminal_runs() const -> std::expected<std::vector<workflow_run>, error>;

  /**
   * @brief Read a bounded stable page of every run, newest first.
   * @param before_id Optional exclusive cursor: the last run of the previous page.
   * @param limit Maximum rows, from one through 1000.
   * @return Runs ordered by creation time and identifier, descending, or a store error.
   */
  [[nodiscard]] auto runs_page(std::optional<std::string_view> before_id, std::size_t limit) const
      -> std::expected<std::vector<workflow_run>, error>;

  /**
   * @brief Read a bounded stable page of the runs one principal owns, newest first.
   *
   * A run is the principal's when `run_owners` names it as an owner, through any lineage. Runs it doesn't own are
   * absent, as if they didn't exist.
   * @param principal The owning principal.
   * @param filter Which of its runs: every one, those that haven't ended, or those in one status.
   * @param before_id Optional exclusive cursor: the last run of the previous page.
   * @param limit Maximum rows, from one through 1000.
   * @return Runs ordered by creation time and identifier, descending, or a store error.
   */
  [[nodiscard]] auto owned_runs_page(std::string_view principal, run_filter const& filter,
                                     std::optional<std::string_view> before_id, std::size_t limit) const
      -> std::expected<std::vector<workflow_run>, error>;

  /**
   * @brief List runnable workflow projections for deterministic worker admission.
   * @return Runnable runs ordered by creation time and identifier, or a store error.
   */
  [[nodiscard]] auto runnable_runs() const -> std::expected<std::vector<workflow_run>, error>;

  /**
   * @brief Make a running run wait on a group of owned children.
   *
   * In one transaction: the group and its items, items refused at resolution settled at once, the run moved to
   * `waiting_children`, and a `children.requested` event. Fenced on the run being `running` at the expected
   * sequence.
   * @param request The group.
   * @return The run, now `waiting_children`, or a store error (`conflict` when the run moved).
   */
  auto request_children(const request_children_request& request) -> std::expected<workflow_run, error>;

  /**
   * @brief Record a durable timer for a run and move it from `running` to `waiting_timer`.
   *
   * One transaction: the `workflow_sleep` timer, the `timer.scheduled` event and the transition, fenced on the run's
   * sequence and on it having no control intent.
   * @param request The timer.
   * @return The waiting run, or a `conflict` when it changed, or `invalid_data` for a bad request.
   */
  auto request_timer(const request_timer_request& request) -> std::expected<workflow_run, error>;

  /**
   * @brief Fire every due `workflow_sleep` timer whose run waits on it and has no control intent.
   *
   * Each fires in its own transaction: the timer is marked fired, `timer.fired` records `{command_key, fired_at}`,
   * and the run becomes runnable.
   * @param now Scan time, recorded as each timer's fire time.
   * @param new_event_id Returns a new event identifier, once per timer.
   * @return Number of timers fired.
   */
  auto fire_due_sleeps(timestamp now, const std::function<std::string()>& new_event_id) -> std::expected<std::size_t, error>;

  /**
   * @brief Send a signal to a run's inbox.
   *
   * Authorized by the run's owners and idempotent by its request key. The signal never touches the run's history;
   * when the run waits on its name with no control intent, the same transaction consumes the oldest signal of that
   * name, records `signal.received` and makes the run runnable.
   * @param request The signal.
   * @return What the send did; `not_found` for a run the caller doesn't own, `invalid_data` for a bad name or
   *         payload, `invalid_state` for an ended run or a full inbox.
   */
  auto send_signal(const signal_request& request) -> std::expected<signal_send_result, error>;

  /**
   * @brief Record a run's `workflow.receive` and settle it if it can.
   *
   * One transaction, fenced on the run's sequence: the wait and `signal.requested`; then, with a matching signal in
   * the inbox, `signal.received` and `runnable`; with a zero timeout and none, `signal.timed_out` and `runnable`;
   * otherwise `waiting_signal`.
   * @param request The receive.
   * @return The run after it, or a `conflict` when it changed.
   */
  auto request_signal(const request_signal_request& request) -> std::expected<workflow_run, error>;

  /**
   * @brief Settle open receives: deliver a waiting signal, or time out a due wait.
   *
   * Only waits whose run is `waiting_signal` with no control intent. A matching signal wins over a due timeout.
   * Each settles in its own transaction and makes its run runnable.
   * @param now Scan time.
   * @param new_event_id Returns a new event identifier, once per wait.
   * @return Number of waits settled.
   */
  auto settle_signal_waits(timestamp now, const std::function<std::string()>& new_event_id) -> std::expected<std::size_t, error>;

  /**
   * @brief Read a run's inbox, consumed signals included, in delivery order.
   * @param run_id The run.
   * @return Its signals.
   */
  [[nodiscard]] auto signals(std::string_view run_id) const -> std::expected<std::vector<workflow_signal>, error>;

  /**
   * @brief Read the manifest of the bundle that starts a definition.
   * @param definition_id The definition.
   * @return The manifest; none when no bundle starts it, or the bundle was installed without one; or a store error.
   */
  [[nodiscard]] auto definition_manifest(std::string_view definition_id) const
      -> std::expected<std::optional<std::string>, error>;

  /**
   * @brief Say whether a run, or a run it came from, was still open when bundles gained manifests (migration 14).
   * @param run_id The run.
   * @return Whether it or one of its parents, starters or predecessors was; or a store error.
   */
  [[nodiscard]] auto started_before_manifests(std::string_view run_id) const -> std::expected<bool, error>;

  /**
   * @brief The hold of a run's start.
   * @param run_id The run.
   * @return Empty when the run's start was never held, or a classified error.
   */
  [[nodiscard]] auto start_hold_of(std::string_view run_id) const -> std::expected<std::optional<start_hold>, error>;

  /**
   * @brief Who started a bundle run, and which bundle.
   * @param run_id The run.
   * @return Empty when the run was not started through a bundle, or a classified error.
   */
  [[nodiscard]] auto bundle_starter_of(std::string_view run_id) const -> std::expected<std::optional<bundle_starter>, error>;

  /**
   * @brief Read one child group.
   * @param parent_run_id The parent run.
   * @param command_key The group's command key.
   * @return The group, none when it doesn't exist, or a store error.
   */
  [[nodiscard]] auto child_group(std::string_view parent_run_id, std::string_view command_key) const
      -> std::expected<std::optional<store::child_group>, error>;

  /**
   * @brief Read a group's items in ordinal order.
   * @param parent_run_id The parent run.
   * @param command_key The group's command key.
   * @return The items, or a store error.
   */
  [[nodiscard]] auto child_items(std::string_view parent_run_id, std::string_view command_key) const
      -> std::expected<std::vector<child_item>, error>;

  /**
   * @brief List the open groups of parents that are waiting on them, oldest first.
   * @return Those groups, or a store error.
   */
  [[nodiscard]] auto open_child_groups() const -> std::expected<std::vector<store::child_group>, error>;

  /**
   * @brief Start a group's next waiting item, if its concurrency has room.
   *
   * In one transaction: the child run (its parent, root and command key set, sharing its root's policy and
   * budget), its owners copied from its root, the item `started`, and the root's started-children count. An item
   * deeper than 8 levels below its root, or past its root's child ceiling, is settled `refused` instead. Nothing
   * starts while the parent isn't `waiting_children` or carries a control intent.
   * @param parent_run_id The parent run.
   * @param command_key The group's command key.
   * @param child_run_id The new run's identifier.
   * @param event_id The child's `workflow.started` event identifier.
   * @param now The start time.
   * @return The item started or refused, none when nothing could start, or a store error.
   */
  auto start_next_child(std::string_view parent_run_id, std::string_view command_key, std::string_view child_run_id,
                        std::string_view event_id, timestamp now) -> std::expected<std::optional<child_item>, error>;

  /**
   * @brief Resolve a group whose condition holds.
   *
   * In one transaction: the group resolved through its latest settlement, a `fail_fast` group's waiting items
   * skipped, the parent made `runnable` (a pause keeps it waiting), and a `children.resolved` event.
   * @param parent_run_id The parent run.
   * @param command_key The group's command key.
   * @param event_id The `children.resolved` event identifier.
   * @param now The resolution time.
   * @return What it did, none when the condition doesn't hold yet, or a store error.
   */
  auto resolve_child_group(std::string_view parent_run_id, std::string_view command_key, std::string_view event_id, timestamp now)
      -> std::expected<std::optional<child_group_resolution>, error>;

  /**
   * @brief The items a resolved group's outcome includes: those settled through its `settled_through`.
   *
   * Children that settle after the group resolved are left out, so every replay sees the same outcome.
   * @param parent_run_id The parent run.
   * @param command_key The group's command key.
   * @return The items in item order, each with its child's result or error; empty while the group is open.
   */
  auto settled_children(std::string_view parent_run_id, std::string_view command_key) const
      -> std::expected<std::vector<settled_child>, error>;

  /**
   * @brief Start a detached run for a parent's command and make the parent runnable again.
   *
   * In one transaction: the new root run (unless the start is refused), with the parent's root's owners and
   * admission snapshots and its `started_by` columns set, the parent `runnable`, and a `child.started` event on
   * the parent. Fenced on the parent's status and sequence; the `started_by` index refuses a second start of
   * one command.
   * @param request The start.
   * @return The parent after the start, or a store error (`conflict` when the parent moved).
   */
  auto start_detached(const start_detached_request& request) -> std::expected<workflow_run, error>;

  /**
   * @brief How many of a run's owned children are not terminal.
   * @param run_id The parent run.
   * @return The count, or a store error.
   */
  auto live_children(std::string_view run_id) const -> std::expected<std::size_t, error>;

  /**
   * @brief The principals that own a run, in the order they were recorded.
   * @param run_id The run.
   * @return Each owner's principal (repeated principals once), or a store error.
   */
  auto run_principals(std::string_view run_id) const -> std::expected<std::vector<std::string>, error>;

  /**
   * @brief Record a finished script's outcome and hold the run in `waiting_children` until its owned children end.
   *
   * In one transaction: `running` to `waiting_children`, fenced on the sequence, and a `workflow.closing` event
   * carrying the outcome. `finish_closing` writes the terminal status once no owned child is live.
   * @param request The outcome.
   * @return The run after, or a store error (`conflict` when it moved).
   */
  auto close_run(const close_run_request& request) -> std::expected<workflow_run, error>;

  /**
   * @brief The runs held by `workflow.closing`, still `waiting_children`.
   * @return Their identifiers, oldest first.
   */
  auto closing_runs() const -> std::expected<std::vector<std::string>, error>;

  /**
   * @brief Write a closing run's recorded outcome once none of its owned children is live.
   * @param run_id The closing run.
   * @param event_id The terminal event identifier.
   * @param now The completion time.
   * @return The run when it ended, none while children are live or when it isn't closing, or a store error.
   */
  auto finish_closing(std::string_view run_id, std::string_view event_id, timestamp now)
      -> std::expected<std::optional<workflow_run>, error>;

  /**
   * @brief The owned children the engine must cancel.
   *
   * Started children of a resolved `fail_fast` group, and every child of a closing run, that are neither terminal
   * nor already being cancelled. Each is listed with an owner to act as, so the caller cancels it through run control.
   * @return The children, oldest first.
   */
  auto children_to_cancel() const -> std::expected<std::vector<child_to_cancel>, error>;

  /**
   * @brief Extend a live evaluation lease, fenced on its owner.
   * @param run_id The run being evaluated.
   * @param owner The worker holding the lease.
   * @param now The renewal time; an already expired lease is not renewed.
   * @param expires_at The new end of the lease.
   * @return Whether the lease was renewed, or a store error.
   */
  auto renew_evaluation_lease(std::string_view run_id, std::string_view owner, timestamp now, timestamp expires_at)
      -> std::expected<bool, error>;

  /**
   * @brief List `running` runs whose evaluation lease has expired.
   *
   * A `running` run with no lease wasn't claimed by a worker (it predates the lease columns, or a caller moved it
   * itself), so it isn't listed: it is left to a startup recovery, as before leases.
   * @param now The time leases are compared against.
   * @return Those runs without a control intent, oldest first, or a store error.
   */
  [[nodiscard]] auto expired_evaluations(timestamp now) const -> std::expected<std::vector<workflow_run>, error>;

  /**
   * @brief The earliest end of a live evaluation lease, for a scheduler's next deadline.
   * @param now Only leases ending after this count; one already over is recovered, not waited for.
   * @return That time, none when no uncontrolled `running` run has a live lease, or a store error.
   */
  [[nodiscard]] auto next_evaluation_lease_expiry(timestamp now) const -> std::expected<std::optional<timestamp>, error>;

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

/**
 * @brief Name an effect class as the store records it: `pure`, `idempotent`, `reconcilable`, `at_most_once` or `unsafe`.
 * @param effect The effect class.
 * @return Its stable name.
 */
export [[nodiscard]] auto activity_effect_name(activity_effect effect) noexcept -> std::string_view;

/// A call's retry policy and timeouts, as `lua-5.5-v7` freezes them in `activities.retry_policy_json`.
export struct call_policy {
  std::uint32_t                            max_attempts_;    ///< Attempts in all, 1 to 100.
  std::chrono::milliseconds                initial_;         ///< The first retry's delay.
  double                                   backoff_;         ///< The delay's multiplier per attempt, 1 to 10.
  std::chrono::milliseconds                max_;             ///< The delay's cap.
  bool                                     jitter_;          ///< Draw each delay uniformly from [d/2, d].
  std::vector<std::string>                 non_retryable_;   ///< Error codes never retried, sorted.
  std::optional<std::chrono::milliseconds> attempt_timeout_; ///< One attempt's limit, if any.
  std::optional<std::chrono::milliseconds> timeout_;         ///< The whole activity's limit, if any.
};

/// Reads a `schema_version: 2` retry policy document.
/// @param retry_policy_json An activity's `retry_policy_json`.
/// @return The policy, or nothing for any other document: the legacy `{"max_attempts":1}`, under which the
///         handler alone decides whether to retry, or a document this engine doesn't know.
export [[nodiscard]] auto parse_call_policy(std::string_view retry_policy_json) -> std::optional<call_policy>;

/** @brief One activity a worker can run: a registered type with the effect class its handler declares. */
export struct served_activity {
  std::string     activity_type_; /**< Registered activity type. */
  activity_effect effect_;        /**< The effect class the registration declares. */
  /**
   * Most attempts of this type the claiming worker may hold `running` at once. A claim skips the
   * type while the worker's running attempts of it reach this; empty is unlimited.
   */
  std::optional<std::size_t> max_running_{};

  /**
   * @brief Compare every field.
   * @param other Entry compared against this one.
   * @return `true` when type, effect and limit match.
   */
  [[nodiscard]] auto operator==(const served_activity& other) const -> bool = default;
};

/**
 * @brief Pending work of one type, effect and contract, and whether the asking process serves it.
 *
 * Read by `activity_repository::pending_activities`. Waiting-for-retry activities count as
 * pending here, because they need a serving worker once their timer fires.
 */
export struct pending_activity_group {
  std::string                activity_type_;       /**< Activity type. */
  activity_effect            effect_;              /**< Recorded effect class. */
  std::optional<std::string> contract_id_;         /**< Pinned contract row, or empty for an unpinned activity. */
  bool                       served_{};            /**< Whether the asking process could claim these. */
  std::size_t                activities_{};        /**< Pending and waiting-for-retry activities in the group. */
  std::size_t                runs_{};              /**< Distinct runs they belong to. */
  timestamp                  oldest_created_at_{}; /**< When the oldest of them was scheduled. */
};

/// A pool of slots, as a host sets it.
export struct pool_definition {
  std::string   name_;       ///< 1 to 64 characters of `a-z`, `0-9`, `_`, `.` and `-`.
  std::uint32_t capacity_{}; ///< Its slots, at least 1.
  /// Compares every field.
  /// @param other The definition compared against.
  /// @return Whether both are the same.
  [[nodiscard]] auto operator==(const pool_definition& other) const -> bool = default;
};

/// Slots of one pool: what an activity, a caller outside a run or a bundle's manifest asks for.
export struct pool_use {
  std::string   pool_;    ///< The pool's name.
  std::uint32_t slots_{}; ///< How many of its slots, at least 1.
  /// Compares every field.
  /// @param other The use compared against.
  /// @return Whether both are the same.
  [[nodiscard]] auto operator==(const pool_use& other) const -> bool = default;
};

/// The most slots one use may name, and the largest capacity a pool may have.
export inline constexpr std::uint32_t max_pool_slots = 1'000'000;

/// Whether @p name can name a pool.
/// @param name The name.
/// @return Whether it is 1 to 64 characters of `a-z`, `0-9`, `_`, `.` and `-`.
export [[nodiscard]] auto valid_pool_name(std::string_view name) noexcept -> bool;

/// Whether a request for slots holds them yet.
export enum class pool_request_state {
  waiting, ///< It waits for its turn.
  held,    ///< The caller holds the slots.
};

/// One request for slots, held or waiting: an activity's, or a caller's outside a run.
export struct pool_entry {
  std::optional<std::string> run_id_;      ///< The activity's run.
  std::optional<std::string> activity_id_; ///< The activity.
  std::optional<std::string> holder_id_;   ///< The id a caller outside a run asked under.
  std::optional<std::string> label_;       ///< The label that caller gave.
  std::uint32_t              slots_{};     ///< Its slots of the pool it is listed under.
  timestamp                  since_{};     ///< Held: since when. Waiting: since when it has been in the queue.
  /// Waiting only: it could start but for a slot. One that waits for something else, such as a worker for its type,
  /// is false and holds nothing back.
  bool waits_for_slot_{};
  /// How long it has waited for a slot, up to the last time the queue was settled.
  std::chrono::milliseconds waited_{};
};

/// One pool: its capacity, who holds its slots and who waits, in the queue's order.
export struct pool_state {
  std::string             name_;       ///< The pool.
  std::uint32_t           capacity_{}; ///< Its slots; 0 for a pool the host no longer has but something still names.
  std::uint32_t           held_{};     ///< Slots held now; above the capacity only after it was lowered.
  std::vector<pool_entry> holders_{};  ///< Who holds them.
  std::vector<pool_entry> waiters_{};  ///< Who waits, the first in line first.
};

/// A request for slots by a caller outside a run.
export struct pool_request {
  std::string           holder_id_;          ///< The caller's id for it, unique; every later call names it.
  std::string           label_;              ///< Who it is, for `list`; at most 256 bytes.
  std::vector<pool_use> uses_;               ///< What it needs, granted together or not at all.
  timestamp             now_{};              ///< When it asks.
  timestamp             lease_expires_at_{}; ///< When it is dropped unless renewed.
};

/// The pools of one database: what a host sets, the slots callers outside a run hold, and who holds and waits. An
/// activity's slots need no call here: they are taken with its claim and given back when its attempt ends.
export class pool_repository {
  database* _database;

public:
  /// Attaches to an open database.
  /// @param target Must outlive this repository.
  explicit pool_repository(database& target) noexcept;

  /// Makes @p pools the database's pools, and settles the queue. A pool not named is removed: what holds its slots
  /// keeps them until it ends, and what waits for it is refused.
  /// @param pools The pools.
  /// @param now When.
  /// @return Success, or `invalid_data` for a bad name or capacity or a name given twice.
  auto configure(const std::vector<pool_definition>& pools, timestamp now) -> std::expected<void, error>;

  /// Returns the pools and their capacities, by name.
  /// @return The pools, or a store error.
  [[nodiscard]] auto definitions() const -> std::expected<std::vector<pool_definition>, error>;

  /// Asks for slots outside a run. It takes its place in the queue, and holds the slots at once when they are free
  /// and nothing older waits for them.
  /// @param request The request.
  /// @return Its state; `not_found` for an unknown pool; `invalid_data` for a bad request or more than a capacity.
  auto request(const pool_request& request) -> std::expected<pool_request_state, error>;

  /// Extends a request's lease and settles the queue: a caller that waits calls this until it holds the slots, and
  /// one that holds them calls it to keep them.
  /// @param holder_id The request.
  /// @param now When.
  /// @param lease_expires_at The new end of its lease.
  /// A request whose lease ran out but which nothing has removed yet is renewed: its slot or place was given to
  /// nobody, since every change of the queue removes expired requests first.
  /// @return Its state; `not_found` when it is gone: released, removed once its lease expired, or a capacity was
  ///         lowered below it.
  auto renew(std::string_view holder_id, timestamp now, timestamp lease_expires_at) -> std::expected<pool_request_state, error>;

  /// Returns a request's state without changing anything.
  /// @param holder_id The request.
  /// @return The state, or `not_found` once the request is removed.
  [[nodiscard]] auto state(std::string_view holder_id) const -> std::expected<pool_request_state, error>;

  /// Says that this process has a connected caller for a request, which therefore must not expire by this
  /// database's own doing: a stall of the process longer than the lease extends it before anything is removed. The
  /// mark is this connection's, so another process, or this one after it closes, expires the request as ever.
  /// @param holder_id The request.
  /// @param lease What to extend it by.
  /// @return Success, or a store error.
  auto attend(std::string_view holder_id, std::chrono::milliseconds lease) -> std::expected<void, error>;

  /// Lets go of requests this process no longer attends, as at an orderly stop: the waiting ones leave the queue,
  /// and the held ones keep their slots until their leases run out, since what their callers run goes on.
  /// @param holder_ids The requests.
  /// @param now When.
  /// @return Success, or a store error.
  auto abandon(std::span<const std::string> holder_ids, timestamp now) -> std::expected<void, error>;

  /// Gives slots back, or leaves the queue. Releasing a request that is gone does nothing.
  /// @param holder_id The request.
  /// @param now When.
  /// @return Success, or a store error.
  auto release(std::string_view holder_id, timestamp now) -> std::expected<void, error>;

  /// Returns every pool with who holds its slots and who waits.
  /// @param now When; expired leases are left out.
  /// @return The pools by name, or a store error.
  [[nodiscard]] auto list(timestamp now) const -> std::expected<std::vector<pool_state>, error>;
};

/** @brief Worker request to claim the next eligible durable activity. */
export struct claim_activity_request {
  std::string                worker_id_;                    /**< Worker acquiring the lease. */
  std::string                attempt_id_;                   /**< Identifier for the new concrete attempt. */
  timestamp                  now_;                          /**< Claim decision time. */
  timestamp                  lease_expires_at_;             /**< Exclusive lease deadline. */
  std::optional<std::size_t> result_bytes_reservation_{};   /**< Bounded canonical result capacity for this attempt. */
  std::optional<std::size_t> evidence_bytes_reservation_{}; /**< Bounded canonical evidence capacity for this attempt. */
  /** What this worker can run. Only activities of these types and effect classes are claimed; empty claims nothing. */
  std::vector<served_activity> served_{};
  /** Contract rows this worker can resolve. A pinned activity is claimed only when its contract is listed. */
  std::vector<std::string> resolvable_contracts_{};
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
  bool        overran_{};                 /**< Settled above its reservation: a proven or reconciled outcome charged in full. */
};

/** @brief Why a claimed attempt may not run: its root run's budget, or a pool's capacity, can no longer admit it. */
export struct budget_refusal {
  std::string code_;      /**< `resource_exhausted`, or `run_deadline_exceeded` once the run's deadline has passed. */
  std::string ceiling_;   /**< The ceiling reached: `attempt_ceiling`, `input_bytes`, `result_bytes`, `evidence_bytes`,
                             `run_deadline`, or `pool_capacity`, a pool that has fewer slots than the call asks. */
  std::uint64_t limit_{}; /**< Its value; for `run_deadline`, the deadline in Unix milliseconds. */
};

/** @brief Activity and attempt atomically created by one successful claim. */
export struct activity_claim {
  activity                                             activity_;    /**< Claimed logical activity projection. */
  activity_attempt                                     attempt_;     /**< New concrete attempt record. */
  std::optional<activity_attempt_resource_reservation> reservation_; /**< Durable reservation, when the root is budgeted. */
  /**
   * Set when the budget can never admit this attempt: the attempt holds no reservation, and its worker must fail it
   * with this refusal instead of running it.
   */
  std::optional<budget_refusal> refusal_{};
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
   * The store honours this only where repeating the effect is unsafe. A `pure` or
   * `idempotent` activity keeps its frozen contract that repetition is safe and is routed by the
   * ordinary retry rules, exactly as `recover_expired` returns one to `pending` on the same durable
   * shape; parking it here would make identical evidence resolve differently depending on whether
   * the worker returned or its host died.
   */
  bool unresolved_{};
  /**
   * Park the activity in `reconciliation_required` whatever its effect class: the handler knows an effect's outcome
   * is unclear and must not be repeated blindly. A Lua activity sets it for a once call it can't settle.
   */
  bool park_{};
  /** With `park_`, when an unreconciled park fails with `effect_outcome_unknown` (`expire_parks`); none waits. */
  std::optional<timestamp> park_expires_at_{};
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

/** @brief How much work waits in the store, read in one statement so every count is from one snapshot. */
export struct backlog {
  std::size_t runs_pending_;       /**< Runs created or runnable, waiting for an evaluation. */
  std::size_t runs_running_;       /**< Runs being evaluated now. */
  std::size_t runs_waiting_;       /**< Runs waiting for an activity, a retry, a timer, a signal, a child or an answer. */
  std::size_t runs_suspended_;     /**< Runs suspended after an interruption, or paused. */
  std::size_t activities_pending_; /**< Activities waiting for a worker to claim them. */
  std::size_t activities_parked_;  /**< Activities parked awaiting reconciliation. */
  std::size_t timers_armed_;       /**< Timers a scheduler pass would fire when due; as `armed_timers` counts them. */
};

/**
 * @brief Classification of one published durable effect record.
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
 * @brief Request to accept an outcome that committed evidence already proves.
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

  auto expire_due(timestamp now, const std::function<std::string()>& new_event_id, std::string_view scan,
                  std::string_view statuses, std::string_view error_json) -> std::expected<std::size_t, error>;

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
   * @brief Say why a call's `uses` can't be scheduled for a run.
   * @param run_id The scheduling run.
   * @param retry_policy_json The call's options document.
   * @return Nothing when it can, else the reason: an unknown pool, more slots than its capacity, or, for a run of a
   *         bundle, more than the bundle's manifest states; or a store error. `schedule` refuses the same.
   */
  [[nodiscard]] auto pool_refusal(std::string_view run_id, std::string_view retry_policy_json) const
      -> std::expected<std::optional<std::string>, error>;

  /**
   * @brief Bring the pools' queue up to date: grant what callers outside a run wait for, note which requests wait for
   *        a slot, and move the deadlines of the runs that waited. `claim_next` does this itself.
   * @param now When.
   * @return Success, or a store error.
   */
  auto settle_pools(timestamp now) -> std::expected<void, error>;

  /**
   * @brief Note that a worker runs as many activities as it may: it still serves its types, so their waits for a slot
   *        are counted, but nothing waits behind a request only it could start. Its next claim says where it has room.
   * @param worker_id The worker.
   * @return Success, or a store error. A worker with no room noted is left as it is, without a write.
   */
  auto mark_pool_worker_full(std::string_view worker_id) -> std::expected<void, error>;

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
   * @brief Find the row that froze a contract tuple, recording nothing.
   * @param identity The tuple, as `record_contract` takes it.
   * @return The row's identifier, empty when the tuple was never recorded, or a classified error.
   */
  [[nodiscard]] auto find_contract_id(const activity_contract_identity& identity) const
      -> std::expected<std::optional<std::string>, error>;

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
   * @brief Group pending and waiting-for-retry activities, marking whether a process serving @p served could claim them.
   *
   * A pure read. An activity is served when its type and effect class are in @p served and, if it
   * is pinned to a contract, the contract is in @p resolvable_contract_ids: exactly `claim_next`'s rule.
   *
   * @param served The asking process's registrations.
   * @param resolvable_contract_ids Contract rows the asking process can resolve.
   * @param run_id Only this run's activities, or empty for every run.
   * @return Groups by type, effect and contract, unserved first, then oldest first; or a classified error.
   */
  [[nodiscard]] auto pending_activities(const std::vector<served_activity>& served,
                                        const std::vector<std::string>&     resolvable_contract_ids,
                                        std::optional<std::string_view>     run_id = std::nullopt) const
      -> std::expected<std::vector<pending_activity_group>, error>;

  /**
   * @brief Atomically claim the oldest eligible activity and create its attempt.
   * @param request Worker, attempt, and lease timing values.
   * @return Claim, empty when no work is eligible, or a classified error.
   */
  auto claim_next(const claim_activity_request& request) -> std::expected<std::optional<activity_claim>, error>;

  /**
   * @brief Name the capabilities an activity's contract requires that its run holds no grant for.
   * @param activity_id Activity identifier.
   * @return The missing names, sorted; empty when it pinned no contract or its run holds every grant.
   */
  [[nodiscard]] auto missing_grants(std::string_view activity_id) const -> std::expected<std::vector<std::string>, error>;

  /**
   * @brief Extend a running attempt lease under worker and generation fencing.
   * @param request Current ownership proof and new lease deadline.
   * @return Updated activity projection or a stale-ownership conflict.
   */
  auto heartbeat(const activity_heartbeat& request) -> std::expected<activity, error>;

  /**
   * @brief End a running attempt's lease now, under worker and generation fencing.
   *
   * For a worker that stops before its attempt finished: recovery may then act on the attempt at once,
   * by the same rules as an expired lease, instead of waiting for the lease to run out.
   * `lease_expires_at_` is ignored; the lease ends at `now_`.
   * @param request Current ownership proof and the release time.
   * @return Success, also when the lease was no longer this worker's to release.
   */
  auto release_lease(const activity_heartbeat& request) -> std::expected<void, error>;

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
   * @brief Fail every pending or retrying activity whose `timeout_at` has passed.
   *
   * Each fails with `activity_timed_out`, which isn't retryable; its retry timer is cancelled, `activity.failed` is
   * recorded, and its run becomes runnable. A run with a control intent is left for its control to settle. A running
   * activity is its worker's to time out; if the worker is lost, recovery returns the activity here.
   * @param now Scan time.
   * @param new_event_id Returns a new event identifier, once per expired activity.
   * @return Number of activities expired.
   */
  auto expire_timed_out(timestamp now, const std::function<std::string()>& new_event_id) -> std::expected<std::size_t, error>;

  /**
   * @brief Fail every parked activity whose park deadline has passed.
   *
   * A Lua activity parks when a once call's outcome is unclear; its run's park timeout sets the deadline. Each fails
   * with `effect_outcome_unknown`, which isn't retryable, as `expire_timed_out` fails a timed-out one. A run with a
   * control intent is left for its control to settle. A park the run's owner reconciled first is not touched.
   * @param now Scan time.
   * @param new_event_id Returns a new event identifier, once per expired activity.
   * @return Number of activities failed.
   */
  auto expire_parks(timestamp now, const std::function<std::string()>& new_event_id) -> std::expected<std::size_t, error>;

  /**
   * @brief Reconcile all expired running leases according to effect class.
   * @param now Recovery scan time.
   * @return Counts returned to pending and stopped for reconciliation.
   */
  auto recover_expired(timestamp now) -> std::expected<activity_recovery, error>;

  /**
   * @brief Read the earliest moment at which `fire_due_timers`, `expire_timed_out` or `recover_expired` has work.
   *
   * The earliest pending retry timer that `fire_due_timers` would fire (its run has no control intent
   * and the activity's cancellation generation is current), and the earliest running lease. A scheduler
   * sleeps until this moment instead of scanning on an interval.
   * @return The moment, which may already have passed, or empty when neither has any.
   */
  [[nodiscard]] auto next_deadline() const -> std::expected<std::optional<timestamp>, error>;

  /**
   * @brief Count the armed durable timers: the pending timers a scheduler pass would fire when due.
   *
   * Retry timers that `fire_due_timers` would fire (their run has no control intent and the activity's cancellation
   * generation is current), and `workflow.sleep` timers whose run waits on them and has no control intent.
   * A timer of a paused or cancelled run is not armed: the run waits on its owner first. An idle daemon
   * that has one stays up, however far off it is due.
   * @return The count.
   */
  [[nodiscard]] auto armed_timers() const -> std::expected<std::size_t, error>;

  /**
   * @brief Say whether an activity this process could claim waits for nothing but a slot of a pool. An idle daemon
   *        with one stays up: nothing else would claim it once the slot is free.
   * @param served What this process serves.
   * @param resolvable_contract_ids The contracts it resolves.
   * @return Whether there is one, or a store error.
   */
  [[nodiscard]] auto waits_for_slot(const std::vector<served_activity>& served,
                                    const std::vector<std::string>& resolvable_contract_ids) const -> std::expected<bool, error>;

  /**
   * @brief Count what waits in the store: runs by kind of wait, pending and parked activities, and armed timers.
   *
   * One statement, so the counts come from one snapshot and two processes on one database read the same numbers.
   * @return The counts, or a store error.
   */
  [[nodiscard]] auto backlog() const -> std::expected<store::backlog, error>;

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
   * observes the committed result instead of charging capacity twice. A proof larger than the
   * attempt's reservation is still accepted: the run is charged what the effect produced and the
   * reservation is marked `overran`.
   *
   * @param request Proven result, backing evidence, and acceptance event.
   * @return The accepted activity, or a classified conflict.
   */
  auto accept_reconciled_outcome(const accept_reconciled_outcome_request& request) -> std::expected<activity, error>;

  /**
   * @brief Settle one uncertain reservation exactly once from authoritative usage evidence.
   *
   * Result and evidence usage above the reservation is charged in full and marked `overran`, because
   * the effect already happened. Input usage above the reservation is refused.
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
   * A terminal activity status refuses an `intent` or `checkpoint` on the same grounds.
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
   * the effect log keeps the atomic rename outside the store transaction.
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
   * @brief Record a running activity's result checkpoint inside a consumer's transaction.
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

/** @brief Typed mutation accepted by the durable run-control repository. */
export enum class run_control_operation {
  pause,  /**< Record or replay pause intent. */
  resume, /**< Release a safely paused propagated set. */
  cancel, /**< Cancel and fence a complete owned subtree. */
};

/** @brief Store-owned event values supplied without suspending a control transaction. */
export struct run_control_event_values {
  std::string id_;           /**< Canonical UUIDv7 event identifier. */
  std::string payload_json_; /**< Versioned event payload as JSON. */
};

/** @brief Non-suspending factory for dynamically discovered control events. */
export using run_control_event_factory = std::function<std::expected<run_control_event_values, error>(
    std::string_view run_id, std::string_view event_type, std::optional<std::string_view> activity_id,
    std::uint64_t control_generation, std::uint64_t cancellation_generation)>;

/** @brief Authenticated request for one durable root run-control mutation. */
export struct run_control_request {
  run_control_operation      operation_;               /**< Pause, resume, or cancel. */
  std::optional<std::string> lineage_ref_;             /**< Lineage the caller acts through, or empty. */
  std::string                run_id_;                  /**< Directly controlled run. */
  std::uint64_t              expected_event_sequence_; /**< Optimistic root event cursor. */
  std::string                correlation_id_;          /**< Correlation identifier shared by emitted events. */
  std::string                reason_;                  /**< Bounded redacted cancellation reason. */
  timestamp                  requested_at_;            /**< Control admission time. */
  request_identity           request_;                 /**< Idempotency identity; its scope is the acting principal. */
  run_control_event_factory  event_factory_;           /**< Values for every event discovered in-transaction. */
};

/** @brief Request to advance pause intent to safe durable quiescence. */
export struct run_quiescence_request {
  std::string                     run_id_;                    /**< Controlled root whose propagated pause is reconciled. */
  std::string                     correlation_id_;            /**< Correlation identifier shared by paused events. */
  timestamp                       quiesced_at_;               /**< Safe-point commit time. */
  std::unordered_set<std::string> evaluator_drained_run_ids_; /**< Runs positively observed without a live evaluator. */
  run_control_event_factory       event_factory_;             /**< Values for each newly paused event. */
};

/** @brief Stable first-delivery or replayed control outcome. */
export struct run_control_result {
  workflow_run                      run_;                     /**< Root projection at original decision time. */
  std::optional<run_control_intent> intent_;                  /**< Durable intent after the operation. */
  std::uint64_t                     control_generation_;      /**< Root control generation. */
  std::uint64_t                     cancellation_generation_; /**< Root cancellation fence. */
  bool                              replayed_;                /**< Whether the request ledger supplied this result. */
  bool                              achieved_state_;          /**< Whether no new domain event was required. */
  bool                              quiesced_;                /**< Whether the root is safely paused or terminal. */
};

/** @brief Durable run plus its independent control lineage for recovery scans. */
export struct controlled_run {
  workflow_run run_;   /**< Current controlled projection. */
  std::size_t  depth_; /**< Owned-tree depth from its root. */
};

/** @brief Frozen durable interaction kind. */
export enum class interaction_type {
  question, /**< Bounded non-empty free-form string answer. */
  approval, /**< Exact `approve` or `reject` answer. */
  choice,   /**< Exact member of the frozen option array. */
};

/** @brief Durable interaction lifecycle state. */
export enum class interaction_status {
  pending,   /**< Waiting for answer, expiry, or cancellation. */
  answered,  /**< One immutable response was committed. */
  expired,   /**< The absolute deadline won terminal ordering. */
  cancelled, /**< Owning run cancellation won terminal ordering. */
};

/** @brief Complete normalized durable interaction used for deterministic replay. */
export struct interaction {
  std::string                  id_;                       /**< Canonical interaction identifier. */
  std::string                  run_id_;                   /**< Owning workflow run. */
  std::string                  command_key_;              /**< Stable command identity within the run. */
  std::optional<std::string>   activity_id_;              /**< Optional requesting activity. */
  std::optional<std::string>   requester_ref_;            /**< Optional opaque reference to what requested it. */
  std::uint64_t                interaction_version_;      /**< Frozen specification version. */
  interaction_type             type_;                     /**< Question, approval, or choice. */
  interaction_status           status_;                   /**< Current terminal or pending state. */
  std::string                  prompt_;                   /**< Bounded operator-facing prompt. */
  std::optional<std::string>   options_json_;             /**< Frozen canonical choice array. */
  std::string                  spec_json_;                /**< Frozen canonical specification. */
  std::string                  spec_sha256_;              /**< Specification digest. */
  std::optional<std::string>   response_json_;            /**< Immutable canonical answered string. */
  std::optional<std::string>   response_sha256_;          /**< Answer digest. */
  std::uint64_t                requested_event_sequence_; /**< Owning requested-event sequence. */
  std::optional<std::uint64_t> terminal_event_sequence_;  /**< Owning terminal-event sequence. */
  timestamp                    requested_at_;             /**< Creation time. */
  std::optional<timestamp>     resolved_at_;              /**< Terminal decision time. */
  std::optional<timestamp>     expires_at_;               /**< Frozen absolute expiry deadline. */
};

/** @brief Redacted interaction projection safe for an authorized operator page. */
export struct interaction_summary {
  std::string                  id_;                       /**< Interaction identifier. */
  std::string                  run_id_;                   /**< Owning workflow run. */
  std::uint64_t                interaction_version_;      /**< Frozen public contract version. */
  interaction_type             type_;                     /**< Question, approval, or choice. */
  interaction_status           status_;                   /**< Current lifecycle state. */
  std::string                  prompt_;                   /**< Operator-facing prompt. */
  std::optional<std::string>   options_json_;             /**< Choice array only when applicable. */
  std::optional<std::string>   response_json_;            /**< Answer only for an answered authorized row. */
  std::uint64_t                requested_event_sequence_; /**< Owning requested-event sequence. */
  std::optional<std::uint64_t> terminal_event_sequence_;  /**< Owning terminal-event sequence. */
  timestamp                    requested_at_;             /**< Request ordering time. */
  std::optional<timestamp>     resolved_at_;              /**< Terminal decision time. */
  std::optional<timestamp>     expires_at_;               /**< Frozen absolute deadline. */
  bool                         held_start_{};             /**< The question of a held start: only the host settles it. */
};

/** @brief Stable interaction page boundary. */
export struct interaction_cursor {
  timestamp   requested_at_; /**< Last returned ordering timestamp. */
  std::string id_;           /**< Last returned interaction identity. */
};

/** @brief Input for one deterministic interaction command admission. */
export struct interaction_admission {
  interaction   value_;                       /**< Frozen normalized pending interaction. */
  std::uint64_t expected_event_sequence_;     /**< Evaluator-observed run cursor. */
  std::uint64_t expected_control_generation_; /**< Evaluator-observed control generation. */
  std::string   event_id_;                    /**< Requested-event UUIDv7. */
  std::string   correlation_id_;              /**< Cross-run correlation identity. */
};

/** @brief Result of first interaction admission or deterministic replay. */
export struct interaction_admission_result {
  interaction value_;    /**< Original normalized interaction. */
  bool        replayed_; /**< Whether an existing command row supplied the result. */
};

/** @brief Authorized stable-page query for interactions of the runs one owner may see. */
export struct interaction_page_request {
  std::string                       principal_;   /**< Authenticated principal. */
  std::optional<std::string>        lineage_ref_; /**< Lineage the caller acts through, or empty. */
  interaction_status                status_;      /**< Exact normalized status filter. */
  std::optional<interaction_cursor> after_;       /**< Optional verified boundary. */
  std::size_t                       limit_;       /**< Requested row count from one through 101. */
};

/** @brief Atomic authenticated answer and run-release request. */
export struct interaction_answer_request {
  std::optional<std::string>   lineage_ref_;           /**< Lineage the caller acts through, or empty. */
  std::string                  interaction_id_;        /**< Target interaction. */
  std::string                  response_json_;         /**< Canonical JSON string answer. */
  std::string                  response_sha256_;       /**< Lowercase answer digest. */
  std::optional<std::uint64_t> expected_run_sequence_; /**< Optional optimistic run cursor. */
  std::string                  event_id_;              /**< Answered-event UUIDv7. */
  std::string                  correlation_id_;        /**< Cross-boundary correlation identity. */
  timestamp                    answered_at_;           /**< Durable resolution time. */
  request_identity             request_;               /**< Idempotency identity; its scope is the acting principal. */
  /** Set only to settle a held start, with the matching `approve` or `reject` answer. A held start's question takes
   *  no answer without it. */
  std::optional<start_decision> start_decision_{};
  /** The `workflow.failed` event's UUIDv7; required to refuse a held start. */
  std::string failed_event_id_{};
};

/** @brief Stable answer, achieved-state, or request-ledger replay outcome. */
export struct interaction_answer_result {
  interaction   value_;              /**< Immutable answered interaction. */
  std::uint64_t run_event_sequence_; /**< Owning run cursor at decision time. */
  bool          replayed_;           /**< Whether the request ledger supplied the outcome. */
  bool          achieved_state_;     /**< Whether an identical answer was already committed. */
  bool          released_;           /**< Whether this transaction made the run runnable. */
};

/** @brief Non-suspending event-identity source for expiry convergence. */
export using interaction_event_factory =
    std::function<std::expected<std::string, error>(const interaction& value, std::string_view event_type)>;

/** @brief One owner of a run. */
export struct new_run_owner {
  std::string                run_id_;       /**< The owned run. */
  std::string                principal_;    /**< The owning principal. */
  std::string                lineage_kind_; /**< Opaque kind shared by all owners of the run, such as `console`. */
  std::optional<std::string> lineage_ref_;  /**< Opaque reference within the kind, or empty for a direct owner. */
  timestamp                  created_at_;   /**< When the ownership was recorded. */
};

/** @brief Atomic run-control, safe-point, propagation, and replay operations. */
export class run_control_repository {
  database*          _database;
  mutable std::mutex _hook_mutex;
  event_hook         _hook;

public:
  /**
   * @brief Attach run-control operations to an open database.
   * @param target Database that must outlive this repository.
   * @param hook Optional post-commit event notification hook.
   */
  explicit run_control_repository(database& target, event_hook hook = {}) noexcept;

  /** @brief Verify that the migrated run-control schema is executable with bounded work. @return Success or a schema error. */
  [[nodiscard]] auto probe() const -> std::expected<void, error>;

  /**
   * @brief Admit or replay one authorized pause, resume, or cancellation transaction.
   * @param request Complete authenticated control request and event factory.
   * @return Stable original/achieved result or classified failure.
   */
  auto control(const run_control_request& request) -> std::expected<run_control_result, error>;

  /**
   * @brief Pause every currently safe member of one propagated pause set bottom-up.
   * @param request Controlled root, commit time, and event factory.
   * @return Number of newly quiesced runs or a classified failure.
   */
  auto quiesce(const run_quiescence_request& request) -> std::expected<std::size_t, error>;

  /**
   * @brief Read all durable control intents in stable tree order for startup recovery.
   * @return Controlled runs ordered by root, depth, and identifier.
   */
  [[nodiscard]] auto controlled_runs() const -> std::expected<std::vector<controlled_run>, error>;

  /**
   * @brief Add one owner to a run, inside the caller's transaction when there is one.
   *
   * Owners decide who may control a run and answer its interactions. A consumer adds the owners its
   * own lineage implies, for example a console session linked to the run; the engine adds bundle
   * owners itself. Adding an existing owner again is a no-op.
   *
   * @param owner The run, principal, lineage kind and optional lineage reference.
   * @return Success, `conflict` when the run already has owners of another lineage kind,
   *         `invalid_data` for an unknown run or malformed owner, or a store error.
   */
  auto add_owner(const new_run_owner& owner) -> std::expected<void, error>;

  /** @brief Detach the post-commit event hook. */
  auto clear_event_hook() noexcept -> void;
};

/** @brief Atomic durable interaction admission, query, answer, expiry, and recovery operations. */
export class interaction_repository {
  database*          _database;
  mutable std::mutex _hook_mutex;
  event_hook         _hook;

public:
  /**
   * @brief Attach interaction operations to an open database.
   * @param target Database that must outlive this repository.
   * @param hook Optional post-commit event notification hook.
   */
  explicit interaction_repository(database& target, event_hook hook = {}) noexcept;

  /**
   * @brief Admit or deterministically replay one frozen interaction command.
   * @param request Normalized command, optimistic run state, and event identity.
   * @return Original interaction and replay disposition, or a classified failure.
   */
  auto admit(const interaction_admission& request) -> std::expected<interaction_admission_result, error>;

  /**
   * @brief Read one complete interaction by durable identity for trusted replay.
   * @param id Interaction identifier.
   * @return Matching normalized row, empty when absent, or a classified error.
   */
  [[nodiscard]] auto get(std::string_view id) const -> std::expected<std::optional<interaction>, error>;

  /**
   * @brief Read a bounded safe page of the interactions of runs the caller owns.
   * @param request Principal, optional lineage reference, exact status, boundary, and bound.
   * @return Ordered redacted summaries, an authorized empty page, or a classified error.
   */
  [[nodiscard]] auto page(const interaction_page_request& request) const
      -> std::expected<std::vector<interaction_summary>, error>;

  /**
   * @brief Commit or replay one answer with its event, run release, and ledger outcome.
   * @param request Authenticated answer and optimistic run cursor.
   * @return Stable original, achieved-state, or ledger-replayed answer result.
   */
  auto answer(const interaction_answer_request& request) -> std::expected<interaction_answer_result, error>;

  /**
   * @brief Expire a bounded due prefix through one transaction per interaction.
   * @param now Injected UTC deadline boundary and resolution time.
   * @param limit Maximum due rows to converge, from one through 100.
   * @param event_factory Non-suspending UUIDv7 source for terminal events.
   * @return Newly expired rows in deadline and identity order.
   */
  auto expire_due(timestamp now, std::size_t limit, interaction_event_factory event_factory)
      -> std::expected<std::vector<interaction>, error>;

  /**
   * @brief Read and validate a bounded pending prefix for startup recovery.
   * @param limit Maximum rows to inspect, from one through 100.
   * @return Stable pending interactions or a projection/lineage failure.
   */
  [[nodiscard]] auto pending_for_recovery(std::size_t limit) const -> std::expected<std::vector<interaction>, error>;

  /**
   * @brief Read the earliest `expires_at` among pending interactions, the moment `expire_due` next has work.
   * @return The moment, which may already have passed, or empty when no pending interaction expires.
   */
  [[nodiscard]] auto next_expiry() const -> std::expected<std::optional<timestamp>, error>;

  /** @brief Detach the post-commit event hook. */
  auto clear_event_hook() noexcept -> void;
};

/** @brief Durable record of one workflow run admitted through a host-installed bundle. */
export struct bundle_run_admission {
  std::string  run_id_;            /**< Admitted workflow run. */
  std::string  bundle_id_;         /**< Frozen bundle that admitted the run. */
  std::string  principal_;         /**< Authenticated admitting principal. */
  std::int64_t engine_request_id_; /**< The engine request row it is fenced to. */
  std::string  request_key_;       /**< The key the admitting start carried, under the principal's scope. */
  timestamp    admitted_at_;       /**< Admission commit time. */
};

/**
 * @brief Frozen identity and admission policy of one host-installed workflow bundle.
 *
 * The whole tuple is what a host installs and what a start is admitted against.
 * `authorized_principals_` is canonicalized (sorted, de-duplicated) by the
 * repository before it is frozen, so two hosts declaring the same set in a
 * different order install the same bundle rather than colliding.
 */
export struct workflow_bundle_identity {
  std::string                   name_;                  /**< Host-chosen bundle name. */
  std::uint64_t                 version_{};             /**< Monotonic version within the name; greater than zero. */
  std::string                   input_contract_json_;   /**< Canonical bounded declared input contract as a JSON object. */
  std::string                   input_contract_sha256_; /**< Lowercase hexadecimal digest of `input_contract_json_`. */
  std::vector<std::string>      authorized_principals_; /**< Exactly the principals allowed to start this bundle. */
  std::vector<capability_grant> grants_{};              /**< The grants every run started through it requests. */

  /** The most its runs' steps may take of each pool, sorted by pool; none, and they use none. */
  std::vector<pool_use> pools_{};

  /** The bundle's manifest as a JSON object. An install requires it; a row from before manifests reads as empty and
   * admits no start. */
  std::string manifest_json_{};
  /** @brief Compare two frozen identities field by field. @param other Identity to compare against. @return True when every
   * frozen field is equal. */
  [[nodiscard]] auto operator==(const workflow_bundle_identity& other) const -> bool = default;
};

/** @brief One immutable installed bundle row. */
export struct workflow_bundle {
  std::string              id_;             /**< Stable bundle identity. */
  workflow_bundle_identity identity_;       /**< Frozen name, version, input contract, and authorized principals. */
  std::string              qualified_name_; /**< Canonical `name@version` selector. */
  std::string              definition_id_;  /**< Frozen workflow definition this bundle starts. */
  timestamp                installed_at_;   /**< First installation time. */
};

/** @brief Host request to install one bundle together with the definition it starts. */
export struct install_workflow_bundle_request {
  std::string              id_;           /**< Proposed bundle identity, used only when the bundle is new. */
  workflow_bundle_identity identity_;     /**< Frozen bundle identity and admission policy. */
  workflow_definition      definition_;   /**< Immutable definition installed with the bundle. */
  timestamp                installed_at_; /**< Installation time recorded for a new bundle. */
};

/** @brief Outcome of one bundle installation. */
export struct installed_workflow_bundle {
  workflow_bundle bundle_;        /**< The durable bundle row, newly written or already present. */
  bool            reinstalled_{}; /**< True when an identical bundle already existed. */
  /** The stored definition's `capabilities_json`, which a reinstall leaves as it was. */
  std::string capabilities_json_{};
  /** A reinstall offered other modules than are stored, and the stored ones stay. */
  bool kept_modules_{};
};

/**
 * @brief Mutable admission lifecycle state of one installed bundle version.
 *
 * The immutable row says what a bundle *is*; this says whether the host still
 * offers it. The two are separate because a bundle row can never be rewritten,
 * so retirement and selection are state alongside it rather than columns on it.
 */
export enum class bundle_admission_state : std::uint8_t {
  installed, /**< Startable by name and version, but not the name's current selection. */
  published, /**< The single version a start selects when it names no version. */
  retired,   /**< Admits no new run under any selector; existing runs are unaffected. */
};

/** @brief One installed bundle joined to its mutable admission lifecycle state. */
export struct bundle_catalog_entry {
  workflow_bundle        bundle_;  /**< The immutable installed row. */
  bundle_admission_state state_{}; /**< Whether the host still offers it, and whether it is the name's selection. */
};

/**
 * @brief Typed access to immutable host-installed bundles and their run admissions.
 *
 * Installation is a host-process capability: nothing on the service plane writes
 * these rows. Selection is by `name` and `version`, which must resolve to exactly
 * one row, so reinstalling a changed bundle under an installed name and version
 * is a refused redefinition rather than a second ambiguous row.
 *
 * The lifecycle operations — `publish`, `retire`, and `uninstall` — are host-process
 * capabilities for the same reason. They write the mutable
 * `workflow_bundle_lifecycle` state that decides what still admits new runs and
 * which version a name selects; they never rewrite an installed row, an
 * admission, or a run.
 */
export class bundle_repository {
  database* _database;

public:
  /** @brief Attach the repository to an open database. @param target Database that must outlive this repository. */
  explicit bundle_repository(database& target) noexcept;

  /**
   * @brief Install one bundle and its definition atomically, idempotently on the whole frozen tuple.
   * @param request Proposed bundle identity, definition, and installation time.
   * @return The installed or already-present bundle, or a classified store error.
   *
   * An identical reinstallation returns the existing row with `reinstalled_` set
   * and writes nothing. A bundle whose name and version are installed but whose
   * frozen tuple or definition differs is refused with `error_code::conflict`;
   * changing anything about an installed bundle requires a new version.
   */
  auto install(const install_workflow_bundle_request& request) -> std::expected<installed_workflow_bundle, error>;

  /**
   * @brief Resolve one installed bundle by its selector.
   * @param name Bundle name.
   * @param version Bundle version.
   * @return The matching bundle, empty when absent, or a classified store error.
   */
  [[nodiscard]] auto find(std::string_view name, std::uint64_t version) const
      -> std::expected<std::optional<workflow_bundle>, error>;

  /**
   * @brief Resolve one installed bundle by its durable identity.
   * @param id Bundle identifier.
   * @return The matching bundle, empty when absent, or a classified store error.
   */
  [[nodiscard]] auto find_by_id(std::string_view id) const -> std::expected<std::optional<workflow_bundle>, error>;

  /**
   * @brief Read a bounded stable page of the bundles one principal may start.
   * @param principal Authenticated caller principal.
   * @param after_id Optional exclusive cursor identifying the prior page's final bundle.
   * @param limit Maximum rows, from one through 101.
   * @return Bundles ordered by name, version, and identifier, or a classified store error.
   *
   * A bundle the principal is not authorized for is absent from the page, so
   * enumeration never discloses a bundle the caller could not start anyway. A
   * retired version is absent for the same reason: the catalog is what the host
   * still offers, and a version that admits no new run is not on offer. Its row
   * and every run it admitted stay readable through the other accessors.
   */
  [[nodiscard]] auto authorized_bundles(std::string_view principal, std::optional<std::string_view> after_id,
                                        std::size_t limit) const -> std::expected<std::vector<bundle_catalog_entry>, error>;

  /**
   * @brief List the pools a bundle's manifest names that the database doesn't have.
   * @param id Bundle identifier.
   * @return Their names, sorted, or a store error.
   */
  [[nodiscard]] auto missing_pools(std::string_view id) const -> std::expected<std::vector<std::string>, error>;

  /**
   * @brief Read the mutable admission lifecycle state of one installed bundle.
   * @param id Bundle identifier.
   * @return The state, empty when no lifecycle row exists, or a classified store error.
   *
   * An empty result is a host defect rather than a permission answer: every
   * installed bundle gets a lifecycle row in its installing transaction, and the
   * schema refuses an admission for a bundle without one.
   */
  [[nodiscard]] auto admission_state(std::string_view id) const -> std::expected<std::optional<bundle_admission_state>, error>;

  /**
   * @brief Resolve the version of one bundle name that a start selecting no version gets.
   * @param name Bundle name.
   * @return The published bundle, empty when the name publishes nothing, or a classified store error.
   *
   * A name with no published version resolves to nothing rather than to its
   * greatest or most recent version: an unselected implementation is explicitly
   * unavailable, never substituted.
   */
  [[nodiscard]] auto published(std::string_view name) const -> std::expected<std::optional<workflow_bundle>, error>;

  /**
   * @brief Atomically make one installed version the name's selection for new starts.
   * @param name Bundle name.
   * @param version Bundle version to publish.
   * @param selected_at Decision time recorded on every row the publication touches.
   * @return The published bundle, or a classified store error.
   *
   * Publication is a host-process capability, exactly as installation is: no RPC
   * reaches it. Demotion of the previous selection and promotion of the new one
   * commit in one transaction guarded by a partial unique index, so a name never
   * has two published versions and never briefly has none. Publishing the
   * already-published version is idempotent. A version that is absent or retired
   * is refused and the previous selection is left exactly as it was, so an
   * invalid publication never empties a working catalog.
   */
  auto publish(std::string_view name, std::uint64_t version, timestamp selected_at) -> std::expected<workflow_bundle, error>;

  /**
   * @brief Stop one installed version from admitting new runs, permanently.
   * @param name Bundle name.
   * @param version Bundle version to retire.
   * @param retired_at Decision time.
   * @return The retired bundle, or a classified store error.
   *
   * Retirement withdraws admission and nothing else. The immutable bundle row,
   * its definition, and every `bundle_run_admissions` row referencing it are
   * retained, so a run admitted before retirement keeps its frozen source and
   * contract and stays readable by the principal that started it. Retiring the
   * published version leaves the name publishing nothing. Retirement is terminal
   * at the schema, and retiring an already-retired version is idempotent.
   */
  auto retire(std::string_view name, std::uint64_t version, timestamp retired_at) -> std::expected<workflow_bundle, error>;

  /**
   * @brief Retire every installed version of one bundle name in a single transaction.
   * @param name Bundle name.
   * @param retired_at Decision time.
   * @return The number of versions this call retired, or a classified store error.
   *
   * This is uninstall: the host stops offering the workflow and stops admitting
   * new runs of it, while every durable trace of what already ran is preserved.
   * Nothing is deleted and no retention sweep is triggered. A name with no
   * installed versions retires nothing and succeeds, because an empty catalog is
   * a valid catalog.
   */
  auto uninstall(std::string_view name, timestamp retired_at) -> std::expected<std::size_t, error>;

  /**
   * @brief Commit or replay one deterministic bundle-admission refusal under its request identity.
   * @param request Request identity; operation `bundle.start`.
   * @param failure Stable redacted refusal.
   * @param completed_at Decision time.
   * @return Always an error: `invalid_state` carrying `"<code>\n<message>"` once the refusal is
   *         durable (or replayed), `conflict` when the key already has a successful outcome, or a
   *         store error.
   *
   * Used for refusals decided before a run could be created: an unknown bundle, an unauthorized
   * principal, or an input the bundle does not accept.
   */
  auto fail_request(const request_identity& request, const request_failure& failure, timestamp completed_at)
      -> std::expected<void, error>;

  /**
   * @brief Find the run a previous successful bundle start created under this request identity.
   * @param request Request identity; operation `bundle.start`.
   * @return The run identifier when the key already succeeded, empty when it has no outcome yet
   *         (or is malformed), `conflict` when the key was used for another operation, or a store error.
   */
  [[nodiscard]] auto replay_start(const request_identity& request) const -> std::expected<std::optional<std::string>, error>;

  /**
   * @brief Read the bundle admission that authorized one run, when it has one, with the request key its start used.
   * @param run_id Workflow run identifier. A child run has no admission of its own: read its root's.
   * @return The admission, empty when the run was not bundle-admitted, or a classified store error.
   */
  [[nodiscard]] auto admission(std::string_view run_id) const -> std::expected<std::optional<bundle_run_admission>, error>;
};

/** @brief One capability call about to be made, as the engine records it before calling. */
export struct capability_call_start {
  std::string   run_id_;                     /**< The run whose grant allows the call. */
  std::string   activity_id_;                /**< The activity making it. */
  std::string   attempt_id_;                 /**< The attempt making it. */
  std::uint64_t position_{};                 /**< Its index in the attempt's call order, from 0. */
  std::string   capability_;                 /**< The capability's name. */
  std::uint32_t capability_version_{1};      /**< Its contract version. */
  std::string   implementation_;             /**< The host's label for the implementation that answers, such as `real`. */
  call_rule     rule_{call_rule::run_again}; /**< The rule resolved for the call. */
  std::string   input_json_;                 /**< The input, minified; recorded when the run captures payloads. */
  std::string   input_digest_;               /**< SHA-256 of `input_json_`, lowercase hex: what memoization matches. */
  timestamp     started_at_;                 /**< When the call starts. */
};

/** @brief A Lua activity's code: what its attempts run. */
export struct lua_activity_code {
  std::string                    surface_; /**< The activity surface it was written for, such as `lua-5.5-activity-v1`. */
  std::string                    source_;  /**< The activity's source. */
  std::vector<definition_module> modules_; /**< What it may `require`, each with its digest. */
};

/** @brief One recorded capability call. */
export struct capability_call {
  std::int64_t                id_{};                 /**< Its place in the log; increases with time. */
  std::string                 run_id_;               /**< The run. */
  std::string                 activity_id_;          /**< The activity. */
  std::string                 attempt_id_;           /**< The attempt. */
  std::uint64_t               position_{};           /**< Index in the attempt's call order. */
  std::string                 capability_;           /**< The capability's name. */
  std::uint32_t               capability_version_{}; /**< Its contract version. */
  std::string                 implementation_;       /**< What answered: a substitute never passes for the real one. */
  call_rule                   rule_{};               /**< The rule resolved for the call. */
  std::string                 input_digest_;         /**< SHA-256 of the input. */
  std::optional<std::string>  input_json_;           /**< The recorded input, when kept. */
  std::optional<std::string>  output_json_;          /**< The recorded output of a finished call, when kept. */
  payload_capture             capture_{};            /**< Whether the payloads were kept. */
  call_state                  state_{};              /**< Where the call stands. */
  std::optional<std::int64_t> reuses_;               /**< For `memoized`, the call whose value was returned. */
  timestamp                   started_at_;           /**< When it started. */
  std::optional<timestamp>    finished_at_;          /**< When it finished or failed. */
  std::optional<std::string>  failure_json_;         /**< For `failed`, the failure value. */
  bool output_is_value_{}; /**< The recorded output is the value the activity got, nothing redacted: a retry may reuse it. */
};

/**
 * @brief The effect log: every capability call, written around the call by the engine.
 *
 * Calls may come from any thread an activity runs on. Replay never reads the log.
 */
export class effect_repository {
  database* _database;

public:
  /** @brief Attach the repository to an open database. @param target Database that must outlive this repository. */
  explicit effect_repository(database& target) noexcept;

  /**
   * @brief Record a call as started, before the capability is called.
   * @param request The call. Its input is kept only when the run captures payloads and it fits under the ceiling.
   * @return The row, or a store error: `conflict` when the attempt already recorded this position, `invalid_state` when
   *         the attempt had lost its lease by the call's start.
   */
  auto start(const capability_call_start& request) -> std::expected<capability_call, error>;

  /**
   * @brief Record that a started call returned a value.
   * @param id The started row.
   * @param output_json The capability's record form of the value. Kept when the row kept its input and it fits under
   * the ceiling; otherwise both payloads go and the row says `ceiling`.
   * @param finished_at When it returned.
   * @param output_is_value Whether @p output_json is the value itself, with nothing redacted, so a retry may reuse it.
   * Recorded only when the output is kept.
   * @return The settled row, or a store error (`invalid_state` when the row isn't `started`).
   */
  auto finish(std::int64_t id, std::string_view output_json, timestamp finished_at, bool output_is_value = false)
      -> std::expected<capability_call, error>;

  /**
   * @brief Record that a started call failed.
   * @param id The started row.
   * @param failure_json The failure value.
   * @param failed_at When it failed.
   * @return The settled row, or a store error: `invalid_state` when the row isn't `started`, or its attempt had lost its
   *         lease by @p failed_at, which leaves it `started`.
   */
  auto fail(std::int64_t id, std::string_view failure_json, timestamp failed_at) -> std::expected<capability_call, error>;

  /**
   * @brief Record a call answered from an earlier attempt's finished call, without calling the capability.
   * @param request The call, as it would have started.
   * @param reuses The finished call whose value was returned; it belongs to the same activity.
   * @return The `memoized` row, or a store error.
   */
  auto memoize(const capability_call_start& request, std::int64_t reuses) -> std::expected<capability_call, error>;

  /**
   * @brief Read one recorded call.
   * @param id Its place in the log.
   * @return The call, empty when absent, or a store error.
   */
  [[nodiscard]] auto find(std::int64_t id) const -> std::expected<std::optional<capability_call>, error>;

  /**
   * @brief Read a run's calls in the order they were made.
   * @param run_id The run.
   * @param activity_id Only this activity's calls, when given.
   * @return The calls, oldest first, or a store error.
   */
  [[nodiscard]] auto calls(std::string_view run_id, std::optional<std::string_view> activity_id = std::nullopt) const
      -> std::expected<std::vector<capability_call>, error>;

  /**
   * @brief Read an activity's calls from attempts other than one, for memoization.
   * @param activity_id The activity.
   * @param except_attempt_id The attempt asking.
   * @return The calls, oldest first, or a store error.
   */
  [[nodiscard]] auto earlier_calls(std::string_view activity_id, std::string_view except_attempt_id) const
      -> std::expected<std::vector<capability_call>, error>;

  /**
   * @brief Read a run's effect settings.
   * @param run_id The run.
   * @return Its settings, the defaults for a run that started without them, or a store error.
   */
  [[nodiscard]] auto settings(std::string_view run_id) const -> std::expected<effect_settings, error>;

  /**
   * @brief Drop the payloads retention allows: those of settled calls whose run keeps them for a period
   * that has passed since the call settled, and whose activity can no longer be retried.
   * @param now The time to measure retention against.
   * @return How many calls lost their payloads, or a store error.
   */
  auto prune(timestamp now) -> std::expected<std::uint64_t, error>;

  /**
   * @brief Pin a Lua activity's code at its first attempt, or read the code already pinned.
   *
   * Memoization matches calls by position, so every attempt of an activity runs the same code. The first call stores
   * @p offered; every later one returns what was stored, whatever it offers.
   * @param activity_id The activity.
   * @param offered The code the host serves now: its surface, source and modules.
   * @param at When it is pinned.
   * @return The pinned code, its modules sorted by name, or a store error.
   */
  auto pin_lua_code(std::string_view activity_id, const lua_activity_code& offered, timestamp at)
      -> std::expected<lua_activity_code, error>;
};

} // namespace centurion::engine::store
