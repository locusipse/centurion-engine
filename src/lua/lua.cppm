/**
 * @file
 * @brief Defines the sandboxed Lua evaluator factory and compatibility surface.
 *
 * Daemon composition uses this module to create resource-bounded evaluators for versioned workflow definitions; the
 * resulting evaluator speaks only the durable command protocol owned by `centurion.engine.workflow`. The `durable_v3` to
 * `durable_v5` surfaces resolve a scheduled activity's effect class and pinned contract row from `centurion.engine.extension`'s
 * registered, authorized descriptors instead of accepting a caller-controlled assertion, while every older surface
 * keeps emitting exactly the legacy builtin `pure`, contract-less command it always has, so an already-committed
 * run never silently replays against the new binding.
 * @see centurion.engine.workflow
 * @see centurion.engine.extension
 * @see centurion.engine.store
 */
export module centurion.engine.lua;

import centurion.engine.capability;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace centurion::engine::lua {

/** @brief Resource ceilings applied independently to every fresh Lua evaluation. */
export struct sandbox_limits {
  std::size_t   memory_bytes_{4U * 1024U * 1024U}; /**< Maximum Lua allocator ownership. */
  std::uint64_t instructions_{1'000'000};          /**< Approximate VM instruction ceiling. */
};

/** @brief Frozen host-function surface selected by a workflow engine version. */
export enum class host_api {
  completion_v0, /**< Completion-only compatibility surface for `lua-5.5`. */
  durable_v1,    /**< Input and durable activity surface for `lua-5.5-v1`. */
  durable_v2,    /**< V1 plus durable operator interactions for `lua-5.5-v2`. */
  durable_v3,    /**< V2 plus contract-resolved activity effect/policy for `lua-5.5-v3`. */
  /**
   * @brief V3 plus the journaled liveness-hold pair for `lua-5.5-v4`.
   *
   * A *new* frozen version rather than an addition to `lua-5.5-v3`, because the surface a run was
   * admitted with is part of what its committed history means. A definition already committed against
   * `lua-5.5-v3` must keep seeing exactly the surface it was admitted with -- `workflow.hold` absent
   * and calling it an error -- rather than silently gaining a capability its author never declared.
   */
  durable_v4,
  /**
   * @brief V4 plus a standard-library subset, the `json` table and the `regex` table, for `lua-5.5-v5`.
   *
   * Opens `string`, `table`, `utf8` and `math` subsets and most of the base library, each function charged
   * against the instruction budget for the string bytes it reads and writes. `pcall` and `xpcall` never catch the
   * engine's own unwinds (a durable boundary, the instruction budget, the memory limit); `tostring` and
   * `string.format` never render an address; `setmetatable` refuses `__gc` and `__mode`; `pairs` and `next` visit
   * keys in a sorted order and refuse reference keys. Every `workflow.*`
   * function behaves exactly as on v4.
   */
  durable_v5,
  /**
   * @brief V5 plus owned child workflows, fan-out groups and detached starts, for `lua-5.5-v6`.
   *
   * Adds `workflow.child`, `workflow.children`, `workflow.child_result` and `workflow.start`. A group is one durable
   * command: the evaluation stops when it issues one, and replays its recorded outcome once the group resolved.
   */
  durable_v6,
  /**
   * @brief V6 plus per-call options, failures as values and a structured failure, for `lua-5.5-v7`.
   *
   * `workflow.activity` takes an optional options table (`retry`, `attempt_timeout_ms`, `timeout_ms`), frozen as a
   * `schema_version: 2` retry policy document. Adds `workflow.try_activity`, which returns `nil, error_json` for a
   * failed step, and `workflow.fail(error_json)`, which ends the run `failed` at once.
   */
  durable_v7,
  /**
   * @brief V7 plus durable timers, for `lua-5.5-v8`.
   *
   * Adds `workflow.sleep(key, ms)` and `workflow.sleep_until(key, epoch_ms)`. A timer is one durable command: the
   * evaluation stops when it issues one, and once it fired the call returns the recorded fire time.
   */
  durable_v8,
  /**
   * @brief V8 plus signals, for `lua-5.5-v9`.
   *
   * Adds `workflow.receive(key, name [, {timeout_ms}])`. A receive is one durable command: the evaluation stops when
   * it issues one, and once it settled the call returns the received payload's JSON, or `nil` when it timed out.
   */
  durable_v9,
  /**
   * @brief V9 plus Lua modules, for `lua-5.5-v10`.
   *
   * Adds `require(name)`, which runs a module of the definition's frozen module map once per evaluation, in the same
   * sandbox and against the same limits, and returns what it returned. It resolves only through that map: there is no
   * file access and no `package` table.
   */
  durable_v10,
  /**
   * @brief V10 plus narrowed child grants, for `lua-5.5-v11`.
   *
   * `workflow.children` takes `grants`, a list of capability names, on the spec and on each item;
   * `workflow.child` and `workflow.start` take it in a fourth argument, `{grants = {...}}`. A child or a started run
   * then holds only its parent's grants of those capabilities, with the parent's limits; without `grants` it holds
   * them all, as before. A name the parent doesn't hold refuses the child with `capability_not_granted`.
   */
  durable_v11,
  /**
   * @brief V11 plus pools of slots, for `lua-5.5-v12`.
   *
   * The options of `workflow.activity` and `workflow.try_activity` take `uses`, a table from pool name to slots, such
   * as `{uses = {build = 1}}`. An attempt of the activity is claimed only when each pool has them, and holds them
   * until it ends; until then the activity waits without an attempt. A pool the host doesn't have, more slots than its
   * capacity, or more than the run's bundle states fails the run.
   */
  durable_v12,
  /**
   * @brief V12 plus slots, for `lua-5.5-v13`.
   *
   * Adds `workflow.has_slot(name)`, whether the run can call a slot: it holds code for it, and its bundle's manifest
   * names it. Adds `workflow.slot(key, name, input [, options])`, which runs that code as one durable activity of type
   * `slot@1`, with the options of `workflow.activity`, and returns its result's JSON. Adds `workflow.try_slot`, which
   * returns a failure of the slot's code, contract or limits as `nil, error`, the error naming its `kind`. A call of
   * a slot the run can't call, or whose copy is missing or changed, fails the run through either.
   */
  durable_v13,
  /**
   * @brief V13 plus a hash function, for `lua-5.5-v15`.
   *
   * Adds `hash.sha256(text)`: the SHA-256 (FIPS 180-4) of a string's bytes as 64 lowercase hexadecimal characters,
   * charged by the bytes it reads. The number 14 is kept for another surface, which v15 will not include: v15 keeps the
   * functions of v13 and `hash`, whatever is defined before it in number.
   */
  durable_v15,
};

/**
 * @brief Outcome of resolving one contract-qualified activity name against this host's registered extensions.
 *
 * Only `durable_v3` and later surfaces consult a resolver, and only when scheduling a new activity command: a replayed command
 * reuses the effect and contract row already recorded for it, so an uninstalled or redefined extension never
 * changes what an already-committed decision meant.
 */
export struct contract_lookup {
  bool                       registered_{}; /**< Whether a descriptor is registered under this qualified name. */
  bool                       authorized_{}; /**< Whether that descriptor has a recorded capability grant. */
  store::activity_effect     effect_{store::activity_effect::unsafe}; /**< Frozen effect; valid only when `registered_`. */
  std::optional<std::string> contract_id_{}; /**< Durable contract row id; valid only when `registered_ && authorized_`. */
};

/**
 * @brief Resolves a contract-qualified activity name against this host's registered, authorized extensions.
 *
 * The Lua binding never accepts effect class or capability grant from workflow source or caller input; both
 * come exclusively from what this resolver reports, so a workflow script can neither downgrade an unsafe
 * contract to `pure` nor widen a capability grant beyond what was authorized.
 */
export using contract_resolver = std::function<contract_lookup(std::string_view qualified_name)>;

/**
 * @brief Return the frozen Lua language compatibility line.
 * @return `"5.5"` for definitions accepted by this adapter.
 */
export auto language_version() noexcept -> std::string_view;

/**
 * @brief Return the immutable engine version associated with a host surface.
 * @param api Host-function compatibility surface.
 * @return Exact engine-version registry key.
 */
export auto engine_version(host_api api) noexcept -> std::string_view;

/**
 * @brief Create a fresh-state, source-only Lua workflow evaluator.
 * @param limits Per-evaluation memory and instruction ceilings.
 * @return Evaluator compatible with `engine_version = "lua-5.5"`, or a configuration diagnostic.
 * @note The initial host surface contains only `workflow.complete(result_json)` and opens no standard libraries.
 */
export auto make_evaluator(sandbox_limits limits = {}) -> std::expected<workflow::evaluator, std::string>;

/**
 * @brief Create a fresh-state, source-only Lua workflow evaluator for a frozen host surface.
 * @param api Host-function compatibility surface. `durable_v3` and later surfaces are rejected here: they
 *            require a contract resolver, supplied through the other `make_evaluator` overload.
 * @param limits Per-evaluation memory and instruction ceilings.
 * @return Evaluator compatible with `engine_version(api)`, or a configuration diagnostic.
 */
export auto make_evaluator(host_api api, sandbox_limits limits = {}) -> std::expected<workflow::evaluator, std::string>;

/**
 * @brief Create a fresh-state, source-only Lua workflow evaluator for the contract-resolving host surface.
 *
 * The returned evaluator invokes @p resolver only when it is about to schedule a *new* activity command,
 * never when replaying one already present in `evaluation_context::activities_`, so a host that no longer
 * registers or authorizes an extension a completed run once used can still replay that run's history.
 *
 * @param api Host-function compatibility surface; only `durable_v3` and later surfaces are accepted.
 * @param resolver Resolves a contract-qualified activity name against this host's registered extensions.
 *                 Must outlive every evaluation the returned evaluator performs.
 * @param limits Per-evaluation memory and instruction ceilings.
 * @return Evaluator compatible with `engine_version(api)`, or a configuration diagnostic.
 */
export auto make_evaluator(host_api api, contract_resolver resolver, sandbox_limits limits = {})
    -> std::expected<workflow::evaluator, std::string>;

/**
 * @brief Build a contract resolver backed directly by a live extension registry and a name-to-row-id map.
 * @param source Registry describing what this host implements and has authorized.
 * @param contract_ids Qualified name to durable contract row id, from `extension::record_contract_ids`; moved into
 *                     the returned resolver, which owns its own copy.
 * @return A resolver valid for as long as @p source outlives it.
 */
export auto make_contract_resolver(const extension::registry& source, std::unordered_map<std::string, std::string> contract_ids)
    -> contract_resolver;

// ---- Lua activities ----------------------------------------------------------------------------------------------

/// The first Lua activity surface: the `lua-5.5-v5` standard library, `json` and `regex`; `input`; `capability.call`;
/// and `require` of the activity's modules. Versioned apart from the workflow surfaces.
export inline constexpr std::string_view activity_surface_v1{"lua-5.5-activity-v1"};

/// The second Lua activity surface: the first plus `hash.sha256`, as `lua-5.5-v15` has it.
export inline constexpr std::string_view activity_surface_v2{"lua-5.5-activity-v2"};

/// Whether this build runs activities written for @p surface.
/// @param surface An activity surface name.
/// @return `true` for `lua-5.5-activity-v1` and `lua-5.5-activity-v2`.
export [[nodiscard]] auto serves_activity_surface(std::string_view surface) noexcept -> bool;

/// A Lua activity's ceilings, per attempt. Larger than a workflow evaluation's: an activity does work, a workflow
/// decides.
export struct activity_limits {
  std::size_t   memory_bytes_{std::size_t{64} * 1024U * 1024U}; ///< Most bytes its Lua state may hold.
  std::uint64_t instructions_{100'000'000};                     ///< Approximate VM instructions per attempt.
};

/// How a running Lua activity reaches its capabilities. Both functions block the Lua thread until the call settles;
/// the host runs them over `capability::attempt_calls`.
export struct activity_bridge {
  /// Makes a call, under its options.
  std::function<capability::call_outcome(std::string const& name, json::value input, capability::call_options const& options)>
      call_;
  /// Records that a check found an unclear once call happened, with its value.
  std::function<capability::call_outcome(std::string const& name, json::value input, json::value value)> record_checked_;
};

/// The most bytes of an error's code or message that a Lua activity's failure keeps.
export inline constexpr std::size_t activity_error_text_bytes = 4096;

/// Makes an error's text one that can be recorded: each byte that is not part of a UTF-8 character is replaced by
/// U+FFFD, and a text longer than `activity_error_text_bytes` is cut on a whole character, ending with ` [cut]`.
/// @param text The text.
/// @return The text, UTF-8 and within the limit.
export auto cut_error_text(std::string_view text) -> std::string;

/// How a Lua activity's attempt ended.
export enum class activity_ending : std::uint8_t {
  succeeded, ///< It returned a value: `result_json_`.
  failed,    ///< It raised, or hit a limit: `error_json_`.
  unclear,   ///< A once call's outcome is unclear and it had no check: `unclear_` says park or fail.
};

/// The end of one attempt of a Lua activity.
export struct activity_outcome {
  activity_ending     ending_{};     ///< How it ended.
  std::string         result_json_;  ///< For `succeeded`, the value it returned, as canonical JSON.
  std::string         error_json_;   ///< For `failed`, `{"code", "message", "retryable"}`.
  bool                retryable_{};  ///< For `failed`, whether the workflow's retry policy may run it again.
  store::unclear_call unclear_{};    ///< For `unclear`, park or fail.
  std::string         unclear_json_; ///< For `unclear`, the call that was unclear, as a failure value.
};

/// Runs one attempt of a Lua activity, in a fresh state, on the calling thread, which it blocks. The code
/// returns the activity's value; a value it raises with a string `code` is its failure, with `retryable` false unless
/// it says so; any other error is `activity_error`. A limit is `resource_exhausted`, retryable.
/// @param code The activity's pinned code.
/// @param input_json The activity's input.
/// @param bridge Its capabilities.
/// @param limits Its ceilings.
/// @param stop Ends the code at its next instruction check when it fires.
/// @param chunk What an error's position calls the code, as in `chunk:3:`.
/// @return How the attempt ended.
export auto run_activity(const store::lua_activity_code& code, std::string_view input_json, const activity_bridge& bridge,
                         activity_limits limits, std::stop_token stop, std::string_view chunk = "activity") -> activity_outcome;

/// Whether an activity's source parses, without running any of it.
/// @param source The code.
/// @param chunk What the answer's position calls it.
/// @return Nothing when it parses, or why it does not, with the line.
export auto check_activity_source(std::string_view source, std::string_view chunk) -> std::optional<std::string>;

} // namespace centurion::engine::lua
